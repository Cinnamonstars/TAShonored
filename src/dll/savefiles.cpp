#include "savefiles.h"

#include <windows.h>

#include <MinHook.h>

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
    if (!path) return;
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

}  // namespace tas::savefiles
