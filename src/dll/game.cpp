#include "game.h"

#include <windows.h>

#include <cstring>

#include "log.h"

namespace tas::game {
namespace {

// Addresses for each supported version. "Module-relative" means: add the address
// where Dishonored.exe is loaded (always 0x400000, the exe has no ASLR) to get
// the real address. The player pointer comes from MrWalrus' D-Trainer and fatalis'
// LiveSplit.Dishonored; the field offsets come from the game's own reflection data
// (see docs/devlog.md, section 3) and are named after the UnrealScript fields.
struct Offsets {
    uint32_t playerPtr;          // module-relative static pointer -> DishonoredPlayerPawn
    uint32_t location;           // Actor.Location (Vector)
    uint32_t velocity;           // Actor.Velocity (Vector)
    uint32_t health;             // Pawn.Health (int)
    uint32_t mana;               // DishonoredPlayerPawn.m_Mana (int)
    uint32_t manaMax;            // DishonoredPlayerPawn.m_ManaMax (int)
    uint32_t regenCountdown;     // DishonoredPlayerPawn.m_fManaRegenCountDown (float)
    uint32_t regenRemaining;     // DishonoredPlayerPawn.m_ManaRegenAmount (int)
    uint32_t regenFlags;         // bitfield holding m_bManaRegenIsInProgress
    uint32_t regenInProgressBit;
    uint32_t blinkPower;         // DishonoredPlayerPawn.m_pBlinkPower (pointer)
    uint32_t blinkFlags;         // Blink component bitfield holding m_bActive
    uint32_t blinkActiveBit;
    uint32_t blinkTimer;         // Blink component m_fCooldownTimer (float)
};

constexpr uint32_t kImageSize12 = 0x01160000;  // SizeOfImage of the 1.2 exe
constexpr Offsets kOffsets12{
    .playerPtr = 0xFCCBDC,
    .location = 0xC4,
    .velocity = 0x1B4,
    .health = 0x344,
    .mana = 0xA58,
    .manaMax = 0xA5C,
    .regenCountdown = 0xFC4,
    .regenRemaining = 0xFC8,
    .regenFlags = 0x8A0,
    .regenInProgressBit = 0x100,
    .blinkPower = 0xAA0,
    .blinkFlags = 0xA0,
    .blinkActiveBit = 0x1,
    .blinkTimer = 0x138,
};

Version g_version = Version::Unknown;
const Offsets* g_offsets = nullptr;
uintptr_t g_base = 0;
uint32_t g_imageSize = 0;

// Copies memory, returning false instead of crashing if the address is invalid.
// __try/__except is MSVC "structured exception handling": a bad read raises an
// access violation, which we catch here. This function must not contain C++
// objects with destructors, which is why it's tiny and separate.
bool SafeCopy(void* dst, uintptr_t src, size_t size) {
    __try {
        memcpy(dst, reinterpret_cast<const void*>(src), size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <class T>
bool Read(uintptr_t address, T& out) {
    return address != 0 && SafeCopy(&out, address, sizeof(T));
}

}  // namespace

void Init() {
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(g_base + dos->e_lfanew);
    g_imageSize = nt->OptionalHeader.SizeOfImage;

    if (g_imageSize == kImageSize12) {
        g_version = Version::V12;
        g_offsets = &kOffsets12;
    }
    LOG("Game module base 0x%08X, image size 0x%08X -> version %s",
        static_cast<unsigned>(g_base), g_imageSize, VersionName());
}

Version GetVersion() { return g_version; }

const char* VersionName() {
    switch (g_version) {
        case Version::V12: return "1.2";
        default: return "unknown";
    }
}

uint32_t ImageSize() { return g_imageSize; }

PlayerSnapshot ReadPlayer() {
    PlayerSnapshot s;
    if (!g_offsets) return s;

    uintptr_t pawn = 0;
    if (!Read(g_base + g_offsets->playerPtr, pawn) || pawn == 0) return s;
    s.pawn = pawn;

    const Offsets& o = *g_offsets;
    uint32_t regenFlags = 0;
    bool ok = Read(pawn + o.location, s.position) && Read(pawn + o.velocity, s.velocity) &&
              Read(pawn + o.health, s.health) && Read(pawn + o.mana, s.mana) &&
              Read(pawn + o.manaMax, s.manaMax) && Read(pawn + o.regenCountdown, s.regenCountdown) &&
              Read(pawn + o.regenRemaining, s.regenRemaining) && Read(pawn + o.regenFlags, regenFlags);
    if (!ok) return s;
    s.regenInProgress = (regenFlags & o.regenInProgressBit) != 0;

    uintptr_t blink = 0;
    uint32_t blinkFlags = 0;
    if (Read(pawn + o.blinkPower, blink) && blink != 0 && Read(blink + o.blinkFlags, blinkFlags) &&
        Read(blink + o.blinkTimer, s.blinkTimer)) {
        s.hasBlink = true;
        s.blinkActive = (blinkFlags & o.blinkActiveBit) != 0;
    }
    s.valid = true;
    return s;
}

}  // namespace tas::game
