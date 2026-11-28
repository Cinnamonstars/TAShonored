#include "hotkeys.h"

#include <windows.h>

#include <atomic>
#include <cwctype>
#include <string>

#include "determinism.h"
#include "log.h"
#include "noblind.h"
#include "overlay.h"
#include "pickups.h"
#include "practice.h"
#include "replay.h"
#include "settings.h"
#include "time_control.h"
#include "trail.h"
#include "triggers.h"

namespace tas::hotkeys {
namespace {

// A binding is a key plus the modifiers that must be held, packed into one number so three
// threads can read it without a lock (the hotkey thread polls it, the panel shows it, the game
// thread asks which keys are ours) while the Settings tab changes it:
//   bits 0-7 = virtual key code (0 = no key), bit 8 = Ctrl, bit 9 = Shift, bit 10 = Alt.
constexpr uint32_t kCtrl = 1u << 8, kShift = 1u << 9, kAlt = 1u << 10;
uint32_t VirtualKey(uint32_t key) { return key & 0xFF; }
int ModifierCount(uint32_t key) { return int((key & kCtrl) != 0) + int((key & kShift) != 0) + int((key & kAlt) != 0); }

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
    const wchar_t* name;  // key in settings.ini
    const wchar_t* defaultKey;
    const char* description;  // shown in the Settings tab
};

// Same order as the Action enum. An empty default = no key: those actions are buttons in the
// panel, and can still be given a key.
constexpr ActionInfo kActions[] = {
    {L"TogglePanel", L"Insert", "Show / hide the panel"},
    {L"MovePanel", L"Ctrl+Insert", "Interact mode (click and drag the panel)"},
    {L"Faster", L"PageUp", "Faster (up to 100%)"},
    {L"Slower", L"PageDown", "Slower (50, 25, 10, 5, 2%)"},
    {L"ResetSpeed", L"Home", "Back to 100% speed"},
    {L"Pause", L"End", "Pause / resume"},
    {L"Step", L"Delete", "Step one frame while paused (hold = repeat)"},
    {L"SavePosition", L"F7", "Save position"},
    {L"LoadPosition", L"F8", "Load position"},
    {L"ToggleTrail", L"", "Show / hide the trail"},
    {L"ToggleNoBlind", L"", "No-blind on / off"},
    {L"TogglePickups", L"", "Show / hide pickups"},
    {L"ToggleTriggers", L"", "Show / hide triggers and volumes"},
    {L"ExportGhost", L"", "Export the last attempt as a ghost"},
    {L"ImportGhost", L"", "Next ghost choice"},
    {L"RestartAttempt", L"", "New attempt"},
    {L"ToggleFixedStep", L"", "Fixed time step on / off"},
    {L"ReseedTrace", L"", "Reseed random numbers now"},
    {L"RecordInputs", L"", "Record from the next load / stop"},
    {L"RecordMissionStart", L"", "Record from the mission start"},
    {L"ReplayInputs", L"", "Replay from the next load / stop"},
    {L"StopInputs", L"", "Stop recording or replaying"},
    {L"TakeOver", L"", "Take over a replay"},
    {L"Rewind", L"", "Rewind"},
    {L"Unload", L"Ctrl+End", "Unload TAShonored"},
};
static_assert(sizeof(kActions) / sizeof(kActions[0]) == size_t(Action::Count));

std::atomic<uint32_t> g_keys[size_t(Action::Count)];
std::atomic<uint32_t> g_generation{0};
KeyState g_states[size_t(Action::Count)];  // hotkey thread only

// Rebinding: the panel sets g_capture, the hotkey thread does the rest.
std::atomic<int> g_capture{-1};
int g_captureSeen = -1;            // hotkey thread: the capture the last Poll worked on
bool g_captureWasDown[256] = {};   // hotkey thread
bool g_nameable[256] = {};         // keys that have a name (filled by LoadSettings)

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = wchar_t(std::towlower(c));
    return s;
}

// Key names as written in settings.ini and shown in the panel. The first spelling is the one
// shown; the others are also accepted when reading.
struct Named {
    const wchar_t* name;
    int vk;
};
constexpr Named kNames[] = {
    {L"Insert", VK_INSERT}, {L"Delete", VK_DELETE}, {L"Del", VK_DELETE}, {L"Home", VK_HOME},
    {L"End", VK_END}, {L"PageUp", VK_PRIOR}, {L"PgUp", VK_PRIOR}, {L"PageDown", VK_NEXT},
    {L"PgDn", VK_NEXT}, {L"Pause", VK_PAUSE}, {L"ScrollLock", VK_SCROLL}, {L"Up", VK_UP},
    {L"Down", VK_DOWN}, {L"Left", VK_LEFT}, {L"Right", VK_RIGHT}, {L"Space", VK_SPACE},
    {L"Tab", VK_TAB}, {L"Backspace", VK_BACK}, {L"Enter", VK_RETURN},
    {L"NumpadAdd", VK_ADD}, {L"NumpadSubtract", VK_SUBTRACT}, {L"NumpadMultiply", VK_MULTIPLY},
    {L"NumpadDivide", VK_DIVIDE}, {L"NumpadDecimal", VK_DECIMAL},
    {L"Comma", VK_OEM_COMMA}, {L"Period", VK_OEM_PERIOD}, {L"Minus", VK_OEM_MINUS},
    {L"Equals", VK_OEM_PLUS}, {L"Semicolon", VK_OEM_1}, {L"Slash", VK_OEM_2}, {L"Backtick", VK_OEM_3},
    {L"LeftBracket", VK_OEM_4}, {L"Backslash", VK_OEM_5}, {L"RightBracket", VK_OEM_6},
    {L"Quote", VK_OEM_7}, {L"MouseMiddle", VK_MBUTTON}, {L"Mouse4", VK_XBUTTON1}, {L"Mouse5", VK_XBUTTON2},
};

int VirtualKeyFromName(const std::wstring& rawName) {
    std::wstring n = Lower(rawName);
    if (n.size() == 1 && n[0] >= L'a' && n[0] <= L'z') return 'A' + (n[0] - L'a');
    if (n.size() == 1 && n[0] >= L'0' && n[0] <= L'9') return n[0];
    if (n.size() >= 2 && n[0] == L'f' && iswdigit(n[1])) {
        int f = _wtoi(n.c_str() + 1);
        if (f >= 1 && f <= 24) return VK_F1 + f - 1;
    }
    if (n.rfind(L"numpad", 0) == 0 && n.size() == 7 && iswdigit(n[6])) return VK_NUMPAD0 + (n[6] - L'0');
    for (const auto& entry : kNames) {
        if (n == Lower(entry.name)) return entry.vk;
    }
    return 0;
}

// The other way round: the name of a virtual key, or "" if it has none.
std::wstring NameOfVirtualKey(int vk) {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::wstring(1, wchar_t(vk));
    if (vk >= VK_F1 && vk <= VK_F24) return L"F" + std::to_wstring(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return L"Numpad" + std::to_wstring(vk - VK_NUMPAD0);
    for (const auto& entry : kNames) {
        if (entry.vk == vk) return entry.name;
    }
    return {};
}

// "Ctrl+Shift+F7"; "" for no key.
std::wstring KeyText(uint32_t key) {
    if (!VirtualKey(key)) return {};
    std::wstring text;
    if (key & kCtrl) text += L"Ctrl+";
    if (key & kShift) text += L"Shift+";
    if (key & kAlt) text += L"Alt+";
    return text + NameOfVirtualKey(int(VirtualKey(key)));
}

// Parses "Ctrl+Shift+F7" style text. Empty or "None" = no key. Returns false if the key name
// is unknown.
bool Parse(const std::wstring& text, uint32_t& out) {
    if (text.empty() || Lower(text) == L"none") {
        out = 0;  // never fires
        return true;
    }
    uint32_t key = 0;
    size_t start = 0;
    while (start <= text.size()) {
        size_t plus = text.find(L'+', start);
        std::wstring part = text.substr(start, plus == std::wstring::npos ? std::wstring::npos : plus - start);
        // trim spaces
        while (!part.empty() && part.front() == L' ') part.erase(part.begin());
        while (!part.empty() && part.back() == L' ') part.pop_back();
        std::wstring lower = Lower(part);
        if (lower == L"ctrl" || lower == L"control") {
            key |= kCtrl;
        } else if (lower == L"shift") {
            key |= kShift;
        } else if (lower == L"alt") {
            key |= kAlt;
        } else if (!part.empty()) {
            int vk = VirtualKeyFromName(part);
            if (!vk) return false;
            key = (key & ~0xFFu) | uint32_t(vk);
        }
        if (plus == std::wstring::npos) break;
        start = plus + 1;
    }
    if (!VirtualKey(key)) return false;
    out = key;
    return true;
}

bool IsKeyDown(int virtualKey) { return (GetAsyncKeyState(virtualKey) & 0x8000) != 0; }

void SetKey(size_t action, uint32_t key) {
    g_keys[action] = key;
    ++g_generation;
    settings::SetString(L"Hotkeys", kActions[action].name, KeyText(key));
}

// While a key is being captured for the Settings tab (hotkey thread). Returns true while
// capturing: no hotkeys fire then.
bool TickCapture(bool focused, bool ctrl, bool shift, bool alt) {
    int action = g_capture.load();
    if (action < 0) {
        g_captureSeen = -1;
        return false;
    }
    // On the first poll of a capture, keys already held (e.g. the click on "Set") don't count.
    bool fresh = action != g_captureSeen;
    g_captureSeen = action;
    for (int vk = 1; vk < 256; ++vk) {
        if (!g_nameable[vk] && vk != VK_ESCAPE) continue;
        bool down = focused && IsKeyDown(vk);
        bool pressed = down && !g_captureWasDown[vk] && !fresh;
        g_captureWasDown[vk] = down;
        if (!pressed) continue;

        if (vk == VK_ESCAPE) {
            overlay::Toast("Key not changed");
        } else {
            uint32_t key = uint32_t(vk) | (ctrl ? kCtrl : 0) | (shift ? kShift : 0) | (alt ? kAlt : 0);
            SetKey(size_t(action), key);
            std::string message = std::string(kActions[action].description) + ": " + Label(Action(action));
            overlay::Toast(message.c_str());
            LOG("Hotkey %ls set to %ls", kActions[action].name, KeyText(key).c_str());
        }
        // The key is still held: it mustn't fire an action when the capture ends.
        for (KeyState& s : g_states) s.wasDown = true;
        g_capture.compare_exchange_strong(action, -1);
        return true;
    }
    return true;
}

}  // namespace

void LoadSettings() {
    for (int vk = 1; vk < 256; ++vk) g_nameable[vk] = !NameOfVirtualKey(vk).empty();
    for (size_t i = 0; i < size_t(Action::Count); ++i) {
        const ActionInfo& a = kActions[i];
        std::wstring text = settings::GetString(L"Hotkeys", a.name, a.defaultKey);
        uint32_t key = 0;
        if (!Parse(text, key)) {
            LOG("settings.ini: unknown key '%ls' for %ls, using %ls", text.c_str(), a.name, a.defaultKey);
            Parse(a.defaultKey, key);
        }
        g_keys[i] = key;
    }
    LOG("Hotkeys loaded");
}

void Poll() {
    // Only react while the game window is focused, so typing elsewhere is safe.
    HWND game = overlay::GameWindow();
    bool focused = game && GetForegroundWindow() == game;
    bool ctrl = IsKeyDown(VK_CONTROL), shift = IsKeyDown(VK_SHIFT), alt = IsKeyDown(VK_MENU);
    double now = timectl::RealSeconds();
    if (TickCapture(focused, ctrl, shift, alt)) return;

    // A binding needs the modifiers it names; other held modifiers don't matter, since Shift and
    // Ctrl are also game keys (sprint, block). Only when two bindings share a key (End and Ctrl+End)
    // does the one naming more of the held modifiers win.
    uint32_t keys[size_t(Action::Count)];
    for (size_t i = 0; i < size_t(Action::Count); ++i) keys[i] = g_keys[i].load(std::memory_order_relaxed);
    auto matches = [&](uint32_t key) {
        return VirtualKey(key) && (!(key & kCtrl) || ctrl) && (!(key & kShift) || shift) && (!(key & kAlt) || alt);
    };

    for (size_t i = 0; i < size_t(Action::Count); ++i) {
        uint32_t key = keys[i];
        bool down = focused && matches(key) && IsKeyDown(int(VirtualKey(key)));
        for (size_t j = 0; down && j < size_t(Action::Count); ++j) {
            uint32_t other = keys[j];
            if (j != i && VirtualKey(other) == VirtualKey(key) && matches(other) &&
                ModifierCount(other) > ModifierCount(key)) {
                down = false;
            }
        }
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
            case Action::SavePosition: practice::SavePosition(); break;
            case Action::LoadPosition:
                // Teleporting would ruin a recording (and it writes the pawn mid-frame).
                if (replay::Busy()) {
                    overlay::Toast("Position load is off while recording");
                } else {
                    practice::LoadPosition();
                }
                break;
            case Action::ToggleTrail: trail::Toggle(); break;
            case Action::ToggleNoBlind: noblind::Toggle(); break;
            case Action::TogglePickups: pickups::Toggle(); break;
            case Action::ToggleTriggers: triggers::Toggle(); break;
            case Action::ExportGhost: trail::ExportGhost(); break;
            case Action::ImportGhost: trail::NextGhost(); break;
            case Action::RestartAttempt:
                trail::NewAttempt();
                overlay::Toast("New attempt");
                break;
            case Action::ToggleFixedStep: determinism::ToggleFixedStep(); break;
            case Action::ReseedTrace: determinism::ReseedAndTrace(); break;
            case Action::RecordInputs: replay::ToggleRecord(); break;
            case Action::RecordMissionStart: replay::RecordFromMissionStart(); break;
            case Action::ReplayInputs: replay::ToggleReplay(); break;
            case Action::StopInputs: replay::Stop(); break;
            case Action::TakeOver: replay::TakeOver(); break;
            case Action::Rewind: replay::Rewind(); break;
            case Action::Unload: overlay::RequestUnload(); break;
            default: break;
        }
    }
}

std::string Label(Action action) {
    std::string label;
    for (wchar_t c : KeyText(g_keys[size_t(action)].load(std::memory_order_relaxed))) {
        label.push_back(static_cast<char>(c));  // key names are ASCII
    }
    return label;
}

const char* Description(Action action) { return kActions[size_t(action)].description; }

std::vector<int> BoundVirtualKeys() {
    std::vector<int> keys;
    for (const auto& k : g_keys) {
        if (uint32_t vk = VirtualKey(k.load(std::memory_order_relaxed))) keys.push_back(int(vk));
    }
    return keys;
}

uint32_t Generation() { return g_generation; }

void StartCapture(Action action) { g_capture = int(action); }
void CancelCapture() { g_capture = -1; }
int Capturing() { return g_capture; }

void Clear(Action action) { SetKey(size_t(action), 0); }

bool Conflicts(Action action) {
    uint32_t key = g_keys[size_t(action)];
    if (!VirtualKey(key)) return false;
    for (size_t j = 0; j < size_t(Action::Count); ++j) {
        if (j != size_t(action) && g_keys[j] == key) return true;
    }
    return false;
}

}  // namespace tas::hotkeys
