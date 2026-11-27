#pragma once
#include <string>

// Where TAShonored keeps its files: %LOCALAPPDATA%\TAShonored\
// (log, saved panel layout). The loader also puts the injected DLL copy in its bin\ subfolder.
namespace tas::paths {
const std::wstring& DataDir();
std::wstring DataFile(const wchar_t* name);
std::string DataFileUtf8(const wchar_t* name);  // for libraries that take UTF-8 paths (ImGui)
}  // namespace tas::paths
