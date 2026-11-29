#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Everything that knows about Dishonored's memory layout lives here.
namespace tas::game {

enum class Version { Unknown, V12 };

struct Vec3 {
    float x, y, z;
};

// Unreal rotation: 65536 units = 360 degrees.
struct Rotator {
    int32_t pitch, yaw, roll;
};

// What the camera sees this frame (Camera.CameraCache.POV).
struct View {
    bool valid = false;
    Vec3 location{};
    Rotator rotation{};
    float fov = 90.f;  // horizontal, degrees
};

// Mana regen rules, measured in-game (Easy) and matching the tweak data (Normal):
// every mana use restarts a 3 s countdown and queues 20 mana of regen; when the
// countdown hits 0, regen adds 1 mana every 0.1 s until the queued 20 are back.
constexpr int kBlinkManaCost = 20;
constexpr float kRegenStepTime = 0.1f;

// Unreal's movement modes (Actor.EPhysics), the ones we care about.
constexpr uint8_t kPhysWalking = 1;
constexpr uint8_t kPhysFalling = 2;
// EBlinkMode (DishonoredActivePowerComponent_Blink): 0 warmup (aiming), 1 move (on the way),
// 2 cooldown (arrived), 3 cooldown after a cancelled aim.
constexpr uint8_t kBlinkWarmup = 0;
constexpr uint8_t kBlinkMove = 1;
constexpr uint8_t kBlinkCooldown = 2;

// One frame's worth of player data, copied out of game memory.
struct PlayerSnapshot {
    bool valid = false;        // false in menus / loading screens (no player pawn)
    uintptr_t pawn = 0;        // address of the player's pawn object
    Vec3 position{};           // center of the collision cylinder
    Vec3 velocity{};
    float collisionHeight = 0.f;  // half-height of the cylinder: position.z - this = feet
    uint8_t physics = 0;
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
    uint8_t blinkMode = 0;     // 0 warmup, 1 move, 2 cooldown, 3 cooldown after cancel
    bool blinkAiming = false;  // holding the aim (active + warmup mode)
    Vec3 blinkTarget{};        // where the blink will take you
    Vec3 blinkGround{};        // the ground below the target (where the game draws its marker)
    float blinkRange = 0.f;    // m_fBlinkDistanceMax
    // m_OriginalActorLocation (pawn center): by its name, where the blink started. When the
    // game sets it is unverified, so the trail only logs it next to its own measurement.
    Vec3 blinkOrigin{};
    int32_t blinkSteps = 0;    // m_nBlinkStepsTaken: the move happens in steps

    View view;

    // Where regen will leave mana if nothing else is cast.
    int32_t RegenTarget() const { return mana + regenRemaining; }
    // Seconds until RegenTarget() is reached (0 if no regen is queued).
    float SecondsToRegenTarget() const {
        if (regenRemaining <= 0) return 0.f;
        float t = regenCountdown + float(regenRemaining - 1) * kRegenStepTime;
        return t > 0.f ? t : 0.f;
    }
    Vec3 Feet() const { return {position.x, position.y, position.z - collisionHeight}; }
};

// Everything position save/load restores.
struct SavedState {
    bool valid = false;
    int32_t levelNameIndex = -1;  // only restore in the same map
    std::string levelName;
    Vec3 location{}, velocity{};
    Rotator pawnRotation{}, viewRotation{};
    uint8_t physics = 0;
    int32_t health = 0, mana = 0, regenRemaining = 0;
    float regenCountdown = 0.f;
    bool regenInProgress = false;
};

void Init();                  // detects the game version; call once at startup
Version GetVersion();
const char* VersionName();
uint32_t ImageSize();         // size of Dishonored.exe in memory (used to tell versions apart)
PlayerSnapshot ReadPlayer();  // safe to call every frame; never crashes on bad pointers
std::string LevelName();      // e.g. "L_PrsnSewer_P"; empty if unknown
bool IsLoading();             // loading screen showing (the flag LiveSplit's load remover uses)
bool IsPauseMenuOpen();       // the Esc menu is open (the game is paused)
bool IsMissionStatsOpen();    // the mission complete stats screen is showing
bool PlayerInConversation();  // the player is in a conversation or a scripted choice
std::string NameText(int32_t index);  // an FName's text, e.g. "SpaceBar"; empty if invalid
int32_t FindName(const std::string& text);  // the reverse: the FName index for a text; -1 if none
                                            // (the first call reads the whole name table: slow)
// GEngine.GameViewport (the GameViewportClient object); 0 if not there (yet).
uintptr_t GameViewportClient();

// Which mission the game thinks it's in, and the save it last loaded or wrote (measured: devlog
// section 12). DishonoredGameInfo and DishonoredEngine fields.
struct MissionInfo {
    bool valid = false;
    int32_t number = -1;        // DishonoredGameInfo.m_CurrentMissionNum (-1 = none)
    std::string chapter;        // DishonoredGameInfo.m_CurrentChapterTag
    uint8_t difficulty = 0;     // DishonoredGameInfo.m_Difficulty: 0 Easy, 1 Normal, 2 Hard, 3 Very Hard
    int32_t saveSlot = -1;      // DishonoredEngine.m_SavegameSlot: the Dis_Load / Dis_Save slot
};
MissionInfo ReadMission();
// The mission's name as the main menu's Missions list shows it ("High Overseer Campbell" for 1);
// nullptr for anything outside 0..8.
const char* MissionName(int32_t number);
// The mission a map belongs to, for maps that are only in one mission; -1 for the hub maps
// (L_Pub_*, the Outsider's dream), which several missions pass through, and unknown maps.
int32_t MissionOfMap(const std::string& map);
// The mission to file recordings and ghosts under right now. A map that belongs to one mission
// decides it. In a hub map (an intermission) the game still reports the mission just finished
// (measured: the pub after Campbell says 1 until House of Pleasure's first map loads), but the
// intermission belongs to the next mission, like LiveSplit's splits: so that's reported + 1.
int32_t CurrentMission();
// Changes the console command bound to an input name (looked up in PlayerInput.Bindings, then
// BaseBindings) in memory, e.g. GBA_QuickLoad to "Dis_Load 4" (used for a moment to load
// another slot, then put back). Only into the existing string buffer: false if it doesn't fit or
// the binding isn't there. `previous` gets the old command. Game thread.
bool SetBindingCommand(const char* name, const std::wstring& command, std::wstring* previous);

// --- Objects and actors in the world (for highlights; render thread) ---
// Reads memory without crashing on a bad address (false instead).
bool ReadMemory(uintptr_t address, void* out, size_t size);
template <class T>
bool ReadValue(uintptr_t address, T& out) {
    return address != 0 && ReadMemory(address, &out, sizeof(T));
}
uintptr_t ObjectClass(uintptr_t object);   // UObject.Class
uintptr_t SuperClass(uintptr_t cls);       // UStruct.SuperField: the class it extends
std::string ObjectName(uintptr_t object);  // UObject.Name's text, e.g. "DisElixirMana"
uintptr_t PlayerPawn();                    // 0 in menus and loading screens
// Every actor in the persistent level and the visible streaming levels (destroyed ones leave null
// entries, which are left out). False if there's no level, or its layout isn't what we expect.
bool LevelActors(std::vector<uintptr_t>& out);

bool CaptureState(SavedState& out);
// Writes the saved state back into the game. Returns false (and explains why) on failure.
bool RestoreState(const SavedState& state, std::string& error);

}  // namespace tas::game
