#include "hotkeys.h"

#include <windows.h>

#include <cwctype>
#include <string>

#include "log.h"
#include "overlay.h"
#include "paths.h"
#include "time_control.h"

namespace tas::hotkeys {
namespace {

// A key plus the modifiers that must be held. A binding without Ctrl only fires
// while Ctrl is *not* held, so "End" and "Ctrl+End" can do different things.
struct Binding {
    int vk = 0;
    bool ctrl = false, shift = false, alt = false;
    std::string label;  // shown in the overlay
};

// Turns "key is held" into "key was just pressed", and optionally repeats while held.
struct KeyState {
    bool wasDown = false;
    double downSince = 0.0;
    double lastRepeat = 0.0;

    bool Pressed(bool down) {
        bool pressed = down && !wasDown;
        wasDown = down;
        return pressed;
    }
    // Fires once on press, then after `delay` seconds every `interval` seconds while held.
    bool PressedOrRepeat(bool down, double now, double delay, double interval) {
        if (Pressed(down)) {
            downSince = lastRepeat = now;
            return true;
        }
        if (down && now - downSince >= delay && now - lastRepeat >= interval) {
            lastRepeat = now;
            return true;
        }
        return false;
    }
};

struct ActionInfo {
    const wchar_t* name;        // key in settings.ini
    const wchar_t* defaultKey;
    const char* description;    // comment in settings.ini
};

constexpr ActionInfo kActions[] = {
    {L"TogglePanel", L"Insert", "show/hide the panel"},
    {L"MovePanel", L"Ctrl+Insert", "move the panel (drag with the middle mouse button)"},
    {L"Faster", L"PageUp", "faster (up to 100%)"},
    {L"Slower", L"PageDown", "slower (50, 25, 10, 5, 2%)"},
    {L"ResetSpeed", L"Home", "back to 100% speed"},
    {L"Pause", L"End", "pause / resume"},
    {L"Step", L"Delete", "while paused: one frame (hold to repeat)"},
    {L"Unload", L"Ctrl+End", "unload TAShonored"},
};
static_assert(sizeof(kActions) / sizeof(kActions[0]) == size_t(Action::Count));

Binding g_bindings[size_t(Action::Count)];
KeyState g_states[size_t(Action::Count)];

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = wchar_t(std::towlower(c));
    return s;
}

int VirtualKeyFromName(const std::wstring& rawName) {
    std::wstring n = Lower(rawName);
    if (n.size() == 1 && n[0] >= L'a' && n[0] <= L'z') return 'A' + (n[0] - L'a');
    if (n.size() == 1 && n[0] >= L'0' && n[0] <= L'9') return n[0];
    if (n.size() >= 2 && n[0] == L'f' && iswdigit(n[1])) {
        int f = _wtoi(n.c_str() + 1);
        if (f >= 1 && f <= 24) return VK_F1 + f - 1;
    }
    if (n.rfind(L"numpad", 0) == 0 && n.size() == 7 && iswdigit(n[6])) return VK_NUMPAD0 + (n[6] - L'0');
    struct Named {
        const wchar_t* name;
        int vk;
    };
    static const Named kNames[] = {
        {L"insert", VK_INSERT}, {L"delete", VK_DELETE}, {L"del", VK_DELETE}, {L"home", VK_HOME},
        {L"end", VK_END}, {L"pageup", VK_PRIOR}, {L"pgup", VK_PRIOR}, {L"pagedown", VK_NEXT},
        {L"pgdn", VK_NEXT}, {L"pause", VK_PAUSE}, {L"scrolllock", VK_SCROLL}, {L"up", VK_UP},
        {L"down", VK_DOWN}, {L"left", VK_LEFT}, {L"right", VK_RIGHT}, {L"space", VK_SPACE},
        {L"tab", VK_TAB}, {L"backspace", VK_BACK}, {L"enter", VK_RETURN},
        {L"numpadadd", VK_ADD}, {L"numpadsubtract", VK_SUBTRACT}, {L"numpadmultiply", VK_MULTIPLY},
        {L"numpaddivide", VK_DIVIDE}, {L"numpaddecimal", VK_DECIMAL},
        {L"comma", VK_OEM_COMMA}, {L"period", VK_OEM_PERIOD}, {L"minus", VK_OEM_MINUS},
        {L"equals", VK_OEM_PLUS}, {L"semicolon", VK_OEM_1}, {L"slash", VK_OEM_2}, {L"backtick", VK_OEM_3},
        {L"leftbracket", VK_OEM_4}, {L"backslash", VK_OEM_5}, {L"rightbracket", VK_OEM_6},
        {L"quote", VK_OEM_7}, {L"mousemiddle", VK_MBUTTON}, {L"mouse4", VK_XBUTTON1}, {L"mouse5", VK_XBUTTON2},
    };
    for (const auto& entry : kNames) {
        if (n == entry.name) return entry.vk;
    }
    return 0;
}

// Parses "Ctrl+Shift+F7" style text. Returns false if the key name is unknown.
bool Parse(const std::wstring& text, Binding& out) {
    Binding b;
    size_t start = 0;
    while (start <= text.size()) {
        size_t plus = text.find(L'+', start);
        std::wstring part = text.substr(start, plus == std::wstring::npos ? std::wstring::npos : plus - start);
        // trim spaces
        while (!part.empty() && part.front() == L' ') part.erase(part.begin());
        while (!part.empty() && part.back() == L' ') part.pop_back();
        std::wstring lower = Lower(part);
        if (lower == L"ctrl" || lower == L"control") {
            b.ctrl = true;
        } else if (lower == L"shift") {
            b.shift = true;
        } else if (lower == L"alt") {
            b.alt = true;
        } else if (!part.empty()) {
            b.vk = VirtualKeyFromName(part);
            if (!b.vk) return false;
        }
        if (plus == std::wstring::npos) break;
        start = plus + 1;
    }
    if (!b.vk) return false;
    for (wchar_t c : text) {
        if (c != L' ') b.label.push_back(static_cast<char>(c));  // key names are ASCII
    }
    out = b;
    return true;
}

void WriteDefaultSettings(const std::wstring& path) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"w") || !f) return;
    fputs("; TAShonored settings. Changes apply the next time TAShonored is loaded.\n"
          "; Keys: A-Z, 0-9, F1-F24, Insert, Delete, Home, End, PageUp, PageDown, Pause, ScrollLock,\n"
          ";       Up, Down, Left, Right, Space, Tab, Backspace, Enter, Numpad0-9, NumpadAdd,\n"
          ";       NumpadSubtract, NumpadMultiply, NumpadDivide, NumpadDecimal, Comma, Period, Minus,\n"
          ";       Equals, Semicolon, Slash, Backtick, LeftBracket, Backslash, RightBracket, Quote,\n"
          ";       MouseMiddle, Mouse4, Mouse5\n"
          "; Modifiers: Ctrl+, Shift+, Alt+   (e.g. Ctrl+Shift+F7)\n\n[Hotkeys]\n",
          f);
    for (const auto& a : kActions) fprintf(f, "%-12ls= %-12ls ; %s\n", a.name, a.defaultKey, a.description);
    fclose(f);
}

bool IsKeyDown(int virtualKey) { return (GetAsyncKeyState(virtualKey) & 0x8000) != 0; }

}  // namespace

void LoadSettings() {
    std::wstring path = paths::DataFile(L"settings.ini");
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) WriteDefaultSettings(path);

    for (size_t i = 0; i < size_t(Action::Count); ++i) {
        const ActionInfo& a = kActions[i];
        wchar_t buffer[64]{};
        GetPrivateProfileStringW(L"Hotkeys", a.name, a.defaultKey, buffer, 64, path.c_str());
        std::wstring text = buffer;
        if (size_t semicolon = text.find(L';'); semicolon != std::wstring::npos) text.resize(semicolon);
        if (!Parse(text, g_bindings[i])) {
            LOG("settings.ini: unknown key '%ls' for %ls, using %ls", text.c_str(), a.name, a.defaultKey);
            Parse(a.defaultKey, g_bindings[i]);
        }
    }
    LOG("Hotkeys loaded from %ls", path.c_str());
}

void Poll() {
    // Only react while the game window is focused, so typing elsewhere is safe.
    HWND game = overlay::GameWindow();
    bool focused = game && GetForegroundWindow() == game;
    bool ctrl = IsKeyDown(VK_CONTROL), shift = IsKeyDown(VK_SHIFT), alt = IsKeyDown(VK_MENU);
    double now = timectl::RealSeconds();

    for (size_t i = 0; i < size_t(Action::Count); ++i) {
        const Binding& b = g_bindings[i];
        bool down = focused && b.vk && IsKeyDown(b.vk) && b.ctrl == ctrl && b.shift == shift && b.alt == alt;
        auto action = Action(i);
        bool fire = action == Action::Step ? g_states[i].PressedOrRepeat(down, now, 0.4, 0.08)  // ~12 frames/s
                                           : g_states[i].Pressed(down);
        if (!fire) continue;
        switch (action) {
            case Action::TogglePanel: overlay::TogglePanel(); break;
            case Action::MovePanel: overlay::ToggleLayoutMode(); break;
            case Action::Faster: timectl::SpeedUp(); break;
            case Action::Slower: timectl::SpeedDown(); break;
            case Action::ResetSpeed: timectl::ResetSpeed(); break;
            case Action::Pause: timectl::TogglePause(); break;
            case Action::Step: timectl::StepFrame(); break;
            case Action::Unload: overlay::RequestUnload(); break;
            default: break;
        }
    }
}

const char* Label(Action action) { return g_bindings[size_t(action)].label.c_str(); }

}  // namespace tas::hotkeys
