#include "paths.h"

#include <windows.h>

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

std::string DataFileUtf8(const wchar_t* name) {
    std::wstring wide = DataFile(name);
    int size = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string utf8(size > 0 ? size - 1 : 0, '\0');
    if (size > 0) WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, utf8.data(), size, nullptr, nullptr);
    return utf8;
}

}  // namespace tas::paths
