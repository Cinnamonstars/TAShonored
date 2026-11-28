#pragma once
#include <string>

// %LOCALAPPDATA%\TAShonored\settings.ini. Created with a short explanation on first
// load; settings that are missing (e.g. after an update added new ones) are written
// with their default value, so the file always lists everything that can be changed.
//
// The panel's Settings tab changes settings while the game runs: each module applies the
// new value at once and saves it here with the Set functions.
namespace tas::settings {
void Init();
std::wstring GetString(const wchar_t* section, const wchar_t* key, const wchar_t* defaultValue);
float GetFloat(const wchar_t* section, const wchar_t* key, float defaultValue);
bool GetBool(const wchar_t* section, const wchar_t* key, bool defaultValue);  // "1"/"0" (also "1.00")
int GetInt(const wchar_t* section, const wchar_t* key, int defaultValue);

// Write a value now (any thread). Replaces the whole line, so a "; comment" after the value is lost.
void SetString(const wchar_t* section, const wchar_t* key, const std::wstring& value);
void SetFloat(const wchar_t* section, const wchar_t* key, float value);
void SetBool(const wchar_t* section, const wchar_t* key, bool value);
void SetInt(const wchar_t* section, const wchar_t* key, int value);
}  // namespace tas::settings
