#pragma once
// Shared by the replay module's own files, not by the rest of TAShonored (that uses replay.h):
//   replay.cpp           the mode, the requests from the panel and hotkeys, loading a save, rewind
//   replay_file.cpp      reading .tasinputs files, the recordings list
//   replay_recorder.cpp  writing .tasinputs files (recordings, and a replay's own "shadow" file)
//   replay_player.cpp    playing a recording back: handing over its input, checking it's in sync
// Everything here is in namespace `detail`: a C++ convention for "implementation details, don't
// use from outside". Each name is defined in exactly one of the files above.

#include <windows.h>

#include <atomic>
#include <cctype>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "game.h"
#include "replay.h"

namespace tas::replay::detail {

// =====================================================================================
// replay.cpp: the mode and requests (any thread)
// =====================================================================================
extern std::atomic<Mode> g_mode;
extern std::atomic<bool> g_stopRequested;
extern std::atomic<bool> g_takeOverRequested;  // TakeOver(): handled at the next frame (game thread)
extern std::atomic<int> g_takeOverAtEnd;       // [Replay] TakeOverAtEnd; -1 until Tick() has read it
extern std::atomic<uint32_t> g_framesSoFar;    // frames in the current (or last) recording

// The last recording (name for the panel, full path for Rewind) and the one being replayed.
void SetLastFile(const std::string& name, const std::wstring& path);
void SetReplayPath(const std::wstring& path);

// The parts of the replay status the panel reads (Status()).
extern std::mutex g_statusLock;
extern ReplayStatus g_status;
template <class Change>
void SetStatus(Change change) {
    std::lock_guard lock(g_statusLock);
    change(g_status);
}

// Is this key one of TAShonored's hotkeys (or the panel's click button in interact mode)?
// Those shouldn't reach the game, or end up in a recording, while inputs are recorded. Game thread.
bool IsOurKey(int32_t nameIndex);

// Recordings are kept per mission and map: replays\<mission>\<map> (paths.h). This is the folder
// for where the game is now.
std::wstring CurrentDir();
std::string NameOf(const std::wstring& path);  // the file name part of a path; our names are ASCII

inline constexpr const char* kEventNames[] = {"Pressed", "Released", "Repeat", "DoubleClick", "Axis"};
inline const char* EventName(int32_t event) { return event >= 0 && event < 5 ? kEventNames[event] : "?"; }

// A keyboard or mouse button event (`event`: 0 Pressed, 1 Released) as the engine delivers it.
inline Event KeyEvent(int32_t name, int32_t nameNumber, int32_t event) {
    return Event{'K', 0, name, nameNumber, event, 1.0f, 0.0f, 0.0f, 0, 0};
}

inline std::string Lower(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
inline std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }  // ASCII file names

// =====================================================================================
// replay_file.cpp: a parsed recording (hotkey thread)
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
    int32_t mission = -1;   // 0 = Dishonored ... 8; -1 = unknown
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

// Reads a .tasinputs file; nullptr (with `error` naming the line) if it can't.
std::shared_ptr<Recording> LoadRecording(const std::wstring& path, std::string& error);
float FpsAt(const Recording& rec, uint32_t frame);  // the fps the recording used on a frame
uint32_t FramesBack(const Recording& rec, uint32_t from, float seconds);  // `seconds` of game time back
// The recordings list (the panel's): rescans the folder, then the selected file's path ("" if none).
std::wstring SelectedRecordingPath();
void ScanIfFolderChanged();  // a new map or mission: the list shows that folder's recordings

// =====================================================================================
// replay_recorder.cpp: writing a .tasinputs file (game thread)
// =====================================================================================
// The save a recording starts from (devlog section 13), read when the load started.
struct StartSave {
    int slot = -1;
    std::string file;  // "DisMission1.sav"
    uint64_t hash = 0;
    std::vector<uint8_t> bytes;
};
extern StartSave g_loadSave;
extern bool g_startedFromSave;  // the running recording or replay started from g_loadSave
void NoteLoadStart();    // a load starts while something is armed: read the save it loads
void DecideStartSave();  // frame 0: was that load really a save load?
std::string SaveCopyName(const std::string& file, uint64_t hash);  // "DisMission1-<hash>.sav"
uint32_t InputSettingsHash();  // the game's input settings file: a replay needs the same

// The frame being recorded (or replayed: a replay counts its frames with these too).
extern uint32_t g_frame;
extern bool g_frameRunning;  // a recorded frame has started (its checkpoint is written)
extern bool g_inLoad;        // between WriterLoadStart and WriterLoadEnd
extern std::string g_loadKey;  // recordings: the first key you pressed during the load

bool WriterOpen();  // a file is being written
void FlushFrame();  // the running frame's events and reads go to the file
void WriteCheckpoint(const game::PlayerSnapshot& p);
void MaybeFlushToDisk();
void WriterLoadStart();
void WriterLoadEnd(const std::string& key);
uint32_t CloseOutput(bool keep, const char* why);  // returns the frames written
void FinishRecording(const char* why);
void StartRecording();
void OnFrameRecording();
void RecordRealEvent(const Event& event);  // recording: your own input event
void NoteInjected(const Event& e);         // an event a replay handed over, for its own file
// A replay's own file (its "shadow", see replay.h): opened when it starts, deleted unless taken over.
void OpenShadow();
// Take over: the shadow becomes a recording, a branch of `from` from the running frame on. Returns
// its final name, or "" if there's no shadow file.
std::string BranchShadow(const std::string& from, bool atEnd);
void CloseForUnload();

// =====================================================================================
// replay_player.cpp: playing a recording back (game thread, except where noted)
// =====================================================================================
bool ArmReplay(const std::shared_ptr<Recording>& rec, int32_t pauseAt);  // hotkey thread
void CancelArmedReplay();  // hotkey thread, after the mode went back to Idle
void StartReplay();
void FinishReplay(const char* why);
void OnFrameReplaying();
void ReplayLoadStart();
void ReplayLoadEnd();
void FlushInputQueue();   // the held-key fixes after a replay ended or was taken over
void PlayerClientTick();  // the running replay's events for this frame
bool DropDuplicatePress(const Event& e);
bool RealInputGoesThrough();  // a loading screen the replay can't get past by itself
void DropPlaying();           // on unload

}  // namespace tas::replay::detail
