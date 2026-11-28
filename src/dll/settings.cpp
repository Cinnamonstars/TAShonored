#include "settings.h"

#include <windows.h>

#include <cstdio>
#include <cwchar>

#include "paths.h"

namespace tas::settings {
namespace {

const std::wstring& Path() {
    static const std::wstring path = paths::DataFile(L"settings.ini");
    return path;
}

}  // namespace

void Init() {
    if (GetFileAttributesW(Path().c_str()) != INVALID_FILE_ATTRIBUTES) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, Path().c_str(), L"w") || !f) return;
    fputs("; TAShonored settings. Changes apply the next time TAShonored is loaded.\n"
          ";\n"
          "; [Hotkeys] keys: A-Z, 0-9, F1-F24, Insert, Delete, Home, End, PageUp, PageDown, Pause,\n"
          ";   ScrollLock, Up, Down, Left, Right, Space, Tab, Backspace, Enter, Numpad0-9, NumpadAdd,\n"
          ";   NumpadSubtract, NumpadMultiply, NumpadDivide, NumpadDecimal, Comma, Period, Minus, Equals,\n"
          ";   Semicolon, Slash, Backtick, LeftBracket, Backslash, RightBracket, Quote, MouseMiddle,\n"
          ";   Mouse4, Mouse5. Modifiers: Ctrl+, Shift+, Alt+ (e.g. Ctrl+Shift+F7). Empty = no key.\n"
          ";\n"
          "; [Panel] ClickButton: mouse button for the panel's buttons (Left, Right, Middle, Mouse4,\n"
          ";   Mouse5). The game sees the click too: with Left, the Esc menu item under the panel\n"
          ";   gets clicked as well.\n"
          ";\n"
          "; [NoBlind] MaxDarkness: how dark a fade-to-black may get while the blindness toggle is on\n"
          ";   (0 = never dark, 1 = normal).\n\n",
          f);
    fclose(f);
}

std::wstring GetString(const wchar_t* section, const wchar_t* key, const wchar_t* defaultValue) {
    wchar_t buffer[128]{};
    // "\x01" can't appear in a real value, so getting it back means the key is missing.
    GetPrivateProfileStringW(section, key, L"\x01", buffer, 128, Path().c_str());
    if (wcscmp(buffer, L"\x01") == 0) {
        WritePrivateProfileStringW(section, key, defaultValue, Path().c_str());
        return defaultValue;
    }
    std::wstring value = buffer;
    if (size_t comment = value.find(L';'); comment != std::wstring::npos) value.resize(comment);
    while (!value.empty() && value.back() == L' ') value.pop_back();
    return value;
}

float GetFloat(const wchar_t* section, const wchar_t* key, float defaultValue) {
    wchar_t text[32];
    swprintf_s(text, L"%.2f", defaultValue);
    std::wstring value = GetString(section, key, text);
    wchar_t* end = nullptr;
    float result = wcstof(value.c_str(), &end);
    return end == value.c_str() ? defaultValue : result;
}

}  // namespace tas::settings
