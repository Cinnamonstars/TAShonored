#pragma once
#include <string>

// %LOCALAPPDATA%\TAShonored\settings.ini. Created with a short explanation on first
// load; settings that are missing (e.g. after an update added new ones) are written
// with their default value, so the file always lists everything that can be changed.
namespace tas::settings {
void Init();
std::wstring GetString(const wchar_t* section, const wchar_t* key, const wchar_t* defaultValue);
float GetFloat(const wchar_t* section, const wchar_t* key, float defaultValue);
}  // namespace tas::settings
