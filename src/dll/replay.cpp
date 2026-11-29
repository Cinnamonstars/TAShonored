#include "replay.h"

#include <windows.h>
#include <shlobj.h>  // SHGetFolderPathW: the Documents folder

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>  // std::next
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "determinism.h"
#include "game.h"
#include "hotkeys.h"
#include "input_hook.h"
#include "keynames.h"
#include "log.h"
#include "overlay.h"
#include "paths.h"
#include "savefiles.h"
#include "settings.h"
#include "time_control.h"

namespace tas::replay {
namespace {

// =====================================================================================
// Shared state
// =====================================================================================

// Shared with the panel and hotkey threads.
std::atomic<Mode> g_mode{Mode::Idle};
std::atomic<bool> g_stopRequested{false};
std::atomic<bool> g_replayRequested{false};  // ToggleReplay from the panel: handled in Tick()
std::atomic<bool> g_takeOverRequested{false};  // TakeOver(): handled at the next frame (game thread)
std::atomic<int> g_takeOverAtEnd{-1};          // [Replay] TakeOverAtEnd; -1 until Tick() has read it
std::atomic<int> g_throughLoads{-1};           // [Replay] ThroughLoads; -1 until Tick() has read it (= on)
std::atomic<uint32_t> g_framesSoFar{0};

// The last recording (its name for the panel, its full path for Rewind) and the recording being
// replayed. Written on the game and hotkey threads, read by the panel.
std::mutex g_pathsLock;
std::string g_lastFile;
std::wstring g_lastPath;
std::wstring g_replayPath;

void SetLastFile(const std::string& name, const std::wstring& path) {
    std::lock_guard lock(g_pathsLock);
    g_lastFile = name;
    g_lastPath = path;
}
std::wstring LastPath() {
    std::lock_guard lock(g_pathsLock);
    return g_lastPath;
}
std::wstring ReplayPath() {
    std::lock_guard lock(g_pathsLock);
    return g_replayPath;
}

constexpr uint32_t kFnvOffset = 2166136261u;
constexpr uint32_t kFnvPrime = 16777619u;

const char* const kEventNames[] = {"Pressed", "Released", "Repeat", "DoubleClick", "Axis"};

const char* EventName(int32_t event) { return event >= 0 && event < 5 ? kEventNames[event] : "?"; }

std::string Lower(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Recordings are kept per mission and map: replays\<mission>\<map> (paths.h). This is the folder
// for where the game is now.
std::wstring CurrentDir() { return paths::RecordingsDir(game::CurrentMission(), game::LevelName()); }

std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }  // ASCII file names

// The file name part of a path ("rec-....tasinputs"); our names are ASCII.
std::string NameOf(const std::wstring& path) {
    std::string name;
    for (size_t i = path.find_last_of(L'\\') + 1; i < path.size(); ++i) name.push_back(char(path[i]));
    return name;
}

// The engine's name for a Windows virtual key (keynames.h).
using keynames::UnrealKeyName;

// Is this key one of TAShonored's hotkeys (or the panel's click button in interact mode)?
// Those shouldn't reach the game, or end up in a recording, while inputs are recorded.
std::unordered_map<int32_t, bool> g_ourKeyCache;  // game thread only
uint32_t g_ourKeyCacheGeneration = 0;            // hotkeys::Generation() the cache was built for

bool IsOurKey(int32_t nameIndex) {
    std::string name = Lower(game::NameText(nameIndex));
    if (overlay::InteractModeOn() && name == Lower(UnrealKeyName(overlay::ClickButtonVk()))) return true;
    if (uint32_t generation = hotkeys::Generation(); generation != g_ourKeyCacheGeneration) {
        g_ourKeyCache.clear();  // a key was rebound in the Settings tab
        g_ourKeyCacheGeneration = generation;
    }
    auto cached = g_ourKeyCache.find(nameIndex);
    if (cached != g_ourKeyCache.end()) return cached->second;
    bool ours = false;
    for (int vk : hotkeys::BoundVirtualKeys()) {
        if (!name.empty() && Lower(UnrealKeyName(vk)) == name) ours = true;
    }
    g_ourKeyCache[nameIndex] = ours;
    return ours;
}

// The game's input settings file (key binds, mouse sensitivity, invert, smoothing).
std::wstring InputIniPath() {
    wchar_t documents[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, documents))) return {};
    return std::wstring(documents) + L"\\My Games\\Dishonored\\DishonoredGame\\Config\\DishonoredInput.ini";
}

// A hash of the input settings file: a replay only does the same thing with the same settings.
uint32_t InputSettingsHash() {
    FILE* f = nullptr;
    std::wstring path = InputIniPath();
    if (path.empty() || _wfopen_s(&f, path.c_str(), L"rb") || !f) return 0;
    uint32_t hash = kFnvOffset;
    int c;
    while ((c = fgetc(f)) != EOF) hash = (hash ^ uint32_t(c)) * kFnvPrime;
    fclose(f);
    return hash;
}

// The parts of the replay status the panel reads.
std::mutex g_statusLock;
ReplayStatus g_status;

void SetStatus(const std::function<void(ReplayStatus&)>& change) {
    std::lock_guard lock(g_statusLock);
    change(g_status);
}

// "rec-20261128-153000<suffix>.tasinputs": the date first, so a sort by name is newest first.
std::string TimeName(const SYSTEMTIME& t, const std::string& suffix) {
    char name[48];
    snprintf(name, sizeof(name), "rec-%04d%02d%02d-%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
             t.wSecond);
    return name + suffix + ".tasinputs";
}

// =====================================================================================
// The save a recording starts from (game thread; devlog section 13)
// =====================================================================================
// When a load starts while a recording or replay is armed, the game's m_SavegameSlot is the slot
// being loaded, and its file is read then (to hash it, and to keep a copy next to the recording).
// At frame 0: was it really a save load? A map transition leaves the slot at the last autosave.
// It was a save load if that slot's file is the last save the game read through Steam, during the
// load or up to 10 s before it (measured: a quickload reads DisQuickSave.sav 0.15 s before the
// loading screen; a map transition reads none). The first test, "a new player pawn", never worked:
// every recording until 2026-11-30 said save=none (the new pawn probably reuses the old address).
struct StartSave {
    int slot = -1;
    std::string file;  // "DisMission1.sav"
    uint64_t hash = 0;
    std::vector<uint8_t> bytes;
};
StartSave g_loadSave;           // read when the last load started
double g_loadStartedAt = 0.0;   // timectl::RealSeconds() then
bool g_startedFromSave = false;  // the running recording or replay started from g_loadSave

void NoteLoadStart() {
    g_loadSave = StartSave{};
    g_loadStartedAt = timectl::RealSeconds();
    int slot = game::ReadMission().saveSlot;
    if (!savefiles::ReadSlot(slot, g_loadSave.bytes)) return;
    g_loadSave.slot = slot;
    g_loadSave.file = savefiles::SlotFile(slot);
    g_loadSave.hash = savefiles::Hash(g_loadSave.bytes);
}

void DecideStartSave() {
    double window = timectl::RealSeconds() - g_loadStartedAt + 10.0;
    g_startedFromSave = g_loadSave.slot >= 0 && savefiles::GameReadSlot(g_loadSave.slot, window);
    if (g_startedFromSave) {
        LOG("Started from a save load: slot %d (%s, %016llX)", g_loadSave.slot, g_loadSave.file.c_str(),
            g_loadSave.hash);
    } else {
        LOG("Started at a map transition (no save was loaded)");
    }
}

// The name of the save's copy next to the recordings: "DisMission1-0123456789ABCDEF.sav". The hash
// in the name lets recordings from the same save share one copy.
std::string SaveCopyName(const std::string& file, uint64_t hash) {
    char suffix[24];
    snprintf(suffix, sizeof(suffix), "-%016llX.sav", hash);
    return file.substr(0, file.rfind('.')) + suffix;
}

// =====================================================================================
// The recorder (game thread only)
// =====================================================================================
// It writes what the game received, frame by frame. A recording uses it for your own input; a
// replay uses it too, for the input it hands over (the "shadow" file, see replay.h), so a take
// over only has to switch where the input comes from.

FILE* g_file = nullptr;
std::wstring g_filePath;      // where the open file is being written
std::string g_finalName;      // the name it gets when it's closed (a branch is renamed then)
bool g_isShadow = false;      // a replay's own recording that wasn't taken over: deleted when closed
std::string g_branchOf;       // a branch: the recording it was replayed from
bool g_frameRunning = false;  // a recorded frame has started (its checkpoint is written)
uint32_t g_frame = 0;         // the recorded (or replayed) frame that's running now
std::vector<Event> g_events;  // inputs delivered during the running frame
// What the game's direct keyboard reads (GetKeyState / GetAsyncKeyState) returned this frame:
// the first answer per key. All of them happen before the message pump at the end of the frame.
short g_keys[256]{};
bool g_keyRead[256]{};
short g_writtenKeys[256]{};   // the last set written to the file
POINT g_cursor{}, g_writtenCursor{};
bool g_cursorRead = false, g_cursorWritten = false;
float g_writtenFps = 0.0f;
uint32_t g_framesSinceFlush = 0;
// A loading screen in the middle of the file (devlog section 19). The loading screen's own frames
// aren't written: how many there are depends on the disk, so they'd never match. The frame numbers
// just go on after it, and a "load" line marks where the next map starts.
bool g_inLoad = false;      // between WriterLoadStart and WriterLoadEnd
int32_t g_loadSaveSlot = -1;  // the save slot the load read (13 = a quickload), for the load line
std::string g_loadKey;      // recordings: the first key you pressed during the load (it dismissed it)

void AppendEvent(std::string& line, const Event& e) {
    char text[192];
    std::string name = e.kind == 'C' ? std::string() : game::NameText(e.name);
    if (name.empty()) name = "?";  // shouldn't happen
    if (e.nameNumber) name += "#" + std::to_string(e.nameNumber);
    if (e.kind == 'K') {
        snprintf(text, sizeof(text), "K %s %s", name.c_str(), EventName(e.event));
        line += text;
        if (e.amount != 1.0f) {
            snprintf(text, sizeof(text), " a=%.9g", e.amount);
            line += text;
        }
    } else if (e.kind == 'A') {
        // %.9g writes a float with enough digits to read back the exact same value.
        snprintf(text, sizeof(text), "A %s %.9g %.9g", name.c_str(), e.delta, e.deltaTime);
        line += text;
    } else {
        snprintf(text, sizeof(text), "C %X", e.character);
        line += text;
    }
    if (e.controller) line += " c=" + std::to_string(e.controller);
    if (e.gamepad) line += " g";
}

// Everything the running frame received: its input events, then the direct keyboard and cursor
// reads if they changed since the last frame that wrote them.
void FlushFrame() {
    if (!g_file || !g_frameRunning) return;
    if (!g_events.empty()) {
        std::string line = std::to_string(g_frame);
        for (size_t i = 0; i < g_events.size(); ++i) {
            line += i == 0 ? " " : " | ";
            AppendEvent(line, g_events[i]);
        }
        fprintf(g_file, "%s\n", line.c_str());
    }
    short now[256];
    for (int vk = 0; vk < 256; ++vk) now[vk] = g_keyRead[vk] ? g_keys[vk] : short(0);
    if (std::memcmp(now, g_writtenKeys, sizeof(now)) != 0) {
        fprintf(g_file, "keys %u", g_frame);
        for (int vk = 0; vk < 256; ++vk) {
            if (now[vk]) fprintf(g_file, " %02X:%04X", vk, unsigned(uint16_t(now[vk])));
        }
        fputc('\n', g_file);
        std::memcpy(g_writtenKeys, now, sizeof(now));
    }
    if (g_cursorRead &&
        (!g_cursorWritten || g_cursor.x != g_writtenCursor.x || g_cursor.y != g_writtenCursor.y)) {
        fprintf(g_file, "cursor %u %ld %ld\n", g_frame, g_cursor.x, g_cursor.y);
        g_writtenCursor = g_cursor;
        g_cursorWritten = true;
    }
    g_events.clear();
    std::memset(g_keyRead, 0, sizeof(g_keyRead));
    g_cursorRead = false;
}

// The state at the start of a frame, before the world ticks: where a replay checks it's in sync.
// `p` is read once per frame by the caller (a replay compares the same snapshot).
void WriteCheckpoint(const game::PlayerSnapshot& p) {
    float fps = determinism::EffectiveFps();
    if (fps != g_writtenFps) {
        fprintf(g_file, "fps %u %.9g\n", g_frame, fps);  // the fixed step's fps changed (a bind)
        g_writtenFps = fps;
    }
    if (!p.valid) {
        fprintf(g_file, "check %u -\n", g_frame);
        return;
    }
    fprintf(g_file, "check %u %.9g %.9g %.9g %.9g %.9g %.9g %d %d %08X\n", g_frame, p.position.x, p.position.y,
            p.position.z, p.velocity.x, p.velocity.y, p.velocity.z, p.view.rotation.yaw, p.view.rotation.pitch,
            determinism::RandHash());
}

// A loading screen starts while the file goes on: the frame that ran before it is complete, and
// the next number goes to the first frame after the load. g_frame moves on even without a file:
// a replay counts its frames with it too.
void WriterLoadStart() {
    if (g_frameRunning) {
        FlushFrame();
        ++g_frame;
    }
    g_frameRunning = false;
    g_inLoad = true;
    g_loadKey.clear();
    g_loadSaveSlot = game::ReadMission().saveSlot;
}

// The loading screen is gone (right after the load's reseed): the "load" line for the frame that
// starts now. `key` is the key that got the game past "press any key" ("" if unknown).
void WriterLoadEnd(const std::string& key) {
    g_inLoad = false;
    if (!g_file) return;
    std::string line = "load " + std::to_string(g_frame) + " map=" + game::LevelName() +
                       " mission=" + std::to_string(game::CurrentMission());
    uint32_t calls = 0, hash = 0;
    if (determinism::LastLoadRng(calls, hash)) {
        char rng[32];
        snprintf(rng, sizeof(rng), " rng=%u %08X", calls, hash);
        line += rng;
    }
    line += " slot=" + std::to_string(g_loadSaveSlot);
    if (!key.empty()) line += " key=" + key;
    fprintf(g_file, "%s\n", line.c_str());
}

// Flush to disk about once a second, so a crash doesn't lose the recording.
void MaybeFlushToDisk() {
    if (++g_framesSinceFlush >= 60) {
        fflush(g_file);
        g_framesSinceFlush = 0;
    }
}

// Opens <the current mission and map's folder>\<fileName> for writing. The writer starts over at
// frame 0.
bool OpenOutput(const std::string& fileName) {
    std::wstring dir = CurrentDir();
    paths::EnsureDir(dir);
    g_filePath = dir + L"\\" + Widen(fileName);
    if (_wfopen_s(&g_file, g_filePath.c_str(), L"w") || !g_file) {
        g_file = nullptr;
        LOG("Could not create %s", fileName.c_str());
        return false;
    }
    g_frame = 0;
    g_frameRunning = false;
    g_events.clear();
    std::memset(g_keyRead, 0, sizeof(g_keyRead));
    std::memset(g_writtenKeys, 0, sizeof(g_writtenKeys));
    g_cursorRead = g_cursorWritten = false;
    g_writtenFps = 0.0f;
    g_framesSinceFlush = 0;
    return true;
}

// The header: where and how the recording starts (frame 0, right after the load's reseed).
void WriteHeader(const SYSTEMTIME& t) {
    game::PlayerSnapshot p = game::ReadPlayer();
    uint32_t loadCalls = 0, loadHash = 0;
    bool loadKnown = determinism::LastLoadRng(loadCalls, loadHash);
    fprintf(g_file, "tasinputs=1\n");
    fprintf(g_file, "tool=TAShonored %s\n", TASHONORED_VERSION);
    fprintf(g_file, "created=%04d-%02d-%02d %02d:%02d:%02d\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
            t.wSecond);
    fprintf(g_file, "map=%s\n", game::LevelName().c_str());
    game::MissionInfo mission = game::ReadMission();
    fprintf(g_file, "mission=%d\n", game::CurrentMission());  // 0 = Dishonored ... 8; -1 unknown
    if (mission.valid) fprintf(g_file, "difficulty=%d\n", int(mission.difficulty));  // 0 Easy ... 3 Very Hard
    if (p.valid) {
        fprintf(g_file, "start=%.9g %.9g %.9g %d %d\n", p.position.x, p.position.y, p.position.z,
                p.view.rotation.yaw, p.view.rotation.pitch);
    }
    if (loadKnown) fprintf(g_file, "load=%u %08X\n", loadCalls, loadHash);
    if (g_startedFromSave) {  // the save it starts from: slot, file and hash (a copy is kept next to it)
        fprintf(g_file, "save=%d %s %016llX\n", g_loadSave.slot, g_loadSave.file.c_str(), g_loadSave.hash);
    } else {
        fprintf(g_file, "save=none\n");  // a map transition: there's no save to load
    }
    int randMode = determinism::RandMode();
    fprintf(g_file, "fps=%.9g followcap=%d seed=%u lockstep=%d%s\n", determinism::EffectiveFps(),
            determinism::FollowCap() ? 1 : 0, determinism::Seed(), determinism::LockstepClock() ? 1 : 0,
            randMode == 3   ? " rand=persite srand=persite threadlag=0"
            : randMode == 2 ? " rand=persite"
            : randMode == 1 ? " facerand=1"
                            : "");
    fprintf(g_file, "settings=%08X\n", InputSettingsHash());
    fprintf(g_file,
            "# Lines: \"<frame> <event> | <event> ...\" are the inputs the game received during that frame:\n"
            "#   K <key> Pressed|Released|Repeat|DoubleClick [a=<amount>]   A <axis> <amount> <frame time>   "
            "C <character, hex>\n"
            "#   (c=<controller> and g = gamepad when they apply). Frames without input are left out.\n"
            "# \"keys <frame> <vk>:<state> ...\" = what the game's direct keyboard reads saw, from that frame on.\n"
            "# \"cursor <frame> x y\" = the cursor position, from that frame on.\n"
            "# \"fps <frame> <fps>\" = the fixed step's fps, from that frame on.\n"
            "# \"check <frame> pos(3) vel(3) yaw pitch randhash\" = the state at the frame's start.\n"
            "# \"branch=<file> <frame>\" = a take over: the frames before it were replayed from that file.\n"
            "# \"save=<slot> <file> <hash>\" = the save it starts from; <file minus .sav>-<hash>.sav next to\n"
            "#   this file is a copy of it. save=none: it starts at a map transition.\n"
            "# \"load <frame> map=<map> mission=<n> rng=<calls> <hash> slot=<slot> key=<key>\" = a loading screen\n"
            "#   before that frame (its own frames aren't recorded); key = the key that got past it.\n");
}

// The final path of the open file: its final name, in the folder it's being written in.
std::wstring FinalPath() { return g_filePath.substr(0, g_filePath.find_last_of(L'\\') + 1) + Widen(g_finalName); }

// Closes the open file. Kept: it gets its end line and its final name (a branch is renamed
// from .part). Not kept (a replay's own recording without a take over): deleted.
// Returns the number of frames it had.
uint32_t CloseOutput(bool keep, const char* why) {
    g_inLoad = false;
    if (!g_file) {
        g_isShadow = false;
        g_frameRunning = false;
        g_events.clear();
        return 0;
    }
    // No frame running: either nothing was recorded yet (g_frame is 0), or a loading screen is on
    // and g_frame is already the number of frames written (see WriterLoadStart).
    uint32_t frames = g_frameRunning ? g_frame + 1 : g_frame;
    if (keep) fprintf(g_file, "end=%u\n# stopped: %s\n", frames, why);
    fclose(g_file);
    g_file = nullptr;
    if (!keep) {
        DeleteFileW(g_filePath.c_str());
    } else {
        std::wstring finalPath = FinalPath();
        if (finalPath != g_filePath && !MoveFileW(g_filePath.c_str(), finalPath.c_str())) {
            LOG("Could not rename the recording to %s (error %lu); it's still the .part file", g_finalName.c_str(),
                GetLastError());
        }
        // Keep a copy of the save it starts from, so it can still be replayed after that slot is
        // overwritten, and shared. Recordings from the same save share the copy.
        if (g_startedFromSave && !g_loadSave.bytes.empty()) {
            std::wstring copy = finalPath.substr(0, finalPath.find_last_of(L'\\') + 1) +
                                Widen(SaveCopyName(g_loadSave.file, g_loadSave.hash));
            if (GetFileAttributesW(copy.c_str()) == INVALID_FILE_ATTRIBUTES &&
                !savefiles::WriteOwnFile(copy, g_loadSave.bytes)) {
                LOG("Could not write the save's copy next to the recording");
            }
        }
    }
    g_isShadow = false;
    g_frameRunning = false;
    g_events.clear();
    return frames;
}

void FinishRecording(const char* why) {
    if (g_file) {
        uint32_t frames = CloseOutput(true, why);
        LOG("Recording stopped (%s): %u frames, %s", why, frames, g_finalName.c_str());
        char toast[96];
        snprintf(toast, sizeof(toast), "%s saved: %u frames", g_branchOf.empty() ? "Recording" : "Branch", frames);
        overlay::Toast(toast);
    }
    g_frameRunning = false;
    g_events.clear();
    g_mode = Mode::Idle;
    determinism::SetForcedForInputs(false);
}

void StartRecording() {
    DecideStartSave();
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::string name = TimeName(t, "");
    if (!OpenOutput(name)) {
        overlay::Toast("Could not create the recording file (see log)");
        g_mode = Mode::Idle;
        determinism::SetForcedForInputs(false);
        return;
    }
    g_finalName = name;
    g_isShadow = false;
    g_branchOf.clear();
    SetLastFile(name, g_filePath);
    WriteHeader(t);
    g_framesSoFar = 0;
    SetStatus([](ReplayStatus& s) { s.takeOverFrame = -1; });  // not a branch
    g_mode = Mode::Recording;
    LOG("Recording started: %s (map %s)", name.c_str(), game::LevelName().c_str());
    overlay::Toast("Recording");
}

void OnFrameRecording() {
    if (!g_file || g_inLoad) return;  // a loading screen's frames aren't recorded
    if (g_frameRunning) {
        FlushFrame();  // the frame that just ended
        ++g_frame;
    }
    g_frameRunning = true;
    WriteCheckpoint(game::ReadPlayer());
    g_framesSoFar = g_frame + 1;
    MaybeFlushToDisk();
}

// =====================================================================================
// Reading a recording (hotkey thread)
// =====================================================================================

struct Checkpoint {
    bool present = false;  // the file has a check line for this frame
    bool valid = false;    // ...with a player in it
    float pos[3]{}, vel[3]{};
    int32_t yaw = 0, pitch = 0;
    uint32_t hash = 0;
};

// A loading screen in a recording (a "load" line): the frames from `frame` on are after it.
struct LoadMark {
    uint32_t frame = 0;
    std::string map;        // where the recording went on
    int32_t mission = -1;
    bool hasRng = false;    // the load's random numbers, as recorded
    uint32_t rngCalls = 0, rngHash = 0;
    std::string keyName;    // the key that got past "press any key"
    int32_t key = -1;       // ...as an FName index, the key a replay sends (-1: none known)
    // The recording still held that key when the loading screen ended: its first event after
    // the load is a Released (or a mouse button's Repeat). The replay leaves it held too.
    bool keyHeld = false;
};

// A parsed recording. Built on the hotkey thread, then only read (by the game thread), so it
// needs no lock: it's handed over as a shared_ptr to a const object.
struct Recording {
    std::wstring path;
    std::string file, map;  // file = the name part of path
    int32_t mission = -1;   // 0 = Dishonored ... 8; -1 = not in the file (older recordings) or unknown
    int32_t saveSlot = -1;  // the save it starts from (save= line); -1 = none or not in the file
    std::string saveFile;
    uint64_t saveHash = 0;
    bool fromTransition = false;  // save=none: it starts at a map transition
    bool hasStart = false;
    float start[3]{};
    bool hasLoad = false;
    uint32_t loadCalls = 0, loadHash = 0;
    float fps = 0.0f;
    uint32_t seed = 0, settings = 0;
    // How random numbers were handed out (determinism::SetRandMode, devlog section 20), from the
    // fps= line: srand=persite = 3, rand=persite = 2, facerand=1 = 1, none (older recordings) = 0.
    int randMode = 0;
    uint32_t frames = 0;
    std::vector<std::vector<Event>> events;  // [frame]
    std::vector<std::pair<uint32_t, std::vector<std::pair<int, short>>>> keys;  // changes, by frame
    std::vector<std::pair<uint32_t, POINT>> cursor;  // changes, by frame
    std::vector<std::pair<uint32_t, float>> fpsChanges;
    std::vector<Checkpoint> checks;  // [frame]
    std::vector<LoadMark> loads;     // loading screens, by frame
    // Every keyboard key and mouse button with its FName index (virtual key, name), for the held
    // keys at the end of a replay or a take over. Built here because the first name lookup
    // reads the whole name table, too slow for the game thread.
    std::vector<std::pair<int, int32_t>> keyNames;
};

// Turns "K SpaceBar Pressed a=0.5 c=1 g" into an Event. False (with a reason) if it can't.
bool ParseEvent(const std::string& text, Event& e, std::string& error) {
    std::vector<std::string> t;
    for (size_t i = 0; i < text.size();) {
        while (i < text.size() && text[i] == ' ') ++i;
        size_t j = i;
        while (j < text.size() && text[j] != ' ') ++j;
        if (j > i) t.push_back(text.substr(i, j - i));
        i = j;
    }
    if (t.empty()) {
        error = "empty event";
        return false;
    }
    e = Event{t[0].size() == 1 ? t[0][0] : '?', 0, 0, 0, 0, 1.0f, 0.0f, 0.0f, 0, 0};
    size_t extras = 0;
    auto resolveName = [&](const std::string& nameText) {
        std::string base = nameText;
        if (size_t hash = base.find('#'); hash != std::string::npos) {
            e.nameNumber = std::atoi(base.c_str() + hash + 1);
            base.resize(hash);
        }
        e.name = game::FindName(base);
        if (e.name < 0) error = "unknown key name '" + base + "'";
        return e.name >= 0;
    };
    if (e.kind == 'K') {
        if (t.size() < 3) {
            error = "K needs a key and an event";
            return false;
        }
        if (!resolveName(t[1])) return false;
        e.event = -1;
        for (int i = 0; i < 5; ++i) {
            if (_stricmp(t[2].c_str(), kEventNames[i]) == 0) e.event = i;
        }
        if (e.event < 0) {
            error = "unknown event '" + t[2] + "'";
            return false;
        }
        extras = 3;
    } else if (e.kind == 'A') {
        if (t.size() < 4) {
            error = "A needs an axis, an amount and a frame time";
            return false;
        }
        if (!resolveName(t[1])) return false;
        e.event = 4;
        e.delta = std::strtof(t[2].c_str(), nullptr);  // reads %.9g back to the exact float
        e.deltaTime = std::strtof(t[3].c_str(), nullptr);
        extras = 4;
    } else if (e.kind == 'C') {
        if (t.size() < 2) {
            error = "C needs a character code";
            return false;
        }
        e.character = uint32_t(std::strtoul(t[1].c_str(), nullptr, 16));
        extras = 2;
    } else {
        error = "unknown event kind '" + t[0] + "'";
        return false;
    }
    for (size_t i = extras; i < t.size(); ++i) {
        if (t[i].rfind("a=", 0) == 0) {
            e.amount = std::strtof(t[i].c_str() + 2, nullptr);
        } else if (t[i].rfind("c=", 0) == 0) {
            e.controller = std::atoi(t[i].c_str() + 2);
        } else if (t[i] == "g") {
            e.gamepad = 1;
        }
    }
    return true;
}

// Reads a .tasinputs file. Unknown lines are skipped, so files can carry notes. Errors name the
// line, because people will edit these files by hand.
std::shared_ptr<Recording> LoadRecording(const std::wstring& path, std::string& error) {
    std::string file = NameOf(path);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"r") || !f) {
        error = "can't open " + file;
        return nullptr;
    }
    auto rec = std::make_shared<Recording>();
    rec->path = path;
    rec->file = file;
    uint32_t endFrames = 0, maxFrame = 0;
    bool anyFrame = false;
    auto frameSlot = [&](uint32_t frame) {
        if (frame >= 2000000) return false;  // over 9 hours at 60 fps: a typo
        if (rec->events.size() <= frame) rec->events.resize(frame + 1);
        if (rec->checks.size() <= frame) rec->checks.resize(frame + 1);
        maxFrame = std::max(maxFrame, frame);
        anyFrame = true;
        return true;
    };
    // Lines can be long: a frame after a pause gets everything that piled up meanwhile (one
    // had over a thousand mouse-wheel events), so a line is read in as many pieces as it takes.
    char buffer[8192];
    int lineNumber = 0;
    std::string pending;
    while (fgets(buffer, sizeof(buffer), f)) {
        pending += buffer;
        if (pending.back() != '\n' && !feof(f)) continue;  // the rest of this line comes next
        ++lineNumber;
        std::string line;
        line.swap(pending);  // `pending` starts empty for the next line
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        char* rest = nullptr;
        auto fail = [&](const std::string& why) {
            error = file + " line " + std::to_string(lineNumber) + ": " + why;
        };
        if (std::isdigit(static_cast<unsigned char>(line[0]))) {
            // "<frame> <event> | <event> ..."
            uint32_t frame = uint32_t(std::strtoul(line.c_str(), &rest, 10));
            if (!frameSlot(frame)) {
                fail("frame number too large");
                break;
            }
            std::string events = rest;
            size_t start = 0;
            while (start <= events.size()) {
                size_t bar = events.find('|', start);
                std::string one = events.substr(start, bar == std::string::npos ? std::string::npos : bar - start);
                if (one.find_first_not_of(' ') != std::string::npos) {
                    Event e{};
                    std::string why;
                    if (!ParseEvent(one, e, why)) {
                        fail(why);
                        break;
                    }
                    rec->events[frame].push_back(e);
                }
                if (bar == std::string::npos) break;
                start = bar + 1;
            }
            if (!error.empty()) break;
        } else if (line.rfind("check ", 0) == 0) {
            uint32_t frame = uint32_t(std::strtoul(line.c_str() + 6, &rest, 10));
            if (!frameSlot(frame)) continue;
            Checkpoint& c = rec->checks[frame];
            c.present = true;
            float v[6];
            int32_t yaw, pitch;
            unsigned hash;
            if (sscanf_s(rest, "%f %f %f %f %f %f %d %d %X", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &yaw, &pitch,
                         &hash) == 9) {
                c.valid = true;
                std::copy(v, v + 3, c.pos);
                std::copy(v + 3, v + 6, c.vel);
                c.yaw = yaw;
                c.pitch = pitch;
                c.hash = hash;
            }
        } else if (line.rfind("keys ", 0) == 0) {
            uint32_t frame = uint32_t(std::strtoul(line.c_str() + 5, &rest, 10));
            std::vector<std::pair<int, short>> set;
            for (char* p = rest; *p;) {
                while (*p == ' ') ++p;
                if (!*p) break;
                char* end = nullptr;
                int vk = int(std::strtoul(p, &end, 16));
                if (*end != ':') break;
                short state = short(std::strtoul(end + 1, &end, 16));
                set.emplace_back(vk, state);
                p = end;
            }
            rec->keys.emplace_back(frame, std::move(set));
        } else if (line.rfind("cursor ", 0) == 0) {
            uint32_t frame = 0;
            long x = 0, y = 0;
            if (sscanf_s(line.c_str() + 7, "%u %ld %ld", &frame, &x, &y) == 3) {
                rec->cursor.push_back({frame, POINT{x, y}});
            }
        } else if (line.rfind("fps ", 0) == 0) {
            uint32_t frame = 0;
            float fps = 0.0f;
            if (sscanf_s(line.c_str() + 4, "%u %f", &frame, &fps) == 2) rec->fpsChanges.emplace_back(frame, fps);
        } else if (line.rfind("load ", 0) == 0) {
            // "load <frame> map=<map> mission=<n> rng=<calls> <hash> slot=<slot> key=<key>"
            LoadMark mark;
            mark.frame = uint32_t(std::strtoul(line.c_str() + 5, &rest, 10));
            std::vector<std::string> words;
            for (const char* p = rest; *p;) {
                while (*p == ' ') ++p;
                const char* end = p;
                while (*end && *end != ' ') ++end;
                if (end > p) words.emplace_back(p, end);
                p = end;
            }
            for (size_t i = 0; i < words.size(); ++i) {
                const std::string& w = words[i];
                if (w.rfind("map=", 0) == 0) {
                    mark.map = w.substr(4);
                } else if (w.rfind("mission=", 0) == 0) {
                    mark.mission = int32_t(std::strtol(w.c_str() + 8, nullptr, 10));
                } else if (w.rfind("rng=", 0) == 0 && i + 1 < words.size()) {
                    mark.hasRng = true;
                    mark.rngCalls = uint32_t(std::strtoul(w.c_str() + 4, nullptr, 10));
                    mark.rngHash = uint32_t(std::strtoul(words[++i].c_str(), nullptr, 16));
                } else if (w.rfind("key=", 0) == 0) {
                    mark.keyName = w.substr(4);
                }
            }
            // The key a replay sends to get past "press any key": the recording's, else Enter.
            if (!mark.keyName.empty()) mark.key = game::FindName(mark.keyName);
            if (mark.key < 0) mark.key = game::FindName("Enter");
            rec->loads.push_back(std::move(mark));
        } else if (line.rfind("map=", 0) == 0) {
            rec->map = line.substr(4);
        } else if (line == "save=none") {
            rec->fromTransition = true;
        } else if (line.rfind("save=", 0) == 0) {
            char saveFile[64] = {};
            unsigned long long hash = 0;
            if (sscanf_s(line.c_str() + 5, "%d %63s %llX", &rec->saveSlot, saveFile, unsigned(sizeof(saveFile)),
                         &hash) == 3) {
                rec->saveFile = saveFile;
                rec->saveHash = hash;
            } else {
                rec->saveSlot = -1;
            }
        } else if (line.rfind("mission=", 0) == 0) {
            rec->mission = int32_t(std::strtol(line.c_str() + 8, nullptr, 10));
        } else if (line.rfind("start=", 0) == 0) {
            int32_t yaw, pitch;
            rec->hasStart = sscanf_s(line.c_str() + 6, "%f %f %f %d %d", &rec->start[0], &rec->start[1],
                                     &rec->start[2], &yaw, &pitch) >= 3;
        } else if (line.rfind("load=", 0) == 0) {
            rec->hasLoad = sscanf_s(line.c_str() + 5, "%u %X", &rec->loadCalls, &rec->loadHash) == 2;
        } else if (line.rfind("fps=", 0) == 0) {
            sscanf_s(line.c_str() + 4, "%f", &rec->fps);
            if (const char* seed = std::strstr(line.c_str(), "seed=")) rec->seed = uint32_t(std::strtoul(seed + 5, nullptr, 10));
            if (std::strstr(line.c_str(), " srand=persite")) {
                rec->randMode = 3;
            } else if (std::strstr(line.c_str(), " rand=persite")) {
                rec->randMode = 2;
            } else if (std::strstr(line.c_str(), " facerand=1")) {
                rec->randMode = 1;
            }
        } else if (line.rfind("settings=", 0) == 0) {
            rec->settings = uint32_t(std::strtoul(line.c_str() + 9, nullptr, 16));
        } else if (line.rfind("end=", 0) == 0) {
            endFrames = uint32_t(std::strtoul(line.c_str() + 4, nullptr, 10));
        }
        // Anything else (tasinputs=, tool=, created=, notes) is skipped.
    }
    fclose(f);
    if (!error.empty()) return nullptr;
    rec->frames = std::max(endFrames, anyFrame ? maxFrame + 1 : 0u);
    if (rec->frames == 0) {
        error = file + ": no frames";
        return nullptr;
    }
    rec->events.resize(rec->frames);
    rec->checks.resize(rec->frames);
    // Hand edits may put change lines out of order; the replay walks them in frame order.
    auto byFrame = [](const auto& a, const auto& b) { return a.first < b.first; };
    std::stable_sort(rec->keys.begin(), rec->keys.end(), byFrame);
    std::stable_sort(rec->cursor.begin(), rec->cursor.end(), byFrame);
    std::stable_sort(rec->fpsChanges.begin(), rec->fpsChanges.end(), byFrame);
    std::stable_sort(rec->loads.begin(), rec->loads.end(),
                     [](const LoadMark& a, const LoadMark& b) { return a.frame < b.frame; });
    // Was the key that got past the loading screen still held after it? Its Pressed came during
    // the load (not recorded), so its first event after the load tells.
    for (size_t i = 0; i < rec->loads.size(); ++i) {
        LoadMark& mark = rec->loads[i];
        uint32_t end = i + 1 < rec->loads.size() ? rec->loads[i + 1].frame : rec->frames;
        bool decided = false;
        for (uint32_t frame = mark.frame; frame < end && frame < rec->frames && !decided; ++frame) {
            for (const Event& e : rec->events[frame]) {
                if (e.kind != 'K' || e.name != mark.key || e.nameNumber != 0 || e.event > 2) continue;
                mark.keyHeld = e.event != 0;  // Released or Repeat: it was down
                decided = true;
                break;
            }
        }
    }

    std::string unknown;
    for (int vk = 1; vk < 255; ++vk) {
        std::string name = UnrealKeyName(vk);
        if (name.empty()) continue;
        int32_t index = game::FindName(name);
        if (index >= 0) {
            rec->keyNames.emplace_back(vk, index);
        } else {
            unknown += " " + name;
        }
    }
    static bool unknownLogged = false;  // hotkey thread only
    if (!unknown.empty() && !unknownLogged) {
        unknownLogged = true;
        LOG("Replay: key names the game doesn't have (left out of the held-key check):%s", unknown.c_str());
    }
    return rec;
}

// The recordings list for the panel: the current mission and map's folder (newest first: the
// names start with the date and time).
std::mutex g_listLock;
std::vector<std::string> g_list;
std::wstring g_listDir;  // the folder g_list came from
int g_selected = 0;

void ScanRecordings() {
    std::wstring dir = CurrentDir();
    std::vector<std::string> names;
    WIN32_FIND_DATAW found;
    HANDLE search = FindFirstFileW((dir + L"\\*.tasinputs").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            std::string name;
            bool ascii = true;
            for (const wchar_t* c = found.cFileName; *c; ++c) {
                if (*c > 127) ascii = false;
                name.push_back(char(*c));
            }
            if (ascii) names.push_back(name);  // our own file names are ASCII; skip others
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
    std::sort(names.rbegin(), names.rend());
    std::lock_guard lock(g_listLock);
    std::string current = g_selected >= 0 && g_selected < int(g_list.size()) ? g_list[g_selected] : std::string();
    g_list = std::move(names);
    g_listDir = dir;
    g_selected = 0;
    for (int i = 0; i < int(g_list.size()); ++i) {
        if (g_list[i] == current) g_selected = i;
    }
}

// =====================================================================================
// Replaying (game thread, except where noted)
// =====================================================================================

std::mutex g_pendingLock;
std::shared_ptr<const Recording> g_pending;  // loaded and armed, waiting for a load
std::shared_ptr<const Recording> g_playing;  // game thread only

// Game thread replay state.
bool g_replayStarted = false;
size_t g_keyIndex = 0, g_cursorIndex = 0, g_fpsIndex = 0;  // next change to apply, per track
short g_replayKeys[256]{};
bool g_haveCursor = false;
POINT g_replayCursor{};
std::set<std::pair<int32_t, int32_t>> g_heldKeys;  // keys the replay has pressed and not released
int32_t g_rngDriftFrame = -1, g_desyncFrame = -1, g_viewFrame = -1;
float g_distance = 0.0f, g_maxDistance = 0.0f;  // how far off the player is now / at most
int32_t g_maxViewDiff = 0;                       // camera yaw or pitch, at most (rotation units)

// Loading screens in the recording (devlog section 19). Game thread only.
bool g_replayInLoad = false;      // the recording's next loading screen is on now
bool g_waitingForLoad = false;    // the recording loads a map here, and the game hasn't yet
size_t g_loadIndex = 0;           // the recording's next load mark
uint32_t g_loadWaitFrames = 0;    // frames waited for that load so far
uint32_t g_lastLoadKeyFrame = 0;  // the engine frame "press any key" was last answered on
bool g_loadKeyDown = false;       // the replay's load key is down (a held-through key, see LoadMark)
std::vector<Event> g_skippedKeyEvents;  // a loading screen that came early: the skipped frames' keys
double g_loadRealStart = 0.0;     // real time the loading screen started
bool g_loadInputOpen = false;     // it took too long: your own keys go through, to get past it
constexpr uint32_t kLoadWaitFrames = 30;         // how late a load may start before it's a desync
constexpr uint32_t kLoadKeyEveryFrames = 10;     // how often the replay presses its key during a load
constexpr double kLoadInputAfterSeconds = 20.0;  // then your keys go through too

// Key events for the next UWindowsClient::Tick: the held-key fixes after a replay ends or is
// taken over (see ReconcileHeldKeys).
std::vector<Event> g_inputQueue;
// Keys ReconcileHeldKeys pressed, with the engine frame it happened on. A key you pressed while
// the game was paused is still in Windows' message queue, so the game's own Pressed for it comes
// a frame later. That second press is dropped (see DropDuplicatePress).
std::map<std::pair<int32_t, int32_t>, uint32_t> g_syntheticPresses;
constexpr uint32_t kDuplicatePressFrames = 5;

// Fast-forward to a frame, then pause (a rewind, or the panel's "pause at frame").
std::atomic<int32_t> g_pendingPauseAt{-1};  // for the armed replay; StartReplay takes it
int32_t g_pauseAt = -1;                     // game thread: the running replay's target (-1 = none)
double g_fastForwardStart = 0.0;            // real time the fast-forward started, for the log
bool g_fastForwardHeld = false;  // game thread: fast-forward is off for a conversation or the stats screen
std::atomic<bool> g_pauseAtOn{false};       // the panel's checkbox and frame
std::atomic<int32_t> g_pauseAtFrame{0};
// The quickload "key" (the FName GBA_QuickLoad) to send at the next UWindowsClient::Tick (-1 = none).
std::atomic<int32_t> g_quickloadKey{-1};

// Rewind (hotkey thread): it first has to wait until the game thread has stopped the recording.
std::atomic<bool> g_rewindRequested{false};
std::atomic<float> g_rewindSeconds{2.0f};  // [Replay] RewindSeconds
bool g_rewindWaiting = false;
std::wstring g_rewindPath;
int64_t g_rewindFrom = -1;  // the frame to go back from (-1 = the recording's end)
double g_rewindAskedAt = 0.0;
double g_rewindLoadDeadline = 0.0;  // fast-forward until the quickload's loading screen, at most until then

// The fps the recording used on a frame (from its "fps" lines, else its header).
float FpsAt(const Recording& rec, uint32_t frame) {
    float fps = rec.fps;
    for (const auto& [from, value] : rec.fpsChanges) {
        if (from > frame) break;
        fps = value;
    }
    return fps;
}

// The frame `seconds` of game time before frame `from` (frames can differ in length: fps binds).
uint32_t FramesBack(const Recording& rec, uint32_t from, float seconds) {
    double back = 0.0;
    uint32_t frame = from;
    while (frame > 0 && back < seconds) {
        float fps = FpsAt(rec, frame);
        back += 1.0 / (fps > 0.0f ? fps : 60.0f);
        --frame;
    }
    return frame;
}

// Turns fast-forward off, whether or not the replay got to its target.
void StopFastForward() {
    if (g_pauseAt >= 0 || timectl::FastForward()) timectl::SetFastForward(false);
    g_pauseAt = -1;
    g_fastForwardHeld = false;
    SetStatus([](ReplayStatus& s) { s.pauseAt = -1; });
}

// The replay got to the frame it was fast-forwarding to: pause there (at the start of the next
// frame, so this one is the frame the panel shows and a take over starts right after it).
void ReachedPauseAt() {
    double took = timectl::RealSeconds() - g_fastForwardStart;
    StopFastForward();
    timectl::Pause();
    LOG("Fast-forward reached frame %u in %.1f s (%.0f frames per second); paused", g_frame, took,
        (g_frame + 1) / std::max(took, 0.001));
    char toast[96];
    snprintf(toast, sizeof(toast), "Paused at frame %u: take over, step or watch", g_frame);
    overlay::Toast(toast);
}

// When a replay hands control back (it ended, or you took over), the game still holds the keys
// the replay pressed, and doesn't know about the keys you're holding: their real presses were
// kept from it during the replay. This brings the game in line with your keyboard and mouse:
// a Released for each key the replay holds that you don't, a Pressed for each key you hold
// that the replay doesn't. Gamepad buttons can't be read here, so they're always released.
// The events go to the game at the next UWindowsClient::Tick.
void ReconcileHeldKeys(const Recording& rec, const char* when) {
    std::set<std::pair<int32_t, int32_t>> down;
    for (const auto& [vk, name] : rec.keyNames) {
        if (input::PhysicallyDown(vk) && !IsOurKey(name)) down.insert({name, 0});
    }
    std::string released, pressed;
    for (const auto& key : g_heldKeys) {
        if (down.count(key)) continue;  // held in the game and by you: nothing to do
        g_inputQueue.push_back(Event{'K', 0, key.first, key.second, 1, 1.0f, 0.0f, 0.0f, 0, 0});
        released += " " + game::NameText(key.first);
    }
    uint32_t now = determinism::FrameCounter();
    for (const auto& key : down) {
        if (g_heldKeys.count(key)) continue;
        g_inputQueue.push_back(Event{'K', 0, key.first, key.second, 0, 1.0f, 0.0f, 0.0f, 0, 0});
        g_syntheticPresses[key] = now;
        pressed += " " + game::NameText(key.first);
    }
    g_heldKeys.clear();
    if (!released.empty() || !pressed.empty()) {
        LOG("Held keys (%s): released%s; pressed%s", when, released.empty() ? " none" : released.c_str(),
            pressed.empty() ? " none" : pressed.c_str());
    }
}

// A real Pressed for a key ReconcileHeldKeys pressed a moment ago: the game already has it.
bool DropDuplicatePress(const Event& e) {
    uint32_t now = determinism::FrameCounter();
    for (auto it = g_syntheticPresses.begin(); it != g_syntheticPresses.end();) {
        it = now - it->second > kDuplicatePressFrames ? g_syntheticPresses.erase(it) : std::next(it);
    }
    auto found = g_syntheticPresses.find({e.name, e.nameNumber});
    if (found == g_syntheticPresses.end()) return false;
    if (e.event == 1) {  // released: the window ends, and the release goes through
        g_syntheticPresses.erase(found);
        return false;
    }
    if (e.event != 0) return false;  // repeats go through
    g_syntheticPresses.erase(found);
    LOG("Dropped a second press of %s (already pressed when the replay handed over)", game::NameText(e.name).c_str());
    return true;
}

// An event the replay (or a held-key fix) handed to the game: the replay's own recording notes it.
void NoteInjected(const Event& e) {
    if (g_file && g_frameRunning) g_events.push_back(e);
}

void FinishReplay(const char* why) {
    if (!g_playing) return;
    std::shared_ptr<const Recording> rec = g_playing;
    uint32_t frames = rec->frames;
    std::string result = g_desyncFrame >= 0 ? "player desync from frame " + std::to_string(g_desyncFrame) +
                                                  " (at most " + std::to_string(g_maxDistance) + " units off)"
                         : g_viewFrame >= 0 ? "player in sync, camera off from frame " + std::to_string(g_viewFrame) +
                                                  " (at most " + std::to_string(g_maxViewDiff) + " rotation units)"
                         : g_rngDriftFrame >= 0
                             ? "in sync (random numbers drift from frame " + std::to_string(g_rngDriftFrame) + ")"
                             : "in sync";
    LOG("Replay stopped (%s) at frame %u of %u: %s", why, g_frame, frames, result.c_str());
    char toast[128];
    if (g_desyncFrame >= 0) {
        snprintf(toast, sizeof(toast), "Replay ended: DESYNC from frame %d", g_desyncFrame);
    } else if (g_viewFrame >= 0) {
        snprintf(toast, sizeof(toast), "Replay ended: player in sync, camera off from frame %d", g_viewFrame);
    } else {
        snprintf(toast, sizeof(toast), "Replay ended: in sync (%u frames)", g_frame);
    }
    overlay::Toast(toast);
    CloseOutput(false, why);  // no take over: the replay's own recording isn't needed
    ReconcileHeldKeys(*rec, "the replay ended");
    StopFastForward();
    g_playing.reset();
    g_replayStarted = false;
    g_takeOverRequested = false;
    g_replayInLoad = g_waitingForLoad = false;
    g_skippedKeyEvents.clear();
    SetStatus([&](ReplayStatus& s) {
        s.finished = true;
        s.loading = false;
    });
    determinism::SetFpsOverride(0.0f);
    determinism::SetForcedForInputs(false);
    g_mode = Mode::Idle;
}

void StartReplay() {
    {
        std::lock_guard lock(g_pendingLock);
        g_playing = g_pending;
        g_pending.reset();
    }
    if (!g_playing) {
        g_mode = Mode::Idle;
        determinism::SetForcedForInputs(false);
        return;
    }
    const Recording& rec = *g_playing;
    DecideStartSave();
    g_frame = 0;
    g_replayStarted = false;
    g_takeOverRequested = false;
    g_keyIndex = g_cursorIndex = g_fpsIndex = 0;
    std::memset(g_replayKeys, 0, sizeof(g_replayKeys));
    g_haveCursor = false;
    g_heldKeys.clear();
    g_rngDriftFrame = g_desyncFrame = g_viewFrame = -1;
    g_distance = g_maxDistance = 0.0f;
    g_maxViewDiff = 0;
    g_replayInLoad = g_waitingForLoad = g_loadInputOpen = false;
    g_skippedKeyEvents.clear();
    g_loadIndex = 0;
    g_loadWaitFrames = 0;

    // Is this the same situation the recording started from? Mismatches are warnings: the
    // checkpoints will show whether it matters.
    std::string warning;
    std::string map = game::LevelName();
    uint32_t loadCalls = 0, loadHash = 0;
    int32_t mission = game::CurrentMission();
    if (!rec.map.empty() && Lower(rec.map) != Lower(map)) {
        warning = "recorded in " + rec.map + ", this is " + map;
    } else if (rec.mission >= 0 && mission >= 0 && rec.mission != mission) {
        warning = "recorded in another mission (" + std::string(game::MissionName(rec.mission) ? game::MissionName(rec.mission) : "?") + ")";
    } else if (rec.saveHash && !g_startedFromSave) {
        warning = "recorded from a save (" + rec.saveFile + "), this was a map transition";
    } else if (rec.saveHash && g_loadSave.hash != rec.saveHash) {
        warning = "a different save than the recording's (" + rec.saveFile + " changed since?)";
    } else if (rec.hasLoad && determinism::LastLoadRng(loadCalls, loadHash) &&
               (loadCalls != rec.loadCalls || loadHash != rec.loadHash)) {
        warning = "this load differs from the recording's (a different save?)";
    } else if (rec.settings && rec.settings != InputSettingsHash()) {
        warning = "your input settings (binds, sensitivity) changed since the recording";
    } else if (rec.seed != determinism::Seed()) {
        warning = "[Research] Seed differs from the recording's";
    } else if (rec.randMode < 3) {
        // Its branches keep that mode too, since their first part was made under it.
        warning = "an older recording (random numbers mode " + std::to_string(rec.randMode) +
                  "): it and its branches drift more. A new recording replays best";
    }
    if (!warning.empty()) LOG("Replay warning: %s", warning.c_str());
    // Fast-forward to a frame (a rewind, or the panel's "pause at frame")?
    g_pauseAt = std::min(g_pendingPauseAt.exchange(-1), int32_t(rec.frames) - 1);
    if (g_pauseAt >= 0) {
        timectl::SetFastForward(true);
        g_fastForwardStart = timectl::RealSeconds();
        LOG("Replay: fast-forwarding to frame %d", g_pauseAt);
    }
    int32_t pauseAt = g_pauseAt;
    SetStatus([&](ReplayStatus& s) {
        s = ReplayStatus{};
        s.file = rec.file;
        s.frames = rec.frames;
        s.warning = warning;
        s.pauseAt = pauseAt;
    });

    // The replay's own recording (see replay.h): only kept if you take over.
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::string shadow = TimeName(t, "-replay") + ".part";
    if (OpenOutput(shadow)) {
        g_finalName.clear();
        g_isShadow = true;
        g_branchOf.clear();
        WriteHeader(t);
    } else {
        LOG("Replay: can't write its own recording, so it can't be taken over");
    }
    g_mode = Mode::Replaying;
    LOG("Replay started: %s (%u frames, map %s%s)", rec.file.c_str(), rec.frames, rec.map.c_str(),
        rec.loads.empty() ? "" : (", " + std::to_string(rec.loads.size()) + " loading screens").c_str());
    overlay::Toast("Replaying");
}

// Compares the game's state at the start of a frame (`p`) with the recording's checkpoint.
void CompareCheckpoint(const Checkpoint& c, const game::PlayerSnapshot& p) {
    if (!c.present) return;
    if (g_rngDriftFrame < 0 && c.valid && determinism::RandHash() != c.hash) {
        g_rngDriftFrame = int32_t(g_frame);
        LOG("Replay: random numbers differ from frame %u on (the player may still be in sync)", g_frame);
    }
    // Every frame is compared, also after a first difference, so the panel can say how far off
    // things are now and at most. The player (position, velocity) and the camera (yaw, pitch) are
    // told apart: the camera alone can be a unit off after a camera shake drew other random numbers
    // (devlog section 9) while the player is still exactly where the recording was.
    bool body = c.valid == p.valid;
    int32_t viewDiff = 0;
    g_distance = 0.0f;
    if (body && c.valid) {
        float dx = p.position.x - c.pos[0], dy = p.position.y - c.pos[1], dz = p.position.z - c.pos[2];
        g_distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        // Exact comparison on purpose: a deterministic replay matches to the last bit.
        body = p.position.x == c.pos[0] && p.position.y == c.pos[1] && p.position.z == c.pos[2] &&
               p.velocity.x == c.vel[0] && p.velocity.y == c.vel[1] && p.velocity.z == c.vel[2];
        viewDiff = std::max(std::abs(p.view.rotation.yaw - c.yaw), std::abs(p.view.rotation.pitch - c.pitch));
    }
    if (!body) {
        g_maxDistance = std::max(g_maxDistance, g_distance);
        if (g_desyncFrame < 0) {
            g_desyncFrame = int32_t(g_frame);
            LOG("Replay: DESYNC at frame %u: position off by %.3f units (recorded %.3f %.3f %.3f, now %.3f %.3f %.3f)",
                g_frame, g_distance, c.pos[0], c.pos[1], c.pos[2], p.position.x, p.position.y, p.position.z);
        }
    }
    if (viewDiff) {
        g_maxViewDiff = std::max(g_maxViewDiff, viewDiff);
        if (g_viewFrame < 0) {
            g_viewFrame = int32_t(g_frame);
            LOG("Replay: camera differs from frame %u: recorded yaw %d pitch %d, now %d %d", g_frame, c.yaw, c.pitch,
                p.view.rotation.yaw, p.view.rotation.pitch);
        }
    }
}

// Take over at the frame that's starting now (g_frame): from here on the game gets your real
// input, and the replay's own recording carries on as an ordinary recording. Its frames so far
// are what the replay handed over and what this run did, so replaying the new file repeats this
// run exactly. False if there's no file to carry on with (the replay then goes on as before).
bool TakeOverNow(const Recording& rec, bool atEnd) {
    if (!g_file) {
        LOG("Take over: not possible, the replay couldn't write its own recording");
        overlay::Toast("Can't take over (see log)");
        return false;
    }
    uint32_t first = g_frame;
    SYSTEMTIME t;
    GetLocalTime(&t);
    g_finalName = TimeName(t, "-from" + std::to_string(first));
    g_branchOf = rec.file;
    g_isShadow = false;
    // A marker in the text, so you can see where your own input starts.
    fprintf(g_file, "# ---- Taken over%s: frames before %u were replayed from %s, your own input from frame %u on ----\n",
            atEnd ? " at the replay's end" : "", first, rec.file.c_str(), first);
    fprintf(g_file, "branch=%s %u\n", rec.file.c_str(), first);
    if (g_desyncFrame >= 0) {
        LOG("Take over: the replay was out of sync from frame %d; the new recording follows this run, not %s",
            g_desyncFrame, rec.file.c_str());
    }
    ReconcileHeldKeys(rec, "taking over");
    StopFastForward();
    // The writer goes on as it was: the keys, cursor and fps it wrote last are what the replay
    // answered, so from here on only real changes get written.
    g_playing.reset();
    g_replayStarted = false;
    determinism::SetFpsOverride(0.0f);  // from the next frame the fps follows the cap again (the replayed binds set it)
    g_mode = Mode::Recording;           // the determinism settings stay forced: it's a recording now
    SetLastFile(g_finalName, FinalPath());
    g_frameRunning = true;
    WriteCheckpoint(game::ReadPlayer());  // the first frame of your own input
    g_framesSoFar = first + 1;
    SetStatus([&](ReplayStatus& s) {
        s.frame = first;
        s.takeOverFrame = int32_t(first);
        s.finished = false;
    });
    LOG("Taken over at frame %u%s: recording %s", first, atEnd ? " (the replay's end)" : "", g_finalName.c_str());
    char toast[96];
    snprintf(toast, sizeof(toast), "Taken over at frame %u: recording", first);
    overlay::Toast(toast);
    return true;
}

void OnFrameReplaying() {
    if (!g_playing) return;
    std::shared_ptr<const Recording> keep = g_playing;  // TakeOverNow and FinishReplay let go of g_playing
    const Recording& rec = *keep;
    if (g_replayInLoad) return;  // a loading screen's frames aren't part of the recording
    // Measured: in a fast-forwarded replay, the choice that ends the mission in Samuel's
    // conversation never happened, with the player in sync. The likely reason: a conversation
    // waits for each voice line to finish, and sound plays in real time, not by game frames, so
    // fast-forwarded the choices come up later and the recorded click arrives before them. The
    // mission stats screen is a Flash menu that animates in real time too. So during both the
    // replay runs at normal speed.
    bool realTime = game::PlayerInConversation() || game::IsMissionStatsOpen();
    if (realTime && timectl::FastForward()) {
        timectl::SetFastForward(false);
        g_fastForwardHeld = true;
        LOG("Replay: normal speed during a conversation or the mission stats screen");
    } else if (!realTime && g_fastForwardHeld) {
        g_fastForwardHeld = false;
        if (g_pauseAt >= 0) timectl::SetFastForward(true);
    }
    // The frame about to start. Right after a loading screen g_frame already is that frame
    // (WriterLoadStart moved it on), and no frame is running.
    uint32_t next = g_frameRunning ? g_frame + 1 : g_frame;
    // The recording loads a map before this frame, but the game hasn't started loading: give it
    // a few frames (nothing is handed over meanwhile), then it's out of sync.
    if (g_replayStarted && g_loadIndex < rec.loads.size() && rec.loads[g_loadIndex].frame == next) {
        g_waitingForLoad = true;
        if (++g_loadWaitFrames <= kLoadWaitFrames) return;
        LOG("Replay: the recording has a loading screen before frame %u, the game didn't load within %u frames", next,
            kLoadWaitFrames);
        FinishReplay(("the recording loads " + rec.loads[g_loadIndex].map + " at frame " + std::to_string(next) +
                      ", the game didn't")
                         .c_str());
        return;
    }
    if (g_frameRunning) {
        FlushFrame();  // the replay's own recording: what the frame that just ended got
        ++g_frame;
    }
    g_replayStarted = true;
    // A take over asked for during a loading screen waits for this, the first frame after it.
    bool takeOverAsked = g_takeOverRequested.exchange(false);
    bool atEnd = g_frame >= rec.frames;
    if (takeOverAsked || (atEnd && g_takeOverAtEnd.load() == 1)) {
        if (TakeOverNow(rec, atEnd && !takeOverAsked)) return;
    }
    if (atEnd) {
        FinishReplay("finished");
        return;
    }
    game::PlayerSnapshot p = game::ReadPlayer();
    CompareCheckpoint(rec.checks[g_frame], p);
    g_frameRunning = true;
    if (g_file) {
        WriteCheckpoint(p);
        MaybeFlushToDisk();
    }
    // Bring the keyboard and cursor answers up to this frame.
    while (g_keyIndex < rec.keys.size() && rec.keys[g_keyIndex].first <= g_frame) {
        std::memset(g_replayKeys, 0, sizeof(g_replayKeys));
        for (const auto& [vk, state] : rec.keys[g_keyIndex].second) {
            if (vk >= 0 && vk < 256) g_replayKeys[vk] = state;
        }
        ++g_keyIndex;
    }
    while (g_cursorIndex < rec.cursor.size() && rec.cursor[g_cursorIndex].first <= g_frame) {
        g_replayCursor = rec.cursor[g_cursorIndex].second;
        g_haveCursor = true;
        ++g_cursorIndex;
    }
    // The fixed step's fps for the *next* frame: the engine picks it before this hook runs.
    determinism::SetFpsOverride(FpsAt(rec, g_frame + 1));
    uint32_t frame = g_frame;
    SetStatus([&](ReplayStatus& s) {
        s.frame = frame;
        s.rngDriftFrame = g_rngDriftFrame;
        s.desyncFrame = g_desyncFrame;
        s.desyncDistance = g_distance;
        s.maxDistance = g_maxDistance;
        s.viewFrame = g_viewFrame;
        s.maxViewDiff = g_maxViewDiff;
    });
    if (g_pauseAt >= 0 && g_frame >= uint32_t(g_pauseAt)) ReachedPauseAt();
}

// A loading screen starts during a replay. Where the recording has one before the next frame, the
// replay goes on through it (and gets past "press any key" by itself, see OnClientTick).
// Anywhere else the replay is out of sync, and ends.
void ReplayLoadStart() {
    std::shared_ptr<const Recording> rec = g_playing;
    uint32_t next = g_frameRunning ? g_frame + 1 : g_frame;
    if (rec && g_replayStarted && next >= rec->frames) {  // the recording was stopped on this loading screen
        FinishReplay("finished");
        return;
    }
    // A map change waits for the next map to finish loading in the background, and that takes as
    // long as the disk takes, so the loading screen can start a few frames off from the
    // recording's: later (OnFrameReplaying waits for it), or earlier, which is fine too if the
    // recording's next loading screen is at most kLoadWaitFrames frames ahead.
    uint32_t early = 0;
    if (rec && g_replayStarted && g_loadIndex < rec->loads.size() && rec->loads[g_loadIndex].frame > next &&
        rec->loads[g_loadIndex].frame - next <= kLoadWaitFrames) {
        early = rec->loads[g_loadIndex].frame - next;
    }
    if (!rec || !g_replayStarted || g_loadIndex >= rec->loads.size() || (rec->loads[g_loadIndex].frame != next && !early)) {
        FinishReplay("a loading screen started where the recording has none");
        return;
    }
    const LoadMark& mark = rec->loads[g_loadIndex];
    if (g_loadWaitFrames) LOG("Replay: the loading screen came %u frames later than in the recording", g_loadWaitFrames);
    g_waitingForLoad = false;
    g_loadWaitFrames = 0;
    WriterLoadStart();
    if (early) {
        // The frames the game skipped: their key presses and releases still reach it now, so the
        // keys are down or up after the load as in the recording. Mouse movement and repeats are
        // dropped. The replay's own file skips those frame numbers, so it stays aligned.
        g_skippedKeyEvents.clear();
        for (uint32_t f = next; f < mark.frame; ++f) {
            for (const Event& e : rec->events[f]) {
                if (e.kind == 'K' && (e.event == 0 || e.event == 1)) g_skippedKeyEvents.push_back(e);
            }
        }
        g_frame = mark.frame;
        LOG("Replay: the loading screen came %u frames earlier than in the recording; skipped them (their %zu key "
            "events go in at the loading screen's first input)", early, g_skippedKeyEvents.size());
        next = mark.frame;
    }
    g_replayInLoad = true;
    g_loadInputOpen = false;
    g_loadRealStart = timectl::RealSeconds();
    g_lastLoadKeyFrame = determinism::FrameCounter();
    g_loadKeyDown = false;
    LOG("Replay: loading screen before frame %u (the recording goes on in %s); the replay presses %s to get past it",
        next, mark.map.c_str(), mark.key >= 0 ? game::NameText(mark.key).c_str() : "nothing (no key known)");
    std::string map = mark.map;
    SetStatus([&](ReplayStatus& s) {
        s.loading = true;
        s.loadingMap = map;
    });
}

// The loading screen is gone: the replay's own file gets its load line, and the next frame is
// the recording's first one after the load. A different map is a warning; the checkpoints tell
// whether it matters.
void ReplayLoadEnd() {
    std::shared_ptr<const Recording> rec = g_playing;
    g_replayInLoad = false;
    if (!rec || g_loadIndex >= rec->loads.size()) return;
    const LoadMark& mark = rec->loads[g_loadIndex++];
    WriterLoadEnd(mark.key >= 0 ? game::NameText(mark.key) : std::string());
    std::string map = game::LevelName();
    std::string warning;
    if (!mark.map.empty() && Lower(mark.map) != Lower(map)) {
        warning = "after the loading screen before frame " + std::to_string(g_frame) + " the recording was in " +
                  mark.map + ", this is " + map;
        LOG("Replay warning: %s", warning.c_str());
    }
    uint32_t calls = 0, hash = 0;
    if (mark.hasRng && determinism::LastLoadRng(calls, hash) && (calls != mark.rngCalls || hash != mark.rngHash)) {
        LOG("Replay: this load's random numbers differ from the recording's (%u calls %08X, recorded %u %08X)", calls,
            hash, mark.rngCalls, mark.rngHash);
    }
    LOG("Replay: past the loading screen in %s, on at frame %u (%.1f s of loading)", map.c_str(), g_frame,
        timectl::RealSeconds() - g_loadRealStart);
    SetStatus([&](ReplayStatus& s) {
        s.loading = false;
        if (!warning.empty()) s.warning = warning;
    });
}

// Arms a replay of `rec` for the next load (hotkey thread). `pauseAt`: fast-forward to that
// frame and pause there (-1 = play at normal speed). False if something else is going on.
bool ArmReplay(const std::shared_ptr<Recording>& rec, int32_t pauseAt) {
    {
        std::lock_guard lock(g_pendingLock);
        g_pending = rec;
    }
    {
        std::lock_guard lock(g_pathsLock);
        g_replayPath = rec->path;
    }
    g_pendingPauseAt = pauseAt;
    Mode expected = Mode::Idle;
    if (!g_mode.compare_exchange_strong(expected, Mode::ArmedReplay)) {  // something else started
        g_pendingPauseAt = -1;
        return false;
    }
    determinism::SetForcedForInputs(true);
    // Random numbers are handed out the way they were when it was recorded.
    determinism::SetRandMode(rec->randMode);
    if (rec->randMode < 3) {
        LOG("Replay: an older recording, random numbers handed out as then (%s)",
            rec->randMode == 2   ? "a sequence per rand() call site; appSRand shared, rendering may lag a frame"
            : rec->randMode == 1 ? "faces apart, everyone else shares one sequence"
                                 : "one sequence for everyone");
    }
    // The load runs at the recording's fps too, like it did when it was recorded.
    determinism::SetFpsOverride(rec->fps > 0.0f ? rec->fps : 0.0f);
    g_stopRequested = false;
    SetStatus([&](ReplayStatus& s) {
        s = ReplayStatus{};
        s.file = rec->file;
        s.frames = rec->frames;
        s.pauseAt = pauseAt;
    });
    LOG("Replay armed: %s (%u frames, map %s%s), waiting for a load", rec->file.c_str(), rec->frames,
        rec->map.c_str(), pauseAt >= 0 ? (", pause at frame " + std::to_string(pauseAt)).c_str() : "");
    return true;
}

// Asks the game thread to make the game load save slot `slot` (13 = the quicksave). The game's
// bindings go in two steps: your key (from your profile) runs the command "GBA_QuickLoad", and
// that is itself the name of a binding whose command is "Dis_Load 13". The input code looks a key
// event's name up in that same list, so an event *named* GBA_QuickLoad runs "Dis_Load 13"
// directly, whichever key you use for it. For another slot, OnClientTick points that binding at
// "Dis_Load <slot>" for the moment it sends the event. False if the name doesn't exist.
std::atomic<int32_t> g_loadSlot{13};
bool SendLoad(int32_t slot) {
    int32_t name = game::FindName("GBA_QuickLoad");
    if (name < 0) {
        LOG("Load: the game has no GBA_QuickLoad binding name");
        return false;
    }
    g_loadSlot = slot;
    g_quickloadKey = name;
    LOG("Load: sending GBA_QuickLoad for slot %d (%s)", slot, savefiles::SlotFile(slot).c_str());
    return true;
}

// Gets the recording's save ready to load from its slot. Returns why loading the slot now
// wouldn't give the recording's start, or "" if it would (or it can't tell: older recordings have
// no save line and start from the quicksave).
// If the slot holds another save now (overwritten, or someone else's recording), the copy kept
// next to the recording is served to the game for this one load instead (savefiles::Serve): the
// game reads it through Steam, from memory, and the slot's file is never touched. The served copy
// ends at the load's end, or when the armed replay is cancelled (Tick). Hotkey thread.
std::string PrepareSave(const Recording& rec) {
    savefiles::StopServing("another replay");
    if (rec.fromTransition) return "it starts at a map transition, not a save";
    if (!rec.saveHash) return {};
    std::vector<uint8_t> bytes;
    bool readable = savefiles::ReadSlot(rec.saveSlot, bytes);
    if (readable && savefiles::Hash(bytes) == rec.saveHash) return {};
    std::string why = rec.saveFile + (readable ? " has changed since the recording" : " can't be read");
    std::string copyName = SaveCopyName(rec.saveFile, rec.saveHash);
    std::wstring copy = rec.path.substr(0, rec.path.find_last_of(L'\\') + 1) + Widen(copyName);
    if (!savefiles::ReadOwnFile(copy, bytes)) return why + ", and its copy " + copyName + " isn't next to it";
    if (savefiles::Hash(bytes) != rec.saveHash) return why + ", and its copy " + copyName + " doesn't match";
    if (!savefiles::Serve(rec.saveSlot, std::move(bytes), copyName)) {
        return why + " (its copy is there, but the Steam save hooks aren't installed)";
    }
    LOG("Replay: %s, loading the recording's copy instead", why.c_str());
    return {};
}

// Records from the start of the current mission: arms a recording and loads the mission's
// start save (slot 2 + mission). Hotkey thread.
std::atomic<bool> g_missionStartRequested{false};
void TickMissionStart() {
    if (!g_missionStartRequested.exchange(false)) return;
    int32_t mission = game::CurrentMission();
    const char* name = game::MissionName(mission);
    std::vector<uint8_t> bytes;
    if (!name) {
        overlay::Toast("Not in a mission: load one first");
    } else if (g_mode != Mode::Idle) {
        overlay::Toast("Stop the recording or replay first");
    } else if (!savefiles::ReadSlot(2 + mission, bytes)) {
        overlay::Toast((std::string("No mission start save for ") + name).c_str());
    } else {
        ToggleRecord();
        if (g_mode == Mode::ArmedRecord && SendLoad(2 + mission)) {
            if (timectl::IsPaused()) timectl::TogglePause();  // the game thread sends the load
            overlay::Toast((std::string("Recording from the start of ") + name).c_str());
        }
    }
}

// The rewind's steps on the hotkey thread (see Rewind()).
void TickRewind() {
    if (g_rewindRequested.exchange(false) && !g_rewindWaiting) {
        std::wstring file;
        int64_t from = -1;
        switch (g_mode.load()) {
            case Mode::Recording:
                file = LastPath();
                g_stopRequested = true;
                break;
            case Mode::Replaying: {
                ReplayStatus s = Status();
                file = ReplayPath();
                from = s.frame;
                g_stopRequested = true;
                break;
            }
            case Mode::Idle: file = LastPath(); break;
            default:
                overlay::Toast("Rewind: cancel the armed recording or replay first");
                return;
        }
        if (file.empty()) {
            overlay::Toast("Nothing to rewind yet: record something first");
            return;
        }
        g_rewindPath = file;
        g_rewindFrom = from;
        g_rewindWaiting = true;
        g_rewindAskedAt = timectl::RealSeconds();
        // The game thread has to run frames to stop the recording and to load the save.
        if (timectl::IsPaused()) timectl::TogglePause();
    }
    // The game fades out before a quickload's loading screen; that part is fast-forwarded too
    // (OnLoadStart ends it). If no load comes, it ends after 10 s, so live play isn't sped up.
    if (g_rewindLoadDeadline > 0.0) {
        if (g_mode != Mode::ArmedReplay || !timectl::FastForward()) {
            g_rewindLoadDeadline = 0.0;  // the load started (OnLoadStart), or the replay was cancelled
        } else if (timectl::RealSeconds() > g_rewindLoadDeadline) {
            LOG("Rewind: no loading screen within 10 s, fast-forward off");
            timectl::SetFastForward(false);
            g_rewindLoadDeadline = 0.0;
        }
    }
    if (!g_rewindWaiting) return;
    if (g_mode != Mode::Idle) {  // the game thread hasn't stopped the recording or replay yet
        if (timectl::RealSeconds() - g_rewindAskedAt > 5.0) {
            g_rewindWaiting = false;
            LOG("Rewind: the recording or replay didn't stop, giving up");
            overlay::Toast("Rewind didn't work (see log)");
        }
        return;
    }
    g_rewindWaiting = false;
    std::string error;
    std::shared_ptr<Recording> rec = LoadRecording(g_rewindPath, error);
    if (!rec) {
        LOG("Rewind: %s", error.c_str());
        overlay::Toast(("Can't rewind: " + error).c_str());
        return;
    }
    uint32_t from = g_rewindFrom >= 0 ? std::min(uint32_t(g_rewindFrom), rec->frames - 1) : rec->frames - 1;
    uint32_t target = FramesBack(*rec, from, g_rewindSeconds);
    if (!ArmReplay(rec, int32_t(target))) return;
    LOG("Rewind: %s, from frame %u back %.2f s to frame %u", rec->file.c_str(), from, g_rewindSeconds.load(), target);
    char toast[160];
    // The save it starts from (older recordings: the quicksave).
    if (std::string problem = PrepareSave(*rec); !problem.empty()) {
        LOG("Rewind: not loading: %s", problem.c_str());
        snprintf(toast, sizeof(toast), "Rewind to frame %u armed, load its save yourself: %s", target, problem.c_str());
    } else if (SendLoad(rec->saveSlot >= 0 ? rec->saveSlot : 13)) {
        timectl::SetFastForward(true);
        g_rewindLoadDeadline = timectl::RealSeconds() + 10.0;
        snprintf(toast, sizeof(toast), "Rewinding to frame %u", target);
    } else {
        savefiles::StopServing("the load wasn't sent");
        snprintf(toast, sizeof(toast), "Rewind to frame %u armed: load the save (loading failed, see log)", target);
    }
    overlay::Toast(toast);
}

}  // namespace

// =====================================================================================
// Public functions
// =====================================================================================

Mode GetMode() { return g_mode; }
bool Busy() { return g_mode != Mode::Idle; }

void ToggleRecord() {
    Mode expected = Mode::Idle;
    if (g_mode.compare_exchange_strong(expected, Mode::ArmedRecord)) {
        // Lock the conditions right away, so the load itself already runs under them.
        determinism::SetForcedForInputs(true);
        determinism::SetRandMode(3);
        g_stopRequested = false;
        LOG("Recording armed: waiting for a load");
        overlay::Toast("Recording armed: load a save");
    } else if (expected == Mode::ArmedRecord || expected == Mode::Recording) {
        g_stopRequested = true;
    }
}

void ToggleReplay() { g_replayRequested = true; }
void RecordFromMissionStart() { g_missionStartRequested = true; }

std::string StartSaveOf(const std::string& file) {
    // The panel asks every frame: read each file's header once.
    std::wstring path;
    {
        std::lock_guard listLock(g_listLock);
        path = g_listDir + L"\\" + Widen(file);
    }
    static std::mutex lock;
    static std::unordered_map<std::wstring, std::string> known;
    std::lock_guard guard(lock);
    if (auto found = known.find(path); found != known.end()) return found->second;
    std::string result;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"r") || !f) return result;
    char line[256];
    for (int i = 0; i < 30 && fgets(line, sizeof(line), f); ++i) {  // the header is at the top
        if (std::strncmp(line, "save=", 5) != 0) continue;
        char saveFile[64] = {};
        int slot = -1;
        if (std::strncmp(line, "save=none", 9) == 0) {
            result = "none";
        } else if (sscanf_s(line + 5, "%d %63s", &slot, saveFile, unsigned(sizeof(saveFile))) == 2) {
            result = saveFile;
        }
        break;
    }
    fclose(f);
    known[path] = result;
    return result;
}

void Stop() {
    if (g_mode != Mode::Idle) g_stopRequested = true;
}

void TakeOver() {
    if (g_mode != Mode::Replaying) {
        overlay::Toast("No replay to take over");
        return;
    }
    g_takeOverRequested = true;
    overlay::Toast("Taking over at the next frame");
}

void Rewind() { g_rewindRequested = true; }
float RewindSeconds() { return g_rewindSeconds; }
void SetRewindSeconds(float seconds) {
    g_rewindSeconds = std::clamp(seconds, 0.0f, 3600.0f);
    settings::SetFloat(L"Replay", L"RewindSeconds", g_rewindSeconds);
}
bool PauseAtOn() { return g_pauseAtOn; }
void SetPauseAtOn(bool on) { g_pauseAtOn = on; }
int32_t PauseAtFrame() { return g_pauseAtFrame; }
void SetPauseAtFrame(int32_t frame) { g_pauseAtFrame = std::max(frame, 0); }

uint32_t FramesIn(const std::string& file) {
    // The panel asks every frame, so known lengths are kept. A finished recording ends with
    // "end=<frames>" and a "# stopped" line; read just the file's last bytes.
    std::wstring path;
    {
        std::lock_guard listLock(g_listLock);
        path = g_listDir + L"\\" + Widen(file);
    }
    static std::mutex lock;
    static std::unordered_map<std::wstring, uint32_t> known;
    std::lock_guard guard(lock);
    if (auto found = known.find(path); found != known.end()) return found->second;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") || !f) return 0;
    char tail[513] = {};
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, std::max(0L, size - 512), SEEK_SET);
    size_t got = fread(tail, 1, 512, f);
    fclose(f);
    tail[got] = 0;
    uint32_t frames = 0;
    for (const char* p = tail; (p = std::strstr(p, "end=")) != nullptr; p += 4) {
        frames = uint32_t(std::strtoul(p + 4, nullptr, 10));  // the last one counts
    }
    if (frames) known[path] = frames;  // a file without its end line may still be written
    return frames;
}

bool TakeOverPending() { return g_takeOverRequested && g_mode == Mode::Replaying; }
bool TakeOverAtEnd() { return g_takeOverAtEnd.load() == 1; }
void ToggleTakeOverAtEnd() {
    int on = g_takeOverAtEnd.load() == 1 ? 0 : 1;
    g_takeOverAtEnd = on;
    settings::SetBool(L"Replay", L"TakeOverAtEnd", on == 1);
}
bool ThroughLoads() { return g_throughLoads.load() != 0; }  // on until the setting says otherwise
void ToggleThroughLoads() {
    int on = ThroughLoads() ? 0 : 1;
    g_throughLoads = on;
    settings::SetBool(L"Replay", L"ThroughLoads", on == 1);
}

std::string LastFile() {
    std::lock_guard lock(g_pathsLock);
    return g_lastFile;
}
uint32_t RecordedFrames() { return g_framesSoFar; }

std::vector<std::string> Recordings(bool rescan) {
    if (rescan) ScanRecordings();
    std::lock_guard lock(g_listLock);
    return g_list;
}
std::wstring RecordingsFolder() {
    std::lock_guard lock(g_listLock);
    return g_listDir;
}
int SelectedRecording() {
    std::lock_guard lock(g_listLock);
    return g_selected;
}
void SelectRecording(int index) {
    std::lock_guard lock(g_listLock);
    if (index >= 0 && index < int(g_list.size())) g_selected = index;
}

ReplayStatus Status() {
    std::lock_guard lock(g_statusLock);
    return g_status;
}

void MoveOldFiles() {
    // Recordings made before the mission folders sit directly in replays\. Each goes to the folder
    // of its map= line (and mission= line, which older files don't have; then the map decides,
    // and hub maps go to "Other").
    std::wstring root = paths::DataFile(L"replays");
    WIN32_FIND_DATAW found;
    HANDLE search = FindFirstFileW((root + L"\\*.tasinputs").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return;
    int moved = 0;
    do {
        std::wstring from = root + L"\\" + found.cFileName;
        std::string map;
        int32_t mission = -1;
        FILE* f = nullptr;
        if (_wfopen_s(&f, from.c_str(), L"r") || !f) continue;
        char line[256];
        for (int i = 0; i < 20 && fgets(line, sizeof(line), f); ++i) {  // the header is at the top
            line[strcspn(line, "\r\n")] = 0;
            if (std::strncmp(line, "map=", 4) == 0) map = line + 4;
            if (std::strncmp(line, "mission=", 8) == 0) mission = int32_t(std::strtol(line + 8, nullptr, 10));
        }
        fclose(f);
        if (map.empty()) continue;
        if (mission < 0) mission = game::MissionOfMap(map);
        std::wstring dir = paths::RecordingsDir(mission, map);
        if (paths::EnsureDir(dir) && MoveFileW(from.c_str(), (dir + L"\\" + found.cFileName).c_str())) ++moved;
    } while (FindNextFileW(search, &found));
    FindClose(search);
    if (moved) LOG("Moved %d recordings into mission and map folders", moved);
}

void Tick() {
    if (g_takeOverAtEnd.load() < 0) {  // first call: the settings' starting values
        g_rewindSeconds = std::clamp(settings::GetFloat(L"Replay", L"RewindSeconds", 2.0f), 0.0f, 3600.0f);
        int on = settings::GetBool(L"Replay", L"TakeOverAtEnd", false) ? 1 : 0;
        int unread = -1;
        g_takeOverAtEnd.compare_exchange_strong(unread, on);
    }
    if (g_throughLoads.load() < 0) {
        int on = settings::GetBool(L"Replay", L"ThroughLoads", true) ? 1 : 0;
        int unread = -1;
        g_throughLoads.compare_exchange_strong(unread, on);
    }
    TickRewind();
    TickMissionStart();
    // A served save copy is only for the armed replay's own load (PrepareSave; OnLoadEnd ends it).
    if (g_mode != Mode::ArmedReplay && savefiles::ServedSlot() >= 0) {
        savefiles::StopServing("the replay isn't waiting for its load any more");
    }
    // A new map or mission: the list shows that folder's recordings.
    static std::wstring listedDir;
    if (std::wstring dir = CurrentDir(); dir != listedDir) {
        listedDir = dir;
        ScanRecordings();
    }
    if (!g_replayRequested.exchange(false)) return;
    Mode mode = g_mode;
    if (mode == Mode::ArmedReplay) {
        // Cancel, unless the game thread started the replay a moment ago.
        Mode expected = Mode::ArmedReplay;
        if (g_mode.compare_exchange_strong(expected, Mode::Idle)) {
            {
                std::lock_guard lock(g_pendingLock);
                g_pending.reset();
            }
            g_pendingPauseAt = -1;
            timectl::SetFastForward(false);  // a rewind's fast-forward up to its load
            determinism::SetFpsOverride(0.0f);
            determinism::SetForcedForInputs(false);
            LOG("Replay cancelled");
            overlay::Toast("Replay cancelled");
        }
        return;
    }
    if (mode == Mode::Replaying) {
        g_stopRequested = true;
        return;
    }
    if (mode != Mode::Idle) return;  // recording: finish that first

    std::wstring file;
    {
        ScanRecordings();
        std::lock_guard lock(g_listLock);
        if (g_selected >= 0 && g_selected < int(g_list.size())) file = g_listDir + L"\\" + Widen(g_list[g_selected]);
    }
    if (file.empty()) {
        overlay::Toast("No recordings for this map yet");
        return;
    }
    std::string error;
    std::shared_ptr<Recording> rec = LoadRecording(file, error);
    if (!rec) {
        LOG("Replay: %s", error.c_str());
        overlay::Toast(("Can't replay: " + error).c_str());
        return;
    }
    if (!ArmReplay(rec, g_pauseAtOn ? g_pauseAtFrame.load() : -1)) return;
    // A recording that knows its save loads it by itself, if the slot still holds that save.
    if (rec->saveSlot >= 0 || rec->fromTransition) {
        std::string problem = PrepareSave(*rec);
        if (problem.empty() && SendLoad(rec->saveSlot)) {
            if (timectl::IsPaused()) timectl::TogglePause();  // the game thread sends the load
            bool copy = savefiles::ServedSlot() >= 0;
            overlay::Toast(("Replay: loading " + rec->saveFile + (copy ? " (the recording's copy)" : "")).c_str());
            return;
        }
        savefiles::StopServing("the load wasn't sent");
        LOG("Replay: not loading by itself: %s", problem.c_str());
        overlay::Toast(("Replay armed, load its save yourself: " + problem).c_str());
        return;
    }
    overlay::Toast("Replay armed: load the save it was recorded from");
}

void OnLoadStart() {
    // The save this load reads, for a recording or replay that starts when it ends.
    if (g_mode == Mode::ArmedRecord || g_mode == Mode::ArmedReplay) NoteLoadStart();
    // A recording goes on through loading screens ([Replay] ThroughLoads), or ends where the load
    // begins. A replay goes through the loading screens its recording has.
    if (g_mode == Mode::Recording) {
        if (ThroughLoads()) {
            WriterLoadStart();
            LOG("Recording goes on through the loading screen (frame %u will be the first after it)", g_frame);
        } else {
            FlushFrame();
            FinishRecording("a loading screen started");
        }
    } else if (g_mode == Mode::Replaying) {
        ReplayLoadStart();
    } else if (g_mode == Mode::ArmedReplay && timectl::FastForward()) {
        timectl::SetFastForward(false);  // a rewind's quickload got here; the replay fast-forwards again
    }
}

void OnLoadEnd() {
    savefiles::StopServing("the load is done");  // the game has read the save by now
    if (g_stopRequested) return;                 // OnFrame handles it
    if (g_mode == Mode::Recording && g_inLoad) {
        WriterLoadEnd(g_loadKey);
        LOG("Recording: past the loading screen in %s, on at frame %u (key %s)", game::LevelName().c_str(), g_frame,
            g_loadKey.empty() ? "unknown" : g_loadKey.c_str());
    } else if (g_mode == Mode::Replaying && g_replayInLoad) {
        ReplayLoadEnd();
    } else if (g_mode == Mode::ArmedRecord) {
        StartRecording();
    } else if (g_mode == Mode::ArmedReplay) {
        Mode expected = Mode::ArmedReplay;
        if (g_mode.compare_exchange_strong(expected, Mode::Replaying)) StartReplay();
    }
}

void OnFrame() {
    if (g_stopRequested.exchange(false)) {
        switch (g_mode.load()) {
            case Mode::Recording:
                FlushFrame();
                FinishRecording("stopped");
                break;
            case Mode::ArmedRecord:
                g_mode = Mode::Idle;
                determinism::SetForcedForInputs(false);
                LOG("Recording cancelled");
                overlay::Toast("Recording cancelled");
                break;
            case Mode::Replaying: FinishReplay("stopped"); break;
            default: break;
        }
    }
    switch (g_mode.load()) {
        case Mode::Recording: OnFrameRecording(); break;
        // A take over switches to recording in there, and handles that frame completely.
        case Mode::Replaying: OnFrameReplaying(); break;
        default: break;
    }
}

void OnClientTick() {
    // Held-key fixes from a replay that ended or was taken over. After a take over they're the
    // first events of the recording's frame, so replaying it hands them over at this same spot.
    if (!g_inputQueue.empty()) {
        for (const Event& e : g_inputQueue) {
            input::Inject(e);
            NoteInjected(e);
        }
        g_inputQueue.clear();
    }
    // A load (rewind, replay, mission start): a Pressed and a Released of GBA_QuickLoad (see
    // SendLoad). The binding runs its command while the Pressed is handled, so for another slot it
    // points at "Dis_Load <slot>" just for that and is put back right after: the change lives only
    // in memory, and only for this moment.
    // It's only for an armed recording or replay: one cancelled meanwhile doesn't load anything.
    // While the Esc menu is open the menu takes every key event, so the load waits for it to close
    // (the panel's buttons are clickable in that menu).
    static bool waitingForMenu = false;
    Mode mode = g_mode;
    if (g_quickloadKey >= 0 && mode != Mode::ArmedRecord && mode != Mode::ArmedReplay) {
        g_quickloadKey = -1;
        waitingForMenu = false;
        LOG("Load: not sent, nothing is armed any more");
    } else if (g_quickloadKey >= 0 && game::IsPauseMenuOpen()) {
        if (!waitingForMenu) {
            waitingForMenu = true;
            LOG("Load: waiting for the Esc menu to close");
            overlay::Toast("Close the menu: then the save loads");
        }
    } else if (int32_t key = g_quickloadKey.exchange(-1); key >= 0) {
        waitingForMenu = false;
        LOG("Load: GBA_QuickLoad sent (slot %d)", g_loadSlot.load());
        int32_t slot = g_loadSlot;
        std::wstring previous;
        bool rebound = slot != 13 &&
                       game::SetBindingCommand("GBA_QuickLoad", L"Dis_Load " + std::to_wstring(slot), &previous);
        if (slot == 13 || rebound) {
            input::Inject(Event{'K', 0, key, 0, 0, 1.0f, 0.0f, 0.0f, 0, 0});
            input::Inject(Event{'K', 0, key, 0, 1, 1.0f, 0.0f, 0.0f, 0, 0});
        } else {
            LOG("Load: couldn't point GBA_QuickLoad at slot %d", slot);
            overlay::Toast("Couldn't load the save (see log)");
        }
        if (rebound) {
            game::SetBindingCommand("GBA_QuickLoad", previous, nullptr);
            LOG("Load: sent \"Dis_Load %d\"; GBA_QuickLoad is back to \"%ls\"", slot, previous.c_str());
        }
    }
    if (g_mode != Mode::Replaying || !g_playing || !g_replayStarted) return;
    if (g_replayInLoad) {
        // The loading screen waits for "press any key", and your keys don't reach the game during
        // a replay: press the key the recording used (a Pressed and a Released), every few frames
        // until the loading screen is gone. Not right away: the old map may still be on screen.
        // If the recording still held it after the load, each try lets go of the previous press
        // first and ends with the key down; the recording's own Released comes later.
        const LoadMark& mark = g_playing->loads[g_loadIndex];
        for (const Event& e : g_skippedKeyEvents) {  // see ReplayLoadStart: a loading screen that came early
            if (e.event == 0) g_heldKeys.insert({e.name, e.nameNumber});
            if (e.event == 1) g_heldKeys.erase({e.name, e.nameNumber});
            input::Inject(e);
        }
        g_skippedKeyEvents.clear();
        uint32_t now = determinism::FrameCounter();
        if (mark.key >= 0 && now - g_lastLoadKeyFrame >= kLoadKeyEveryFrames) {
            g_lastLoadKeyFrame = now;
            Event press{'K', 0, mark.key, 0, 0, 1.0f, 0.0f, 0.0f, 0, 0};
            Event release{'K', 0, mark.key, 0, 1, 1.0f, 0.0f, 0.0f, 0, 0};
            if (g_loadKeyDown) input::Inject(release);
            input::Inject(press);
            if (mark.keyHeld) {
                g_loadKeyDown = true;
                g_heldKeys.insert({mark.key, 0});  // for the held-key check when the replay ends
            } else {
                input::Inject(release);
            }
        }
        if (!g_loadInputOpen && timectl::RealSeconds() - g_loadRealStart > kLoadInputAfterSeconds) {
            g_loadInputOpen = true;
            LOG("Replay: still on the loading screen after %.0f s; your own keys go through now", kLoadInputAfterSeconds);
            overlay::Toast("The loading screen didn't take the replay's key: press a key");
        }
        return;
    }
    if (g_waitingForLoad) return;  // the recording loads a map here: nothing more to hand over
    if (g_frame >= g_playing->events.size()) return;
    for (const Event& e : g_playing->events[g_frame]) {
        if (e.kind == 'K') {
            if (e.event == 0) g_heldKeys.insert({e.name, e.nameNumber});
            if (e.event == 1) g_heldKeys.erase({e.name, e.nameNumber});
        }
        input::Inject(e);
        NoteInjected(e);
    }
}

bool HandleRealEvent(const Event& event) {
    if (event.kind == 'K' && !g_syntheticPresses.empty() && DropDuplicatePress(event)) return false;
    Mode mode = g_mode;
    if (mode == Mode::Idle) return true;
    // While replaying, only the recording speaks: every real event is kept from the game
    // (TAShonored's own hotkeys still work, they don't go through the game's input). Except on a
    // loading screen the replay can't get past by itself (see OnClientTick).
    if (mode == Mode::Replaying) return g_replayInLoad && g_loadInputOpen;
    // Input during a load always goes through: with bAlwaysAutoStart=false (the default), the
    // loading screen waits for "press any key" before the level starts, and blocking that key
    // would hang the game. Frame 0 is after that key press, so it isn't part of a recording.
    if (event.kind == 'K' && IsOurKey(event.name)) return false;
    if (mode == Mode::Recording && g_frameRunning) g_events.push_back(event);
    // A loading screen in the middle of a recording: the key you get past it with is noted (a
    // replay presses the same one), but not recorded: the loading screen's frames aren't.
    if (mode == Mode::Recording && g_inLoad && g_loadKey.empty() && event.kind == 'K' && event.event == 0 &&
        !event.gamepad && !event.controller) {
        g_loadKey = game::NameText(event.name);
    }
    return true;
}

// The game's direct reads, noted for the open file (a recording, or a replay's own recording).
void NoteKeyRead(int virtualKey, short result) {
    if (!g_file || !g_frameRunning || virtualKey < 0 || virtualKey > 255 || g_keyRead[virtualKey]) return;
    g_keyRead[virtualKey] = true;
    g_keys[virtualKey] = result;
}

void NoteCursorRead(long x, long y) {
    if (!g_file || !g_frameRunning || g_cursorRead) return;
    g_cursorRead = true;
    g_cursor = {x, y};
}

bool ReplayKeyRead(int virtualKey, short& result) {
    if (g_mode != Mode::Replaying || !g_replayStarted || virtualKey < 0 || virtualKey > 255) return false;
    result = g_replayKeys[virtualKey];
    return true;
}

bool ReplayCursorRead(long& x, long& y) {
    if (g_mode != Mode::Replaying || !g_replayStarted || !g_haveCursor) return false;
    x = g_replayCursor.x;
    y = g_replayCursor.y;
    return true;
}

void Shutdown() { Stop(); }

void FinishAfterUnhook() {
    // The hooks are off, so the game thread doesn't touch any of this any more.
    if (g_file) {
        if (g_isShadow) {
            CloseOutput(false, "TAShonored unloaded");  // a replay that wasn't taken over
        } else {
            FlushFrame();
            FinishRecording("TAShonored unloaded");
        }
    }
    g_playing.reset();
    g_mode = Mode::Idle;
    determinism::SetFpsOverride(0.0f);
    determinism::SetForcedForInputs(false);
}

}  // namespace tas::replay
