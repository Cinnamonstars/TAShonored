#pragma once

#include <string>

// The engine's names for keys ("SpaceBar", "LeftShift", "LeftMouseButton") and the Windows virtual
// key codes they belong to. Recordings name keys the engine's way, while the game's direct
// keyboard reads (GetKeyState) use virtual keys, so both replay.cpp and the input editor need
// the table. No game access: the input editor's check tool uses it outside the game.
namespace tas::keynames {

// The engine's name for a virtual key; "" for keys not in the table.
std::string UnrealKeyName(int vk);
// The reverse, ignoring case: "spacebar" -> VK_SPACE. 0 if unknown.
int VirtualKeyOf(const std::string& name);

}  // namespace tas::keynames
