#include "paths.h"

#include <windows.h>

#include "game.h"

namespace tas::paths {

const std::wstring& DataDir() {
    static const std::wstring dir = [] {
        wchar_t base[MAX_PATH]{};
        if (!GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH)) GetTempPathW(MAX_PATH, base);
        std::wstring d = std::wstring(base) + L"\\TAShonored";
        CreateDirectoryW(d.c_str(), nullptr);  // fine if it already exists
        return d;
    }();
    return dir;
}

std::wstring DataFile(const wchar_t* name) { return DataDir() + L"\\" + name; }

bool EnsureDir(const std::wstring& path) {
    // CreateDirectoryW makes one level, so make each parent first (it fails harmlessly on ones
    // that exist).
    for (size_t slash = path.find(L'\\', 3); slash != std::wstring::npos; slash = path.find(L'\\', slash + 1)) {
        CreateDirectoryW(path.substr(0, slash).c_str(), nullptr);
    }
    return CreateDirectoryW(path.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}

std::wstring MissionFolder(int mission) {
    const char* name = game::MissionName(mission);
    if (!name) return L"Other";
    std::wstring folder = std::to_wstring(mission + 1) + L" ";
    for (const char* c = name; *c; ++c) folder.push_back(wchar_t(*c));  // ASCII
    return folder;
}

std::wstring RecordingsDir(int mission, const std::string& map) {
    std::wstring dir = DataDir() + L"\\replays\\" + MissionFolder(mission) + L"\\";
    for (char c : map.empty() ? std::string("no map") : map) dir.push_back(wchar_t(c));
    return dir;
}

std::wstring GhostsDir(int mission) { return DataDir() + L"\\ghosts\\" + MissionFolder(mission); }

std::string DataFileUtf8(const wchar_t* name) {
    std::wstring wide = DataFile(name);
    int size = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string utf8(size > 0 ? size - 1 : 0, '\0');
    if (size > 0) WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, utf8.data(), size, nullptr, nullptr);
    return utf8;
}

}  // namespace tas::paths
