#pragma once
#include <string>

// Where TAShonored keeps its files: the folder %LOCALAPPDATA%\TAShonored (log, settings,
// saved panel layout). The loader also puts the injected DLL copy in its bin subfolder.
// (A comment line must not end in a backslash: C++ would join the next line onto it.)
namespace tas::paths {
const std::wstring& DataDir();
std::wstring DataFile(const wchar_t* name);
std::string DataFileUtf8(const wchar_t* name);  // for libraries that take UTF-8 paths (ImGui)

// Creates a folder and any missing parents. Returns false if it couldn't.
bool EnsureDir(const std::wstring& path);
// "2 High Overseer Campbell" for mission 1 (the menu counts from 1), "Other" if unknown.
std::wstring MissionFolder(int mission);
// Where recordings of `map` in `mission` live: replays\<mission folder>\<map>. Not created.
std::wstring RecordingsDir(int mission, const std::string& map);
// Where ghosts of `mission` live: ghosts\<mission folder> (best runs in its "best" subfolder).
std::wstring GhostsDir(int mission);
}  // namespace tas::paths
