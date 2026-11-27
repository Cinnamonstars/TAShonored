// TAShonoredLoader: loads TAShonored.dll into a running Dishonored.exe.
//
// HOW INJECTION WORKS
// 1. Find the Dishonored.exe process and open it with the right permissions.
// 2. Write the full path of TAShonored.dll into the game's memory.
// 3. Start a thread inside the game whose start function is LoadLibraryW and
//    whose argument is that path. Windows then loads our DLL into the game,
//    exactly as if the game had loaded it itself, and runs its DllMain.
// LoadLibraryW sits at the same address in every 32-bit process (kernel32.dll is
// mapped at the same base), which is why this loader must also be 32-bit.
//
// Nothing in the game folder is modified. Close the game (or press Ctrl+End
// in-game) and the tool is gone.
//
// We inject a *copy* of the DLL (in %LOCALAPPDATA%\TAShonored\bin\). Windows locks a
// loaded DLL file; with a copy, TAShonored.dll can be rebuilt while the game runs.

#include <windows.h>
#include <tlhelp32.h>

#include <cstdio>
#include <cwchar>
#include <string>

namespace {

DWORD FindProcess(const wchar_t* exeName) {
    DWORD pid = 0;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W entry{sizeof(entry)};
    for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
        if (_wcsicmp(entry.szExeFile, exeName) == 0) {
            pid = entry.th32ProcessID;
            break;
        }
    }
    CloseHandle(snapshot);
    return pid;
}

// True if any module whose name starts with `prefix` is loaded (our copies are TAShonored-<n>.dll).
bool IsModuleLoaded(DWORD pid, const wchar_t* prefix) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    MODULEENTRY32W entry{sizeof(entry)};
    for (BOOL ok = Module32FirstW(snapshot, &entry); ok; ok = Module32NextW(snapshot, &entry)) {
        if (_wcsnicmp(entry.szModule, prefix, wcslen(prefix)) == 0) {
            found = true;
            break;
        }
    }
    CloseHandle(snapshot);
    return found;
}

std::wstring DataDir() {
    wchar_t base[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH)) GetTempPathW(MAX_PATH, base);
    std::wstring dir = std::wstring(base) + L"\\TAShonored";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

// Copies the DLL to %LOCALAPPDATA%\TAShonored\bin\TAShonored-<time>.dll and deletes older
// copies that are no longer in use. Returns the copy's path, or an empty string on failure.
std::wstring MakeInjectableCopy(const std::wstring& dllPath) {
    std::wstring binDir = DataDir() + L"\\bin";
    CreateDirectoryW(binDir.c_str(), nullptr);

    WIN32_FIND_DATAW found;
    HANDLE search = FindFirstFileW((binDir + L"\\TAShonored-*.dll").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            DeleteFileW((binDir + L"\\" + found.cFileName).c_str());  // fails harmlessly if still loaded
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }

    std::wstring copy = binDir + L"\\TAShonored-" + std::to_wstring(GetTickCount64()) + L".dll";
    if (!CopyFileW(dllPath.c_str(), copy.c_str(), FALSE)) {
        wprintf(L"Could not copy the DLL to %ls (error %lu).\n", copy.c_str(), GetLastError());
        return {};
    }
    return copy;
}

struct WindowSearch {
    DWORD pid;
    bool found;
};

BOOL CALLBACK FindVisibleWindow(HWND window, LPARAM param) {
    auto* search = reinterpret_cast<WindowSearch*>(param);
    DWORD windowPid = 0;
    GetWindowThreadProcessId(window, &windowPid);
    if (windowPid == search->pid && IsWindowVisible(window)) {
        search->found = true;
        return FALSE;  // stop enumerating
    }
    return TRUE;
}

bool HasVisibleWindow(DWORD pid) {
    WindowSearch search{pid, false};
    EnumWindows(FindVisibleWindow, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

std::wstring DllPathNextToLoader() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring result(path);
    result.resize(result.find_last_of(L'\\') + 1);
    return result + L"TAShonored.dll";
}

bool Inject(DWORD pid, const std::wstring& dllPath) {
    HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                     PROCESS_VM_WRITE | PROCESS_VM_READ,
                                 FALSE, pid);
    if (!process) {
        wprintf(L"Could not open Dishonored.exe (error %lu).\n", GetLastError());
        return false;
    }

    size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    void* remotePath = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    bool ok = remotePath && WriteProcessMemory(process, remotePath, dllPath.c_str(), bytes, nullptr);
    if (ok) {
        auto loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
        HANDLE thread = CreateRemoteThread(process, nullptr, 0, loadLibrary, remotePath, 0, nullptr);
        if (thread) {
            WaitForSingleObject(thread, 10000);
            DWORD moduleHandle = 0;  // LoadLibraryW's return value; 0 means it failed
            GetExitCodeThread(thread, &moduleHandle);
            ok = moduleHandle != 0;
            CloseHandle(thread);
            if (!ok) wprintf(L"LoadLibraryW failed inside the game.\n");
        } else {
            wprintf(L"CreateRemoteThread failed (error %lu).\n", GetLastError());
            ok = false;
        }
    }
    if (remotePath) VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
    CloseHandle(process);
    return ok;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    bool waitForEnter = true;
    for (int i = 1; i < argc; ++i) {
        if (_wcsicmp(argv[i], L"--no-wait") == 0) waitForEnter = false;
    }
    auto finish = [&](int code) {
        if (waitForEnter) {
            wprintf(L"Press Enter to close.\n");
            (void)getwchar();
        }
        return code;
    };

    std::wstring dllPath = DllPathNextToLoader();
    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        wprintf(L"TAShonored.dll not found next to the loader:\n  %ls\n", dllPath.c_str());
        return finish(1);
    }

    DWORD pid = FindProcess(L"Dishonored.exe");
    if (!pid) {
        wprintf(L"Waiting for Dishonored.exe to start...\n");
        while (!(pid = FindProcess(L"Dishonored.exe"))) Sleep(500);
    }
    // Wait until the game has a window, so it's past early startup.
    if (!HasVisibleWindow(pid)) {
        wprintf(L"Waiting for the game window...\n");
        while (!HasVisibleWindow(pid)) Sleep(500);
        Sleep(2000);
    }

    if (IsModuleLoaded(pid, L"TAShonored")) {
        wprintf(L"TAShonored is already loaded. Press Ctrl+End in-game to unload it first.\n");
        return finish(1);
    }

    std::wstring copy = MakeInjectableCopy(dllPath);
    if (copy.empty()) return finish(1);

    wprintf(L"Injecting into Dishonored.exe (pid %lu)...\n", pid);
    if (!Inject(pid, copy)) {
        wprintf(L"Failed. See %ls\\TAShonored.log if it exists.\n", DataDir().c_str());
        return finish(1);
    }
    wprintf(L"Done. TAShonored is running in-game (Insert = panel, Ctrl+End = unload).\n");
    return finish(0);
}
