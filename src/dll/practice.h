#pragma once
#include <string>

// Position save/load: an instant "save state" for the player only. It stores position,
// velocity, view direction, physics (walking/falling), health, mana and the mana
// regen state. Nothing else in the world (enemies, doors, items) is touched.
namespace tas::practice {
void SavePosition();   // hotkey thread
void LoadPosition();   // hotkey thread; starts a new trail attempt
bool HasSaved();
std::string SavedLevel();
}  // namespace tas::practice
