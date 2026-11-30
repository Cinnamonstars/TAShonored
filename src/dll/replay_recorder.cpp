// Writing recordings (.tasinputs): your own input, and a replay's own "shadow" file. Part of the
// replay module (replay_internal.h).
#include "replay_internal.h"

#include <windows.h>
#include <shlobj.h>  // SHGetFolderPathW: the Documents folder

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "determinism.h"
#include "game.h"
#include "log.h"
#include "overlay.h"
#include "paths.h"
#include "replay.h"
#include "savefiles.h"
#include "time_control.h"

namespace tas::replay {
namespace detail {

constexpr uint32_t kFnvOffset = 2166136261u;
constexpr uint32_t kFnvPrime = 16777619u;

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
// loading screen; a map transition reads none). A new player pawn didn't tell them apart (the new
// pawn probably reuses the old one's address).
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
    // rand=/srand=/threadlag= say how random numbers were handed out (determinism.cpp); replays
    // don't read them.
    fprintf(g_file, "fps=%.9g followcap=%d seed=%u lockstep=%d rand=persite srand=persite threadlag=0\n",
            determinism::EffectiveFps(), determinism::FollowCap() ? 1 : 0, determinism::Seed(),
            determinism::LockstepClock() ? 1 : 0);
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

bool WriterOpen() { return g_file != nullptr; }

// Your own input event while recording (HandleRealEvent, after our hotkeys are filtered out).
void RecordRealEvent(const Event& event) {
    if (g_frameRunning) g_events.push_back(event);
    // A loading screen in the middle of a recording: the key you get past it with is noted (a
    // replay presses the same one), but not recorded: the loading screen's frames aren't.
    if (g_inLoad && g_loadKey.empty() && event.kind == 'K' && event.event == 0 && !event.gamepad &&
        !event.controller) {
        g_loadKey = game::NameText(event.name);
    }
}

// An event the replay (or a held-key fix) handed to the game: the replay's own recording notes it.
void NoteInjected(const Event& e) {
    if (g_file && g_frameRunning) g_events.push_back(e);
}

void OpenShadow() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    if (!OpenOutput(TimeName(t, "-replay") + ".part")) {
        LOG("Replay: can't write its own recording, so it can't be taken over");
        return;
    }
    g_finalName.clear();
    g_isShadow = true;
    g_branchOf.clear();
    WriteHeader(t);
}

std::string BranchShadow(const std::string& from, bool atEnd) {
    if (!g_file) return {};
    uint32_t first = g_frame;
    SYSTEMTIME t;
    GetLocalTime(&t);
    g_finalName = TimeName(t, "-from" + std::to_string(first));
    g_branchOf = from;
    g_isShadow = false;
    // A marker in the text, so you can see where your own input starts.
    fprintf(g_file, "# ---- Taken over%s: frames before %u were replayed from %s, your own input from frame %u on ----\n",
            atEnd ? " at the replay's end" : "", first, from.c_str(), first);
    fprintf(g_file, "branch=%s %u\n", from.c_str(), first);
    SetLastFile(g_finalName, FinalPath());
    return g_finalName;
}

// On unload: a replay that wasn't taken over is deleted, a recording is kept.
void CloseForUnload() {
    if (!g_file) return;
    if (g_isShadow) {
        CloseOutput(false, "TAShonored unloaded");
    } else {
        FlushFrame();
        FinishRecording("TAShonored unloaded");
    }
}

}  // namespace detail

using namespace detail;  // the public functions below use the shared state

uint32_t RecordedFrames() { return g_framesSoFar; }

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

}  // namespace tas::replay
