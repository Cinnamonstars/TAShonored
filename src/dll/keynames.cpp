#include "keynames.h"

#include <windows.h>

#include <cstring>
#include <vector>

namespace tas::keynames {

std::string UnrealKeyName(int vk) {
    static const char* const digits[] = {"Zero", "One", "Two", "Three", "Four",
                                         "Five", "Six", "Seven", "Eight", "Nine"};
    if (vk >= 'A' && vk <= 'Z') return std::string(1, char(vk));
    if (vk >= '0' && vk <= '9') return digits[vk - '0'];
    if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return std::string("NumPad") + digits[vk - VK_NUMPAD0];
    switch (vk) {
        case VK_INSERT: return "Insert";
        case VK_DELETE: return "Delete";
        case VK_HOME: return "Home";
        case VK_END: return "End";
        case VK_PRIOR: return "PageUp";
        case VK_NEXT: return "PageDown";
        case VK_PAUSE: return "Pause";
        case VK_SCROLL: return "ScrollLock";
        case VK_UP: return "Up";
        case VK_DOWN: return "Down";
        case VK_LEFT: return "Left";
        case VK_RIGHT: return "Right";
        case VK_SPACE: return "SpaceBar";
        case VK_TAB: return "Tab";
        case VK_BACK: return "BackSpace";
        case VK_RETURN: return "Enter";
        case VK_LBUTTON: return "LeftMouseButton";
        case VK_RBUTTON: return "RightMouseButton";
        case VK_MBUTTON: return "MiddleMouseButton";
        case VK_XBUTTON1: return "ThumbMouseButton";
        case VK_XBUTTON2: return "ThumbMouseButton2";
        case VK_ADD: return "Add";
        case VK_SUBTRACT: return "Subtract";
        case VK_MULTIPLY: return "Multiply";
        case VK_DIVIDE: return "Divide";
        case VK_DECIMAL: return "Decimal";
        // UE3's names for the rest of the keyboard (the engine's virtual-key table). A name the
        // game doesn't have is skipped where it matters (replay.cpp's Recording::keyNames).
        case VK_ESCAPE: return "Escape";
        case VK_CAPITAL: return "CapsLock";
        case VK_NUMLOCK: return "NumLock";
        case VK_LSHIFT: return "LeftShift";
        case VK_RSHIFT: return "RightShift";
        case VK_LCONTROL: return "LeftControl";
        case VK_RCONTROL: return "RightControl";
        case VK_LMENU: return "LeftAlt";
        case VK_RMENU: return "RightAlt";
        case VK_OEM_1: return "Semicolon";
        case VK_OEM_PLUS: return "Equals";
        case VK_OEM_COMMA: return "Comma";
        case VK_OEM_MINUS: return "Underscore";
        case VK_OEM_PERIOD: return "Period";
        case VK_OEM_2: return "Slash";
        case VK_OEM_3: return "Tilde";
        case VK_OEM_4: return "LeftBracket";
        case VK_OEM_5: return "Backslash";
        case VK_OEM_6: return "RightBracket";
        case VK_OEM_7: return "Quote";
        default: return {};
    }
}

int VirtualKeyOf(const std::string& name) {
    // Every virtual key's name, built once: a function-local static is set up on its first use
    // (thread-safely), so later lookups only compare. The lowest virtual key with the name wins.
    static const std::vector<std::string> names = [] {
        std::vector<std::string> all(255);
        for (int vk = 1; vk < 255; ++vk) all[size_t(vk)] = UnrealKeyName(vk);
        return all;
    }();
    if (name.empty()) return 0;
    for (int vk = 1; vk < 255; ++vk) {
        if (_stricmp(names[size_t(vk)].c_str(), name.c_str()) == 0) return vk;
    }
    return 0;
}

}  // namespace tas::keynames
