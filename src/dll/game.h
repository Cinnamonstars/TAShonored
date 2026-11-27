#pragma once
#include <cstdint>

// Everything that knows about Dishonored's memory layout lives here.
namespace tas::game {

enum class Version { Unknown, V12 };

struct Vec3 {
    float x, y, z;
};

// Mana regen rules, measured in-game (Easy) and matching the tweak data (Normal):
// every mana use restarts a 3 s countdown and queues 20 mana of regen; when the
// countdown hits 0, regen adds 1 mana every 0.1 s until the queued 20 are back.
constexpr int kBlinkManaCost = 20;
constexpr float kRegenStepTime = 0.1f;

// One frame's worth of player data, copied out of game memory.
struct PlayerSnapshot {
    bool valid = false;        // false in menus / loading screens (no player pawn)
    uintptr_t pawn = 0;        // address of the player's pawn object
    Vec3 position{};
    Vec3 velocity{};
    int32_t health = 0;
    int32_t mana = 0;
    int32_t manaMax = 0;
    // DishonoredPlayerPawn.m_fManaRegenCountDown: seconds until the next regen tick
    // (3 s after a cast, then 0.1 s between ticks; goes negative when idle).
    float regenCountdown = 0.f;
    // DishonoredPlayerPawn.m_ManaRegenAmount: mana still to be regenerated this cycle.
    int32_t regenRemaining = 0;
    bool regenInProgress = false;

    bool hasBlink = false;     // false before Blink is unlocked
    bool blinkActive = false;  // true during the blink, including the end animation (~1 s)
    float blinkTimer = 0.f;    // counts 0 -> 1.0 while the blink is active

    // Where regen will leave mana if nothing else is cast.
    int32_t RegenTarget() const { return mana + regenRemaining; }
    // Seconds until RegenTarget() is reached (0 if no regen is queued).
    float SecondsToRegenTarget() const {
        if (regenRemaining <= 0) return 0.f;
        float t = regenCountdown + float(regenRemaining - 1) * kRegenStepTime;
        return t > 0.f ? t : 0.f;
    }
};

void Init();                  // detects the game version; call once at startup
Version GetVersion();
const char* VersionName();
uint32_t ImageSize();         // size of Dishonored.exe in memory (used to tell versions apart)
PlayerSnapshot ReadPlayer();  // safe to call every frame; never crashes on bad pointers

}  // namespace tas::game
