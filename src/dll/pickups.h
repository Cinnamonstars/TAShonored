#pragma once

#include <imgui.h>

#include "game.h"
#include "world_draw.h"

// Highlights of things to pick up: mana and health potions, runes, bone charms, grenades and
// spring razors, bullets and bolts. Each gets a colored dot and a label, drawn through walls
// within a distance, so a route's pickups can be found and checked while practicing.
//
// The game's pickups are actors of the DisPickup_Base classes (devlog section 14). The level's
// actor list is read again after a map change and every second (pickups dropped later show up
// too); each frame only those pickups are read, and picked-up ones disappear.
namespace tas::pickups {

enum class Category { Mana, Health, Runes, Charms, Gadgets, Ammo, Count };
const char* CategoryName(Category c);  // "Mana potions", ... for the Settings tab

void LoadSettings();  // once at startup: [Pickups] in settings.ini

// Render thread, every frame while there's a player.
void Draw(ImDrawList* draw, const world::Camera& cam, const game::Vec3& viewer);
void Clear();  // no player (menu, loading screen): forget the list

// Settings (saved as they change). Toggle can come from the hotkey thread.
bool Visible();
void Toggle();
bool CategoryOn(Category c);
void SetCategory(Category c, bool on);
float Distance();             // metres
void SetDistance(float metres);

}  // namespace tas::pickups
