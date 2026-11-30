// Input recording and replay (replay.h): the mode, the panel's and hotkeys' requests, loading a
// recording's save, and rewind. The other parts are in replay_file.cpp, replay_recorder.cpp and
// replay_player.cpp (see replay_internal.h).
#include "replay.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "determinism.h"
#include "game.h"
#include "hotkeys.h"
#include "input_hook.h"
#include "keynames.h"
#include "log.h"
#include "overlay.h"
#include "paths.h"
#include "replay_internal.h"
#include "savefiles.h"
#include "settings.h"
#include "time_control.h"

namespace tas::replay {
namespace detail {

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
void SetReplayPath(const std::wstring& path) {
    std::lock_guard lock(g_pathsLock);
    g_replayPath = path;
}

std::wstring CurrentDir() { return paths::RecordingsDir(game::CurrentMission(), game::LevelName()); }

std::string NameOf(const std::wstring& path) {
    std::string name;
    for (size_t i = path.find_last_of(L'\\') + 1; i < path.size(); ++i) name.push_back(char(path[i]));
    return name;
}

// The engine's name for a Windows virtual key (keynames.h).
using keynames::UnrealKeyName;

std::unordered_map<int32_t, bool> g_ourKeyCache;  // game thread only
uint32_t g_ourKeyCacheGeneration = 0;            // hotkeys::Generation() the cache was built for

// Is this the mouse button that clicks the panel ([Panel] ClickButton)?
bool IsClickButton(int32_t nameIndex) {
    return Lower(game::NameText(nameIndex)) == Lower(UnrealKeyName(overlay::ClickButtonVk()));
}

// A click on the panel is for the panel, so the game doesn't get it (in the Esc menu it would also
// click the menu item under the panel). The press decides for the whole click: a press kept from
// the game keeps its repeats and its release too, and a press the game got gets its release, so
// the game never sees half a click (a button it thinks is still held). Game thread.
bool g_clickKept = false;
bool KeepClickFromGame(const Event& e) {
    if (e.gamepad || e.event == 4) return false;
    if (e.event == 0 || e.event == 3) {  // Pressed, DoubleClick
        if (!overlay::MouseOverPanel() || !IsClickButton(e.name)) return false;
        if (e.event == 0) g_clickKept = true;
        return true;
    }
    if (!g_clickKept || !IsClickButton(e.name)) return false;
    if (e.event == 1) g_clickKept = false;  // Released: the click is over
    return true;
}

bool IsOurKey(int32_t nameIndex) {
    if (overlay::InteractModeOn() && IsClickButton(nameIndex)) return true;
    if (uint32_t generation = hotkeys::Generation(); generation != g_ourKeyCacheGeneration) {
        g_ourKeyCache.clear();  // a key was rebound in the Settings tab
        g_ourKeyCacheGeneration = generation;
    }
    auto cached = g_ourKeyCache.find(nameIndex);
    if (cached != g_ourKeyCache.end()) return cached->second;
    std::string name = Lower(game::NameText(nameIndex));
    bool ours = false;
    for (int vk : hotkeys::BoundVirtualKeys()) {
        if (!name.empty() && Lower(UnrealKeyName(vk)) == name) ours = true;
    }
    g_ourKeyCache[nameIndex] = ours;
    return ours;
}

// The parts of the replay status the panel reads.
std::mutex g_statusLock;
ReplayStatus g_status;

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
    return true;
}

// The load for the armed replay was sent: the panel says so. Returns what's being loaded.
std::string NoteLoadingSave(const Recording& rec) {
    std::string what = rec.saveFile + (savefiles::ServedSlot() >= 0 ? " (the recording's copy)" : "");
    SetStatus([&](ReplayStatus& s) { s.loadingSave = what; });
    return what;
}

// Gets the recording's save ready to load from its slot. Returns why loading the slot now
// wouldn't give the recording's start, or "" if it would.
// If the slot holds another save now (overwritten, or someone else's recording), the copy kept
// next to the recording is served to the game for this one load instead (savefiles::Serve): the
// game reads it through Steam, from memory, and the slot's file is never touched. The served copy
// ends at the load's end, or when the armed replay is cancelled (Tick). Hotkey thread.
std::string PrepareSave(const Recording& rec) {
    savefiles::StopServing("another replay");
    if (rec.fromTransition) return "it starts at a map transition, not a save";
    if (!rec.saveHash) return "it has no save= line";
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
    if (std::string problem = PrepareSave(*rec); !problem.empty()) {
        LOG("Rewind: not loading: %s", problem.c_str());
        snprintf(toast, sizeof(toast), "Rewind to frame %u armed, load its save yourself: %s", target, problem.c_str());
    } else if (SendLoad(rec->saveSlot)) {
        timectl::SetFastForward(true);
        g_rewindLoadDeadline = timectl::RealSeconds() + 10.0;
        NoteLoadingSave(*rec);
        snprintf(toast, sizeof(toast), "Rewinding to frame %u", target);
    } else {
        savefiles::StopServing("the load wasn't sent");
        snprintf(toast, sizeof(toast), "Rewind to frame %u armed: load the save (loading failed, see log)", target);
    }
    overlay::Toast(toast);
}

}  // namespace detail

using namespace detail;  // the public functions below use the shared state

Mode GetMode() { return g_mode; }
bool Busy() { return g_mode != Mode::Idle; }

void ToggleRecord() {
    Mode expected = Mode::Idle;
    if (g_mode.compare_exchange_strong(expected, Mode::ArmedRecord)) {
        // Lock the conditions right away, so the load itself already runs under them.
        determinism::SetForcedForInputs(true);
        g_stopRequested = false;
        LOG("Recording armed: waiting for a load");
        overlay::Toast("Recording armed: load a save");
    } else if (expected == Mode::ArmedRecord || expected == Mode::Recording) {
        g_stopRequested = true;
    }
}

void ToggleReplay() { g_replayRequested = true; }
void RecordFromMissionStart() { g_missionStartRequested = true; }

void Stop() {
    if (g_mode != Mode::Idle) g_stopRequested = true;
}

void TakeOver() {
    if (g_mode != Mode::Replaying) {
        overlay::Toast("No replay to take over");
        return;
    }
    g_takeOverRequested = true;
}

void Rewind() { g_rewindRequested = true; }
float RewindSeconds() { return g_rewindSeconds; }
void SetRewindSeconds(float seconds) {
    g_rewindSeconds = std::clamp(seconds, 0.0f, 3600.0f);
    settings::SetFloat(L"Replay", L"RewindSeconds", g_rewindSeconds);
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
ReplayStatus Status() {
    std::lock_guard lock(g_statusLock);
    return g_status;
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
    ScanIfFolderChanged();
    if (!g_replayRequested.exchange(false)) return;
    Mode mode = g_mode;
    if (mode == Mode::ArmedReplay) {
        // Cancel, unless the game thread started the replay a moment ago.
        Mode expected = Mode::ArmedReplay;
        if (g_mode.compare_exchange_strong(expected, Mode::Idle)) {
            CancelArmedReplay();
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

    std::wstring file = SelectedRecordingPath();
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
    if (!ArmReplay(rec, PauseAtOn() ? PauseAtFrame() : -1)) return;
    // The replay loads its save by itself, if the slot still holds that save (or its copy does).
    std::string problem = PrepareSave(*rec);
    if (problem.empty() && SendLoad(rec->saveSlot)) {
        if (timectl::IsPaused()) timectl::TogglePause();  // the game thread sends the load
        overlay::Toast(("Replay: loading " + NoteLoadingSave(*rec)).c_str());
        return;
    }
    savefiles::StopServing("the load wasn't sent");
    LOG("Replay: not loading by itself: %s", problem.c_str());
    overlay::Toast(("Replay armed, load its save yourself: " + problem).c_str());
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
    } else if (g_mode == Mode::Replaying) {
        ReplayLoadEnd();  // if it's one of the recording's loading screens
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
    FlushInputQueue();  // first: held-key fixes from a replay that ended or was taken over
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
        int32_t slot = g_loadSlot;
        std::wstring previous;
        bool rebound = slot != 13 &&
                       game::SetBindingCommand("GBA_QuickLoad", L"Dis_Load " + std::to_wstring(slot), &previous);
        if (slot == 13 || rebound) {
            input::Inject(KeyEvent(key, 0, 0));
            input::Inject(KeyEvent(key, 0, 1));
            LOG("Load: sent \"Dis_Load %d\" (%s)", slot, savefiles::SlotFile(slot).c_str());
        } else {
            LOG("Load: couldn't point GBA_QuickLoad at slot %d", slot);
            overlay::Toast("Couldn't load the save (see log)");
        }
        if (rebound) game::SetBindingCommand("GBA_QuickLoad", previous, nullptr);
    }
    if (g_mode == Mode::Replaying) PlayerClientTick();  // then the recording's events for this frame
}

bool HandleRealEvent(const Event& event) {
    if (event.kind == 'K' && DropDuplicatePress(event)) return false;
    if (event.kind == 'K' && KeepClickFromGame(event)) return false;
    Mode mode = g_mode;
    if (mode == Mode::Idle) return true;
    // While replaying, only the recording speaks: every real event is kept from the game
    // (TAShonored's own hotkeys still work, they don't go through the game's input). Except on a
    // loading screen the replay can't get past by itself (see PlayerClientTick).
    if (mode == Mode::Replaying) return RealInputGoesThrough();
    // Input during a load always goes through: with bAlwaysAutoStart=false (the default), the
    // loading screen waits for "press any key" before the level starts, and blocking that key
    // would hang the game. Frame 0 is after that key press, so it isn't part of a recording.
    if (event.kind == 'K' && IsOurKey(event.name)) return false;
    if (mode == Mode::Recording) RecordRealEvent(event);
    return true;
}

void Shutdown() { Stop(); }

void FinishAfterUnhook() {
    // The hooks are off, so the game thread doesn't touch any of this any more.
    CloseForUnload();
    DropPlaying();
    g_mode = Mode::Idle;
    determinism::SetFpsOverride(0.0f);
    determinism::SetForcedForInputs(false);
}

}  // namespace tas::replay
