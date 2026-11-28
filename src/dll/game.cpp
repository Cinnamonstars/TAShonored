#include "game.h"

#include <windows.h>

#include <cctype>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "log.h"

namespace tas::game {
namespace {

// Addresses for each supported version. "Module-relative" means: add the address
// where Dishonored.exe is loaded (always 0x400000, the exe has no ASLR) to get
// the real address. The static pointers come from MrWalrus' D-Trainer and fatalis'
// LiveSplit.Dishonored; the field offsets come from the game's own reflection data
// (see docs/devlog.md, section 3) and are named after the UnrealScript fields.
struct Offsets {
    // Module-relative static pointers
    uint32_t playerPtr;          // -> DishonoredPlayerPawn
    uint32_t worldPtr;           // -> World (GWorld)
    uint32_t namesArray;         // GNames: TArray<FNameEntry*>
    uint32_t missionStatsBase;   // LiveSplit.Dishonored's start for the stats screen chain
    uint32_t enginePtr;          // -> GEngine (DishonoredEngine)
    uint32_t gameViewport;       // GameEngine.GameViewport (GameViewportClient*)
    // Actor / Pawn
    uint32_t location;           // Actor.Location (Vector)
    uint32_t rotation;           // Actor.Rotation (Rotator)
    uint32_t physics;            // Actor.Physics (byte)
    uint32_t velocity;           // Actor.Velocity (Vector)
    uint32_t controller;         // Pawn.Controller
    uint32_t health;             // Pawn.Health (int)
    uint32_t cylinder;           // Pawn.CylinderComponent
    uint32_t collisionHeight;    // CylinderComponent.CollisionHeight (float)
    // Camera: PlayerController.PlayerCamera -> Camera.CameraCache.POV
    uint32_t playerCamera;
    uint32_t povLocation, povRotation, povFov;
    // Mana
    uint32_t mana;               // DishonoredPlayerPawn.m_Mana (int)
    uint32_t manaMax;            // DishonoredPlayerPawn.m_ManaMax (int)
    uint32_t regenCountdown;     // DishonoredPlayerPawn.m_fManaRegenCountDown (float)
    uint32_t regenRemaining;     // DishonoredPlayerPawn.m_ManaRegenAmount (int)
    uint32_t regenFlags;         // bitfield holding m_bManaRegenIsInProgress
    uint32_t regenInProgressBit;
    // Blink
    uint32_t blinkPower;         // DishonoredPlayerPawn.m_pBlinkPower (pointer)
    uint32_t blinkFlags;         // Blink component bitfield holding m_bActive
    uint32_t blinkActiveBit;
    uint32_t blinkTimer;         // m_fCooldownTimer (float)
    uint32_t blinkRange;         // m_fBlinkDistanceMax (float)
    uint32_t blinkMode;          // m_BlinkMode (byte)
    uint32_t blinkTarget;        // m_TargetPoint (Vector): where the blink will take you
    uint32_t blinkGround;        // m_TargetingDisplayGroundPoint (Vector): ground below the target
    uint32_t blinkOrigin;        // m_OriginalActorLocation (Vector)
    uint32_t blinkSteps;         // m_nBlinkStepsTaken (int)
};

constexpr uint32_t kImageSize12 = 0x01160000;  // SizeOfImage of the 1.2 exe
constexpr Offsets kOffsets12{
    .playerPtr = 0xFCCBDC,
    .worldPtr = 0xFB7838,
    .namesArray = 0xFA3624,
    .missionStatsBase = 0xFDEB08,
    .enginePtr = 0xFB51CC,
    .gameViewport = 0x48C,
    .location = 0xC4,
    .rotation = 0xD0,
    .physics = 0x104,
    .velocity = 0x1B4,
    .controller = 0x26C,
    .health = 0x344,
    .cylinder = 0x3E0,
    .collisionHeight = 0x1C4,
    .playerCamera = 0x384,
    .povLocation = 0x330,  // CameraCache (0x32C) + TimeStamp (4)
    .povRotation = 0x33C,
    .povFov = 0x348,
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
    .blinkRange = 0x90,
    .blinkMode = 0xC9,
    .blinkTarget = 0x60,
    .blinkGround = 0xD0,
    .blinkOrigin = 0xB0,
    .blinkSteps = 0x12C,
};

Version g_version = Version::Unknown;
const Offsets* g_offsets = nullptr;
uintptr_t g_base = 0;
uint32_t g_imageSize = 0;

// Copies memory, returning false instead of crashing if an address is invalid.
// __try/__except is MSVC "structured exception handling": a bad access raises an
// access violation, which we catch here. These functions must not contain C++
// objects with destructors, which is why they're tiny and separate.
bool SafeCopy(void* dst, uintptr_t src, size_t size) {
    __try {
        memcpy(dst, reinterpret_cast<const void*>(src), size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWriteBytes(uintptr_t dst, const void* src, size_t size) {
    __try {
        memcpy(reinterpret_cast<void*>(dst), src, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <class T>
bool Read(uintptr_t address, T& out) {
    return address != 0 && SafeCopy(&out, address, sizeof(T));
}

template <class T>
bool Write(uintptr_t address, const T& value) {
    return address != 0 && SafeWriteBytes(address, &value, sizeof(T));
}

uintptr_t ReadPtr(uintptr_t address) {
    uintptr_t v = 0;
    return Read(address, v) ? v : 0;
}

// The current map's FName index: GWorld -> +0x2C0 -> +0x314 -> [0] -> +0x38
// (the chain LiveSplit.Dishonored uses for its "current level").
int32_t LevelNameIndex() {
    uintptr_t p = ReadPtr(g_base + g_offsets->worldPtr);
    p = p ? ReadPtr(p + 0x2C0) : 0;
    p = p ? ReadPtr(p + 0x314) : 0;
    p = p ? ReadPtr(p) : 0;
    int32_t index = -1;
    if (!p || !Read(p + 0x38, index)) return -1;
    return index;
}

// GNames[index] -> FNameEntry; the name's text starts 0x10 bytes into the entry.
std::string NameFromIndex(int32_t index) {
    uintptr_t names = ReadPtr(g_base + g_offsets->namesArray);
    int32_t count = 0;
    if (!names || index < 0 || !Read(g_base + g_offsets->namesArray + 4, count) || index >= count) return {};
    uintptr_t entry = ReadPtr(names + uintptr_t(index) * 4);
    char text[64]{};
    if (!entry || !SafeCopy(text, entry + 0x10, sizeof(text) - 1)) return {};
    return text;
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

std::string NameText(int32_t index) { return g_offsets ? NameFromIndex(index) : std::string(); }

int32_t FindName(const std::string& text) {
    if (!g_offsets || text.empty()) return -1;
    // The first lookup reads the whole name table (about 100k names, a fraction of a second) into
    // a map; a name the map doesn't know yet (added since) makes it read the table again once.
    // Names are compared without case, like the engine does.
    static std::mutex lock;
    static std::unordered_map<std::string, int32_t> byText;
    static int32_t scannedCount = 0;
    auto lower = [](std::string s) {
        for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    std::string key = lower(text);
    std::lock_guard guard(lock);
    if (auto found = byText.find(key); found != byText.end()) return found->second;
    int32_t count = 0;
    if (!Read(g_base + g_offsets->namesArray + 4, count) || count <= scannedCount) return -1;
    for (int32_t i = scannedCount; i < count; ++i) {
        std::string name = NameFromIndex(i);
        if (!name.empty()) byText.emplace(lower(name), i);  // the first (lowest) index wins
    }
    scannedCount = count;
    auto found = byText.find(key);
    return found != byText.end() ? found->second : -1;
}

uintptr_t GameViewportClient() {
    if (!g_offsets) return 0;
    uintptr_t engine = ReadPtr(g_base + g_offsets->enginePtr);
    return engine ? ReadPtr(engine + g_offsets->gameViewport) : 0;
}

std::string LevelName() {
    if (!g_offsets) return {};
    // Called every frame; only look the text up again when the map changes.
    static std::mutex cacheLock;
    static int32_t cachedIndex = -2;
    static std::string cachedName;
    int32_t index = LevelNameIndex();
    std::lock_guard lock(cacheLock);
    if (index != cachedIndex) {
        cachedIndex = index;
        cachedName = NameFromIndex(index);
    }
    return cachedName;
}

bool IsLoading() {
    // binkw32.dll (the video library that also plays loading screens) + 0x312F4,
    // from LiveSplit.Dishonored. Same offset for all Steam patches.
    static const uintptr_t bink = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"binkw32.dll"));
    uint8_t loading = 0;
    return bink && Read(bink + 0x312F4, loading) && loading != 0;
}

// The game's menus are Scaleform (GFx) movies. GFxMoviePlayer.bMovieIsOpen is bit 0 at +0xC4.
bool MovieIsOpen(uintptr_t movie) {
    uint32_t flags = 0;
    return movie && Read(movie + 0xC4, flags) && (flags & 1);
}

bool IsPauseMenuOpen() {
    if (!g_offsets) return false;
    // Pawn -> Actor.WorldInfo (+0x160) -> WorldInfo.Game (+0x410) -> DishonoredGameInfo.m_pGlobalUIManager
    // (+0x41C) -> DisGlobalUIManager.m_pPauseMenu (+0x2D8).
    uintptr_t p = ReadPtr(g_base + g_offsets->playerPtr);
    for (uint32_t offset : {0x160u, 0x410u, 0x41Cu, 0x2D8u}) p = p ? ReadPtr(p + offset) : 0;
    return MovieIsOpen(p);
}

bool IsMissionStatsOpen() {
    if (!g_offsets) return false;
    // LiveSplit.Dishonored's chain, which it splits on: [exe+0xFDEB08] +0x24 -> DishonoredGameInfo,
    // then the same two steps as the pause menu: m_pGlobalUIManager (+0x41C) -> m_pMissionStats
    // (+0x2E0). It doesn't go through the pawn, so it works even if the player is gone by then.
    uintptr_t p = ReadPtr(g_base + g_offsets->missionStatsBase);
    for (uint32_t offset : {0x24u, 0x41Cu, 0x2E0u}) p = p ? ReadPtr(p + offset) : 0;
    return MovieIsOpen(p);
}

PlayerSnapshot ReadPlayer() {
    PlayerSnapshot s;
    if (!g_offsets) return s;
    const Offsets& o = *g_offsets;

    uintptr_t pawn = ReadPtr(g_base + o.playerPtr);
    if (!pawn) return s;
    s.pawn = pawn;

    uint32_t regenFlags = 0;
    bool ok = Read(pawn + o.location, s.position) && Read(pawn + o.velocity, s.velocity) &&
              Read(pawn + o.physics, s.physics) && Read(pawn + o.health, s.health) &&
              Read(pawn + o.mana, s.mana) && Read(pawn + o.manaMax, s.manaMax) &&
              Read(pawn + o.regenCountdown, s.regenCountdown) && Read(pawn + o.regenRemaining, s.regenRemaining) &&
              Read(pawn + o.regenFlags, regenFlags);
    if (!ok) return s;
    s.regenInProgress = (regenFlags & o.regenInProgressBit) != 0;
    if (uintptr_t cylinder = ReadPtr(pawn + o.cylinder)) Read(cylinder + o.collisionHeight, s.collisionHeight);

    // Camera
    uintptr_t controller = ReadPtr(pawn + o.controller);
    uintptr_t camera = controller ? ReadPtr(controller + o.playerCamera) : 0;
    if (camera && Read(camera + o.povLocation, s.view.location) && Read(camera + o.povRotation, s.view.rotation) &&
        Read(camera + o.povFov, s.view.fov)) {
        s.view.valid = s.view.fov > 1.f && s.view.fov < 179.f;
    }

    // Blink
    uintptr_t blink = ReadPtr(pawn + o.blinkPower);
    uint32_t blinkFlags = 0;
    if (blink && Read(blink + o.blinkFlags, blinkFlags) && Read(blink + o.blinkTimer, s.blinkTimer)) {
        s.hasBlink = true;
        s.blinkActive = (blinkFlags & o.blinkActiveBit) != 0;
        Read(blink + o.blinkRange, s.blinkRange);
        Read(blink + o.blinkMode, s.blinkMode);
        Read(blink + o.blinkTarget, s.blinkTarget);
        Read(blink + o.blinkGround, s.blinkGround);
        Read(blink + o.blinkOrigin, s.blinkOrigin);
        Read(blink + o.blinkSteps, s.blinkSteps);
        // Measured in-game: while you hold the aim, the power is active and in "warmup" mode.
        s.blinkAiming = s.blinkActive && s.blinkMode == kBlinkWarmup;
    }
    s.valid = true;
    return s;
}

bool CaptureState(SavedState& out) {
    if (!g_offsets) return false;
    const Offsets& o = *g_offsets;
    uintptr_t pawn = ReadPtr(g_base + o.playerPtr);
    uintptr_t controller = pawn ? ReadPtr(pawn + o.controller) : 0;
    if (!pawn || !controller) return false;

    SavedState s;
    uint32_t regenFlags = 0;
    bool ok = Read(pawn + o.location, s.location) && Read(pawn + o.velocity, s.velocity) &&
              Read(pawn + o.rotation, s.pawnRotation) && Read(controller + o.rotation, s.viewRotation) &&
              Read(pawn + o.physics, s.physics) && Read(pawn + o.health, s.health) && Read(pawn + o.mana, s.mana) &&
              Read(pawn + o.regenCountdown, s.regenCountdown) && Read(pawn + o.regenRemaining, s.regenRemaining) &&
              Read(pawn + o.regenFlags, regenFlags);
    if (!ok) return false;
    s.regenInProgress = (regenFlags & o.regenInProgressBit) != 0;
    s.levelNameIndex = LevelNameIndex();
    s.levelName = NameFromIndex(s.levelNameIndex);
    s.valid = true;
    out = s;
    return true;
}

bool RestoreState(const SavedState& s, std::string& error) {
    if (!g_offsets || !s.valid) {
        error = "nothing saved";
        return false;
    }
    const Offsets& o = *g_offsets;
    uintptr_t pawn = ReadPtr(g_base + o.playerPtr);
    uintptr_t controller = pawn ? ReadPtr(pawn + o.controller) : 0;
    if (!pawn || !controller) {
        error = "no player right now";
        return false;
    }
    if (LevelNameIndex() != s.levelNameIndex) {
        error = "saved in another map (" + s.levelName + ")";
        return false;
    }

    // Writing Location directly is what D-Trainer and Cheat Engine teleports do too; the
    // engine picks the new position up on its next movement update.
    bool ok = Write(pawn + o.location, s.location) && Write(pawn + o.velocity, s.velocity) &&
              Write(pawn + o.rotation, s.pawnRotation) && Write(controller + o.rotation, s.viewRotation) &&
              Write(pawn + o.health, s.health) && Write(pawn + o.mana, s.mana) &&
              Write(pawn + o.regenCountdown, s.regenCountdown) && Write(pawn + o.regenRemaining, s.regenRemaining);
    uint32_t regenFlags = 0;
    if (ok && Read(pawn + o.regenFlags, regenFlags)) {
        regenFlags = s.regenInProgress ? (regenFlags | o.regenInProgressBit) : (regenFlags & ~o.regenInProgressBit);
        ok = Write(pawn + o.regenFlags, regenFlags);
    }
    // Only switch between walking and falling, the two normal states; anything else
    // (climbing, mantling, swimming) has extra state we don't restore.
    uint8_t physics = 0;
    if (ok && Read(pawn + o.physics, physics) && (physics == kPhysWalking || physics == kPhysFalling) &&
        (s.physics == kPhysWalking || s.physics == kPhysFalling)) {
        ok = Write(pawn + o.physics, s.physics);
    }
    if (!ok) error = "memory write failed";
    return ok;
}

}  // namespace tas::game
