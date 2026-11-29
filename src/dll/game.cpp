#include "game.h"

#include <windows.h>

#include <algorithm>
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

bool PlayerInConversation() {
    if (!g_offsets) return false;
    // The player's actions are an Arkane state machine: DishonoredPlayerPawn.m_pPlayerMasterFSM
    // (+0xA24) -> DishonoredNativeStateMachine.m_pCurrentStateID (+0x84), the current state's
    // class. In a conversation (or a scripted choice) that's one of the two below.
    uintptr_t pawn = ReadPtr(g_base + g_offsets->playerPtr);
    uintptr_t fsm = pawn ? ReadPtr(pawn + 0xA24) : 0;
    std::string state = fsm ? ObjectName(ReadPtr(fsm + 0x84)) : std::string();
    return state == "StatePlayerMasterInDialog" || state == "StatePlayerMasterInScriptedChoice";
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

MissionInfo ReadMission() {
    MissionInfo m;
    if (!g_offsets) return m;
    // DishonoredGameInfo through LiveSplit's chain (no pawn needed), GEngine from its static pointer.
    uintptr_t gameInfo = ReadPtr(g_base + g_offsets->missionStatsBase);
    gameInfo = gameInfo ? ReadPtr(gameInfo + 0x24) : 0;
    uintptr_t engine = ReadPtr(g_base + g_offsets->enginePtr);
    int32_t chapterName = -1;
    if (gameInfo && Read(gameInfo + 0x448, m.number) && Read(gameInfo + 0x444, m.difficulty) &&
        Read(gameInfo + 0x44C, chapterName)) {
        m.chapter = NameFromIndex(chapterName);
        m.valid = true;
    }
    if (engine) Read(engine + 0x784, m.saveSlot);
    return m;
}

// The main menu's Missions list (DishonoredGameInfo.m_MissionNames). Measured: the game's mission
// number is this list's index (0 Dishonored in L_Prison_P, 1 in L_Streets1_P, 4 in L_Boyle_Ext_P),
// and loading mission N's start loads save slot 2 + N.
constexpr const char* kMissionNames[] = {
    "Dishonored",           "High Overseer Campbell",  "House of Pleasure",
    "The Royal Physician",  "Lady Boyle's Last Party", "Return to the Tower",
    "The Flooded District", "The Loyalists",           "The Light at the End",
};

const char* MissionName(int32_t number) {
    return number >= 0 && number < int32_t(std::size(kMissionNames)) ? kMissionNames[number] : nullptr;
}

int32_t MissionOfMap(const std::string& map) {
    // From the game's mission map lists (DefaultGame.ini m_MissionsGame), without the hub maps.
    struct Entry {
        const char* map;
        int32_t mission;
    };
    static constexpr Entry kMaps[] = {
        {"L_Tower_P", 0},          {"L_Prison_P", 0},          {"L_PrsnSewer_P", 0},
        {"L_Streets1_P", 1},       {"L_Distillery_P", 1},      {"L_Galvani1_P", 1},
        {"L_Ovrsr_P", 1},          {"L_Ovrsr_Kennel_P", 1},    {"L_Ovrsr_Back_P", 1},
        {"L_Streets2_P", 2},       {"L_Distillery2_P", 2},     {"L_Galvani2_P", 2},
        {"L_ArtDealer_P", 2},      {"L_Brothel_P", 2},         {"L_Bridge_Part1a_P", 3},
        {"L_Bridge_Part1b_P", 3},  {"L_Bridge_Part1c_P", 3},   {"L_Bridge_Part2_P", 3},
        {"L_Boyle_Ext_P", 4},      {"L_Boyle_Int_P", 4},       {"L_TowerRtrn_Yard_P", 5},
        {"L_TowerRtrn_Int_P", 5},  {"L_Flooded_FIntro_P", 6},  {"L_Flooded_FStreets_P", 6},
        {"L_Flooded_FAssassins_P", 6}, {"L_Flooded_FGate_P", 6}, {"L_Flooded_FRefinery_P", 6},
        {"L_Streetsewer_P", 6},    {"L_Pub_Assault_P", 7},     {"L_Isl_LowChaos_P", 8},
        {"L_Isl_HighChaos_P", 8},  {"L_LightH_LowChaos_P", 8}, {"L_LightH_HighChaos_P", 8},
    };
    for (const Entry& e : kMaps) {
        if (_stricmp(e.map, map.c_str()) == 0) return e.mission;  // map names come in either case
    }
    return -1;
}

int32_t CurrentMission() {
    std::string map = LevelName();
    if (int32_t own = MissionOfMap(map); own >= 0) return own;
    MissionInfo m = ReadMission();
    if (!m.valid || !MissionName(m.number)) return -1;
    // Hub maps: the Hound Pits pub at any time of day, and the Outsider's dream after the prison.
    bool hub = _strnicmp(map.c_str(), "L_Pub_", 6) == 0 || _stricmp(map.c_str(), "L_OutsiderDream_P") == 0;
    return hub && MissionName(m.number + 1) ? m.number + 1 : m.number;
}

// The KeyBind in PlayerInput.Bindings (or BaseBindings) whose Name is `name`; 0 if none.
// PlayerController (pawn -> Controller) -> PlayerInput (+0x464). Input.Bindings is a TArray at
// +0x68, BaseBindings at +0x74. A KeyBind is 0x18 bytes: Name (FName) at +0, Command (FString:
// wchar_t data, count including the terminating 0, capacity) at +8.
static uintptr_t FindBinding(const char* name) {
    if (!g_offsets) return 0;
    uintptr_t pawn = ReadPtr(g_base + g_offsets->playerPtr);
    uintptr_t controller = pawn ? ReadPtr(pawn + g_offsets->controller) : 0;
    uintptr_t input = controller ? ReadPtr(controller + 0x464) : 0;
    if (!input) return 0;
    for (uint32_t list : {0x68u, 0x74u}) {
        uintptr_t data = ReadPtr(input + list);
        int32_t count = 0;
        if (!data || !Read(input + list + 4, count) || count < 0 || count > 4096) continue;
        for (int32_t i = 0; i < count; ++i) {
            uintptr_t bind = data + uintptr_t(i) * 0x18;
            int32_t nameIndex = -1;
            if (Read(bind, nameIndex) && _stricmp(NameFromIndex(nameIndex).c_str(), name) == 0) return bind;
        }
    }
    return 0;
}

static std::wstring BindingCommandW(uintptr_t bind) {
    uintptr_t text = ReadPtr(bind + 8);
    int32_t length = 0;
    wchar_t command[64]{};
    if (!text || !Read(bind + 12, length) || length <= 0) return {};
    SafeCopy(command, text, sizeof(wchar_t) * size_t(std::min(length, 63)));
    return command;
}

bool SetBindingCommand(const char* name, const std::wstring& command, std::wstring* previous) {
    uintptr_t bind = FindBinding(name);
    uintptr_t text = bind ? ReadPtr(bind + 8) : 0;
    int32_t capacity = 0;
    if (!text || !Read(bind + 16, capacity) || int32_t(command.size()) + 1 > capacity) return false;
    if (previous) *previous = BindingCommandW(bind);
    // Into the string's own buffer, with its terminating 0; then the count. Nothing is allocated,
    // so the engine's memory stays its own.
    int32_t length = int32_t(command.size()) + 1;
    return SafeWriteBytes(text, command.c_str(), sizeof(wchar_t) * size_t(length)) && Write(bind + 12, length);
}

bool ReadMemory(uintptr_t address, void* out, size_t size) { return address && SafeCopy(out, address, size); }
uintptr_t ObjectClass(uintptr_t object) { return object ? ReadPtr(object + 0x30) : 0; }
uintptr_t SuperClass(uintptr_t cls) { return cls ? ReadPtr(cls + 0x44) : 0; }
std::string ObjectName(uintptr_t object) {
    int32_t index = -1;
    return object && Read(object + 0x28, index) ? NameFromIndex(index) : std::string();
}
uintptr_t PlayerPawn() { return g_offsets ? ReadPtr(g_base + g_offsets->playerPtr) : 0; }

bool LevelActors(std::vector<uintptr_t>& out) {
    out.clear();
    // Pawn -> Actor.WorldInfo (+0x160). An actor's Outer (+0x24) is the level it's in, so the
    // WorldInfo's is the persistent level.
    uintptr_t worldInfo = ReadPtr(PlayerPawn() + 0x160);
    uintptr_t persistent = worldInfo ? ReadPtr(worldInfo + 0x24) : 0;
    if (!persistent) return false;
    // ULevel's actor list is native, so it isn't in the reflection data: UE3's ULevelBase starts
    // with it (a TArray<AActor*>: data, count, capacity) right after the UObject header, at +0x38.
    // UE3 keeps the level's WorldInfo at index 0, which confirms the guess.
    auto addLevel = [&](uintptr_t level) {
        uintptr_t data = ReadPtr(level + 0x38);
        int32_t count = 0;
        if (!data || !Read(level + 0x3C, count) || count <= 0 || count > 500000) return;
        size_t start = out.size();
        out.resize(start + size_t(count));
        if (!SafeCopy(out.data() + start, data, sizeof(uintptr_t) * size_t(count))) {
            out.resize(start);
            return;
        }
        std::erase(out, uintptr_t(0));  // destroyed actors leave empty slots
    };
    uintptr_t first = 0;
    if (!Read(ReadPtr(persistent + 0x38), first) || first != worldInfo) {
        static bool logged = false;
        if (!logged) LOG("Level actor list not where expected (first entry %08X, WorldInfo %08X)", unsigned(first), unsigned(worldInfo));
        logged = true;
        return false;
    }
    addLevel(persistent);
    // WorldInfo.StreamingLevels (+0x314): LevelStreaming objects. LoadedLevel +0x40, bIsVisible
    // = bit 0 of +0x5C. Most of a map's actors are in these.
    uintptr_t streaming = ReadPtr(worldInfo + 0x314);
    int32_t count = 0;
    if (streaming && Read(worldInfo + 0x318, count) && count > 0 && count < 1000) {
        for (int32_t i = 0; i < count; ++i) {
            uintptr_t entry = ReadPtr(streaming + uintptr_t(i) * 4);
            uint32_t flags = 0;
            if (!entry || !Read(entry + 0x5C, flags) || !(flags & 1)) continue;
            uintptr_t level = ReadPtr(entry + 0x40);
            if (level && level != persistent) addLevel(level);
        }
    }
    return true;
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
