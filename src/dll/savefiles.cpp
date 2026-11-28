#include "savefiles.h"

#include <windows.h>

#include <MinHook.h>

#include <cstdio>
#include <cwctype>
#include <mutex>

#include "log.h"

namespace tas::savefiles {
namespace {

using CreateFileWFn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFileAFn = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
CreateFileWFn g_origCreateFileW = nullptr;
CreateFileAFn g_origCreateFileA = nullptr;

std::mutex g_lock;
std::vector<Event> g_pending;
thread_local bool t_ourOwnRead = false;  // ReadSlot is opening a save: not the game's doing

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

template <class Char>
void Note(const Char* path, DWORD access, DWORD disposition) {
    if (!path || t_ourOwnRead) return;
    std::string file = SaveName(path);
    if (file.empty()) return;
    bool write = (access & (GENERIC_WRITE | FILE_WRITE_DATA)) != 0 || disposition == CREATE_ALWAYS ||
                 disposition == CREATE_NEW || disposition == TRUNCATE_EXISTING;
    LOG("Save file %s: %s", write ? "write" : "read", file.c_str());
    std::lock_guard lock(g_lock);
    if (g_pending.size() < 256) g_pending.push_back({file, write});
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

}  // namespace

bool Install() {
    bool ok = MH_CreateHookApi(L"kernel32", "CreateFileW", reinterpret_cast<void*>(&HookedCreateFileW),
                               reinterpret_cast<void**>(&g_origCreateFileW)) == MH_OK &&
              MH_CreateHookApi(L"kernel32", "CreateFileA", reinterpret_cast<void*>(&HookedCreateFileA),
                               reinterpret_cast<void**>(&g_origCreateFileA)) == MH_OK &&
              MH_EnableHook(MH_ALL_HOOKS) == MH_OK;
    LOG(ok ? "Save file watch installed" : "Save file watch failed");
    return ok;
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
    std::string name = SlotFile(slot);
    std::wstring folder = Folder();
    if (name.empty() || folder.empty()) return false;
    std::wstring path = folder + L"\\" + std::wstring(name.begin(), name.end());
    t_ourOwnRead = true;
    FILE* f = nullptr;
    bool opened = _wfopen_s(&f, path.c_str(), L"rb") == 0 && f;
    t_ourOwnRead = false;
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

uint64_t Hash(const std::vector<uint8_t>& bytes) {
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : bytes) h = (h ^ b) * 1099511628211ull;
    return h;
}

}  // namespace tas::savefiles
