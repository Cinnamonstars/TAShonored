#include "savefiles.h"

#include <windows.h>

#include <MinHook.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>

#include "game.h"
#include "log.h"
#include "time_control.h"

namespace tas::savefiles {
namespace {

using CreateFileWFn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFileAFn = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
CreateFileWFn g_origCreateFileW = nullptr;
CreateFileAFn g_origCreateFileA = nullptr;

std::mutex g_lock;
std::vector<Event> g_pending;
thread_local bool t_ourOwnAccess = false;  // TAShonored is opening a save file: not the game's doing

// "C:\...\remote\DisQuickSave.sav" -> "DisQuickSave.sav" if it's a game save, else "".
// Runs on every file open in the game (textures, sounds...), so it bails out early.
template <class Char>
std::string SaveName(const Char* path) {
    const Char* name = path;
    for (const Char* c = path; *c; ++c) {
        if (*c == '\\' || *c == '/') name = c + 1;
    }
    std::string result;
    for (const Char* c = name; *c && result.size() < 64; ++c) result.push_back(char(std::towlower(wint_t(*c))));
    if (result.size() < 8 || result.compare(0, 3, "dis") != 0 || result.find(".sav") == std::string::npos) return {};
    // Keep the original capitalization for display.
    result.clear();
    for (const Char* c = name; *c && result.size() < 64; ++c) result.push_back(char(*c));
    return result;
}

// Hands a save event to the trail (TakeEvents). Any thread.
void PushEvent(const std::string& file, bool write) {
    std::lock_guard lock(g_lock);
    if (g_pending.size() < 256) g_pending.push_back({file, write});
}

template <class Char>
void Note(const Char* path, DWORD access, DWORD disposition) {
    if (!path || t_ourOwnAccess) return;
    std::string file = SaveName(path);
    if (file.empty()) return;
    bool write = (access & (GENERIC_WRITE | FILE_WRITE_DATA)) != 0 || disposition == CREATE_ALWAYS ||
                 disposition == CREATE_NEW || disposition == TRUNCATE_EXISTING;
    LOG("Save file %s: %s", write ? "write" : "read", file.c_str());
    PushEvent(file, write);
}

HANDLE WINAPI HookedCreateFileW(LPCWSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
                                DWORD disposition, DWORD flags, HANDLE templateFile) {
    Note(path, access, disposition);
    return g_origCreateFileW(path, access, share, security, disposition, flags, templateFile);
}

HANDLE WINAPI HookedCreateFileA(LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
                                DWORD disposition, DWORD flags, HANDLE templateFile) {
    Note(path, access, disposition);
    return g_origCreateFileA(path, access, share, security, disposition, flags, templateFile);
}

// --- Steam's cloud storage (ISteamRemoteStorage) ---
// The game reads and writes its saves through Steam (measured, devlog section 21): the Steam
// client opens the files, so the CreateFile hooks above never see the game's reads. The interface
// (version 006 in the game's steam_api.dll) is a C++ object, and the game keeps a pointer to it in
// a global, set at startup from SteamRemoteStorage(). The game's save reader (exe 0x459DBC-0x459F07)
// calls three of its functions, by their place in the object's table of functions (vtable):
//   slot 6 FileExists(name) -> bool
//   slot 8 GetFileSize(name) -> size in bytes
//   slot 1 FileRead(name, buffer, size) -> bytes read
// and the save writer (0x45A30A) calls slot 0, FileWrite(name, data, size) -> bool. All four are
// hooked: reads and writes go to the trail as save events, and a served save answers the reads.
// They're C++ methods, called "thiscall":
// the object comes in register ecx, the arguments on the stack. A __fastcall function takes its
// first two arguments in ecx and edx and the rest on the stack, so a __fastcall hook with an
// unused second argument (edx) matches a thiscall method.
constexpr uintptr_t kRemoteStorageGlobal = 0x13C910C;  // 1.2
constexpr int kVtFileWrite = 0, kVtFileRead = 1, kVtFileExists = 6, kVtGetFileSize = 8;

using FileWriteFn = bool(__fastcall*)(void* self, void* unusedEdx, const char* name, const void* data, int32_t size);
using FileReadFn = int32_t(__fastcall*)(void* self, void* unusedEdx, const char* name, void* data, int32_t size);
using FileExistsFn = bool(__fastcall*)(void* self, void* unusedEdx, const char* name);
using GetFileSizeFn = int32_t(__fastcall*)(void* self, void* unusedEdx, const char* name);
FileWriteFn g_origFileWrite = nullptr;
FileReadFn g_origFileRead = nullptr;
FileExistsFn g_origFileExists = nullptr;
GetFileSizeFn g_origGetFileSize = nullptr;
bool g_steamHooked = false;

// The served save (Serve). The hooks run on whichever thread the game reads saves on, so it's
// all under a lock.
std::mutex g_serveLock;
int g_servedSlot = -1;
std::string g_servedName;  // lowercase, e.g. "dismission1.sav"
std::string g_servedFrom;  // where the bytes came from, for the log
std::vector<uint8_t> g_served;
// The last save the game read through Steam (lowercase) and when (timectl::RealSeconds), also under
// g_serveLock.
std::string g_lastReadName;
double g_lastReadAt = 0.0;

std::string Lower(std::string text) {
    for (char& c : text) c = char(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// Caller holds g_serveLock.
void NoteGameRead(const std::string& saveName) {
    g_lastReadName = Lower(saveName);
    g_lastReadAt = timectl::RealSeconds();
}

// Is this the served file? Caller holds g_serveLock.
bool IsServed(const char* name) { return g_servedSlot >= 0 && name && Lower(SaveName(name)) == g_servedName; }

bool __fastcall HookedFileExists(void* self, void* unusedEdx, const char* name) {
    {
        std::lock_guard lock(g_serveLock);
        if (IsServed(name)) return true;  // even if this account has no such file
    }
    return g_origFileExists(self, unusedEdx, name);
}

int32_t __fastcall HookedGetFileSize(void* self, void* unusedEdx, const char* name) {
    {
        std::lock_guard lock(g_serveLock);
        if (IsServed(name)) return int32_t(g_served.size());
    }
    return g_origGetFileSize(self, unusedEdx, name);
}

int32_t __fastcall HookedFileRead(void* self, void* unusedEdx, const char* name, void* data, int32_t size) {
    std::string save = name ? SaveName(name) : std::string();  // "" if it isn't a Dis*.sav
    int32_t n = 0;
    bool served = false;
    {
        std::lock_guard lock(g_serveLock);
        if (IsServed(name)) {
            n = std::clamp(size, 0, int32_t(g_served.size()));
            if (n > 0) std::memcpy(data, g_served.data(), size_t(n));
            served = true;
            LOG("Save read through Steam: %s, %d bytes served from %s", name, n, g_servedFrom.c_str());
        }
        if (!save.empty()) NoteGameRead(save);
    }
    if (!served) {
        n = g_origFileRead(self, unusedEdx, name, data, size);
        if (!save.empty()) LOG("Save read through Steam: %s, %d bytes", name, n);
    }
    if (!save.empty()) PushEvent(save, false);
    return n;
}

bool __fastcall HookedFileWrite(void* self, void* unusedEdx, const char* name, const void* data, int32_t size) {
    bool ok = g_origFileWrite(self, unusedEdx, name, data, size);
    if (std::string save = name ? SaveName(name) : std::string(); !save.empty()) {
        LOG("Save written through Steam: %s, %d bytes%s", name, size, ok ? "" : " (failed)");
        if (ok) PushEvent(save, true);
    }
    return ok;
}

// Creates the four hooks (enabled in Install). False if the game has no Steam storage interface.
bool CreateSteamHooks() {
    if (game::GetVersion() != game::Version::V12) return false;
    uintptr_t storage = 0, vtable = 0;
    void* functions[kVtGetFileSize + 1] = {};
    if (!game::ReadValue(kRemoteStorageGlobal, storage) || !game::ReadValue(storage, vtable) ||
        !game::ReadMemory(vtable, functions, sizeof(functions))) {
        LOG("Steam save hooks: the game has no Steam storage interface");
        return false;
    }
    bool ok = MH_CreateHook(functions[kVtFileWrite], reinterpret_cast<void*>(&HookedFileWrite),
                            reinterpret_cast<void**>(&g_origFileWrite)) == MH_OK &&
              MH_CreateHook(functions[kVtFileRead], reinterpret_cast<void*>(&HookedFileRead),
                            reinterpret_cast<void**>(&g_origFileRead)) == MH_OK &&
              MH_CreateHook(functions[kVtFileExists], reinterpret_cast<void*>(&HookedFileExists),
                            reinterpret_cast<void**>(&g_origFileExists)) == MH_OK &&
              MH_CreateHook(functions[kVtGetFileSize], reinterpret_cast<void*>(&HookedGetFileSize),
                            reinterpret_cast<void**>(&g_origGetFileSize)) == MH_OK;
    LOG("Steam save hooks %s: FileWrite %p, FileRead %p, FileExists %p, GetFileSize %p",
        ok ? "created" : "failed", functions[kVtFileWrite], functions[kVtFileRead], functions[kVtFileExists],
        functions[kVtGetFileSize]);
    return ok;
}

}  // namespace

bool Install() {
    bool files = MH_CreateHookApi(L"kernel32", "CreateFileW", reinterpret_cast<void*>(&HookedCreateFileW),
                                  reinterpret_cast<void**>(&g_origCreateFileW)) == MH_OK &&
                 MH_CreateHookApi(L"kernel32", "CreateFileA", reinterpret_cast<void*>(&HookedCreateFileA),
                                  reinterpret_cast<void**>(&g_origCreateFileA)) == MH_OK;
    bool steam = CreateSteamHooks();
    bool enabled = MH_EnableHook(MH_ALL_HOOKS) == MH_OK;
    g_steamHooked = steam && enabled;
    LOG(files && enabled ? "Save file watch installed" : "Save file watch failed");
    return files && enabled;
}

void TakeEvents(std::vector<Event>& out) {
    std::lock_guard lock(g_lock);
    out.swap(g_pending);
    g_pending.clear();
}

std::string SlotFile(int slot) {
    if (slot >= 2 && slot <= 10) return "DisMission" + std::to_string(slot - 2) + ".sav";
    if (slot == 11 || slot == 12) return "DisAutoSave" + std::to_string(slot - 11) + ".sav";
    if (slot == 13) return "DisQuickSave.sav";
    if (slot >= 14 && slot < 14 + 30) return "Dishonored" + std::to_string(slot - 14) + ".sav";
    return {};
}

std::wstring Folder() {
    static std::mutex lock;
    static std::wstring cached;
    std::lock_guard guard(lock);
    if (!cached.empty()) return cached;
    // Steam's folder from the registry (written with forward slashes), then each account's
    // userdata folder. With several accounts, the one whose saves changed last.
    wchar_t steam[MAX_PATH]{};
    DWORD size = sizeof(steam);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, steam,
                     &size) != ERROR_SUCCESS) {
        return {};
    }
    for (wchar_t* c = steam; *c; ++c) {
        if (*c == L'/') *c = L'\\';
    }
    std::wstring userdata = std::wstring(steam) + L"\\userdata";
    WIN32_FIND_DATAW account;
    HANDLE search = FindFirstFileW((userdata + L"\\*").c_str(), &account);
    if (search == INVALID_HANDLE_VALUE) return {};
    FILETIME newest{};
    do {
        if (!(account.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || account.cFileName[0] == L'.') continue;
        std::wstring remote = userdata + L"\\" + account.cFileName + L"\\205100\\remote";
        WIN32_FILE_ATTRIBUTE_DATA info;
        if (GetFileAttributesExW(remote.c_str(), GetFileExInfoStandard, &info) &&
            CompareFileTime(&info.ftLastWriteTime, &newest) > 0) {
            newest = info.ftLastWriteTime;
            cached = remote;
        }
    } while (FindNextFileW(search, &account));
    FindClose(search);
    if (!cached.empty()) LOG("Save folder: %ls", cached.c_str());
    return cached;
}

bool ReadSlot(int slot, std::vector<uint8_t>& bytes) {
    bytes.clear();
    {
        std::lock_guard lock(g_serveLock);
        if (slot >= 0 && slot == g_servedSlot) {  // what the game gets for it now
            bytes = g_served;
            return true;
        }
    }
    std::string name = SlotFile(slot);
    std::wstring folder = Folder();
    if (name.empty() || folder.empty()) return false;
    return ReadOwnFile(folder + L"\\" + std::wstring(name.begin(), name.end()), bytes);
}

bool ReadOwnFile(const std::wstring& path, std::vector<uint8_t>& bytes) {
    bytes.clear();
    t_ourOwnAccess = true;
    FILE* f = nullptr;
    bool opened = _wfopen_s(&f, path.c_str(), L"rb") == 0 && f;
    t_ourOwnAccess = false;
    if (!opened) return false;
    fseek(f, 0, SEEK_END);
    long length = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (length > 0 && length < 64 * 1024 * 1024) {
        bytes.resize(size_t(length));
        bytes.resize(fread(bytes.data(), 1, bytes.size(), f));
    }
    fclose(f);
    return !bytes.empty();
}

bool WriteOwnFile(const std::wstring& path, const std::vector<uint8_t>& bytes) {
    t_ourOwnAccess = true;
    FILE* f = nullptr;
    bool opened = _wfopen_s(&f, path.c_str(), L"wb") == 0 && f;
    t_ourOwnAccess = false;
    if (!opened) return false;
    bool ok = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    return fclose(f) == 0 && ok;
}

uint64_t Hash(const std::vector<uint8_t>& bytes) {
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : bytes) h = (h ^ b) * 1099511628211ull;
    return h;
}

bool Serve(int slot, std::vector<uint8_t> bytes, const std::string& from) {
    std::string name = SlotFile(slot);
    if (!g_steamHooked || name.empty() || bytes.empty()) return false;
    std::lock_guard lock(g_serveLock);
    g_servedSlot = slot;
    g_servedName = Lower(name);
    g_servedFrom = from;
    g_served = std::move(bytes);
    LOG("Save: the game's reads of %s get %s (%zu bytes) until the load ends; the file itself stays as it is",
        name.c_str(), from.c_str(), g_served.size());
    return true;
}

void StopServing(const char* why) {
    std::lock_guard lock(g_serveLock);
    if (g_servedSlot < 0) return;
    LOG("Save: %s comes from its file again (%s)", SlotFile(g_servedSlot).c_str(), why);
    g_servedSlot = -1;
    g_servedName.clear();
    g_servedFrom.clear();
    std::vector<uint8_t>().swap(g_served);  // frees the memory
}

int ServedSlot() {
    std::lock_guard lock(g_serveLock);
    return g_servedSlot;
}

bool GameReadSlot(int slot, double seconds) {
    std::string name = Lower(SlotFile(slot));
    std::lock_guard lock(g_serveLock);
    return !name.empty() && name == g_lastReadName && timectl::RealSeconds() - g_lastReadAt <= seconds;
}

}  // namespace tas::savefiles
