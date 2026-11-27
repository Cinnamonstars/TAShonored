#pragma once
#include <cstdint>

// Everything that knows about Dishonored's memory layout lives here.
namespace tas::game {

enum class Version { Unknown, V12 };

struct Vec3 {
    float x, y, z;
};

// One frame's worth of player data, copied out of game memory.
struct PlayerSnapshot {
    bool valid = false;        // false in menus / loading screens (no player pawn)
    uintptr_t pawn = 0;        // address of the player's pawn object
    Vec3 position{};
    Vec3 velocity{};
    // Verified in-game: both are plain integers (health 70 base, mana 0-100, blink costs 20).
    int32_t health = 0;
    int32_t mana = 0;
};

void Init();                  // detects the game version; call once at startup
Version GetVersion();
const char* VersionName();
uint32_t ImageSize();         // size of Dishonored.exe in memory (used to tell versions apart)
PlayerSnapshot ReadPlayer();  // safe to call every frame; never crashes on bad pointers

}  // namespace tas::game
