#pragma once
#include <string>

// Where TAShonored keeps its files: the folder %LOCALAPPDATA%\TAShonored (log, settings,
// saved panel layout). The loader also puts the injected DLL copy in its bin subfolder.
// (A comment line must not end in a backslash: C++ would join the next line onto it.)
namespace tas::paths {
const std::wstring& DataDir();
std::wstring DataFile(const wchar_t* name);
std::string DataFileUtf8(const wchar_t* name);  // for libraries that take UTF-8 paths (ImGui)
}  // namespace tas::paths
