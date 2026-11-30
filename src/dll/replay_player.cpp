// Playing a recording back: handing its input to the game frame by frame, checking each frame is
// in sync, loading screens, fast-forward and take over. Part of the replay module
// (replay_internal.h).
#include "replay_internal.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>  // std::next
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "determinism.h"
#include "game.h"
#include "input_hook.h"
#include "log.h"
#include "overlay.h"
#include "replay.h"
#include "time_control.h"

namespace tas::replay {
namespace detail {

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
bool g_fastForwardHeld = false;  // game thread: fast-forward is off for a conversation or the stats screen
std::atomic<bool> g_pauseAtOn{false};       // the panel's checkbox and frame
std::atomic<int32_t> g_pauseAtFrame{0};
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
    StopFastForward();
    timectl::Pause();
    LOG("Fast-forward reached frame %u; paused", g_frame);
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
        g_inputQueue.push_back(KeyEvent(key.first, key.second, 1));
        released += " " + game::NameText(key.first);
    }
    uint32_t now = determinism::FrameCounter();
    for (const auto& key : down) {
        if (g_heldKeys.count(key)) continue;
        g_inputQueue.push_back(KeyEvent(key.first, key.second, 0));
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
    if (g_syntheticPresses.empty()) return false;  // the usual case: nothing was pressed for you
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
    }
    if (!warning.empty()) LOG("Replay warning: %s", warning.c_str());
    // Fast-forward to a frame (a rewind, or the panel's "pause at frame")?
    g_pauseAt = std::min(g_pendingPauseAt.exchange(-1), int32_t(rec.frames) - 1);
    if (g_pauseAt >= 0) {
        timectl::SetFastForward(true);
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

    OpenShadow();  // the replay's own recording (see replay.h): only kept if you take over
    g_mode = Mode::Replaying;
    LOG("Replay started: %s (%u frames, map %s, %zu loading screens)", rec.file.c_str(), rec.frames,
        rec.map.c_str(), rec.loads.size());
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
    uint32_t first = g_frame;
    std::string name = BranchShadow(rec.file, atEnd);
    if (name.empty()) {
        LOG("Take over: not possible, the replay couldn't write its own recording");
        overlay::Toast("Can't take over (see log)");
        return false;
    }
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
    g_frameRunning = true;
    WriteCheckpoint(game::ReadPlayer());  // the first frame of your own input
    g_framesSoFar = first + 1;
    SetStatus([&](ReplayStatus& s) {
        s.frame = first;
        s.takeOverFrame = int32_t(first);
        s.finished = false;
    });
    LOG("Taken over at frame %u%s: recording %s", first, atEnd ? " (the replay's end)" : "", name.c_str());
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
    if (WriterOpen()) {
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
    if (!rec || !g_replayStarted || g_loadIndex >= rec->loads.size() || rec->loads[g_loadIndex].frame < next ||
        rec->loads[g_loadIndex].frame - next > kLoadWaitFrames) {
        FinishReplay("a loading screen started where the recording has none");
        return;
    }
    const LoadMark& mark = rec->loads[g_loadIndex];
    uint32_t early = mark.frame - next;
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
    if (!g_replayInLoad) return;  // not one of the recording's loading screens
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
    SetReplayPath(rec->path);
    g_pendingPauseAt = pauseAt;
    Mode expected = Mode::Idle;
    if (!g_mode.compare_exchange_strong(expected, Mode::ArmedReplay)) {  // something else started
        g_pendingPauseAt = -1;
        return false;
    }
    determinism::SetForcedForInputs(true);
    // The load runs at the recording's fps too, like it did when it was recorded.
    determinism::SetFpsOverride(rec->fps > 0.0f ? rec->fps : 0.0f);
    g_stopRequested = false;
    SetStatus([&](ReplayStatus& s) {
        s = ReplayStatus{};
        s.file = rec->file;
        s.frames = rec->frames;
        s.fromTransition = rec->fromTransition;
        s.pauseAt = pauseAt;
    });
    LOG("Replay armed: %s (%u frames, map %s%s), waiting for a load", rec->file.c_str(), rec->frames,
        rec->map.c_str(), pauseAt >= 0 ? (", pause at frame " + std::to_string(pauseAt)).c_str() : "");
    return true;
}

// The armed replay was cancelled (the mode is already back to Idle).
void CancelArmedReplay() {
    {
        std::lock_guard lock(g_pendingLock);
        g_pending.reset();
    }
    g_pendingPauseAt = -1;
}

// Held-key fixes from a replay that ended or was taken over (ReconcileHeldKeys). After a take over
// they're the first events of the recording's frame, so replaying it hands them over at this same spot.
void FlushInputQueue() {
    if (g_inputQueue.empty()) return;
    for (const Event& e : g_inputQueue) {
        input::Inject(e);
        NoteInjected(e);
    }
    g_inputQueue.clear();
}

// UWindowsClient::Tick during a replay: this frame's recorded events go to the game.
void PlayerClientTick() {
    if (!g_playing || !g_replayStarted) return;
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
            Event press = KeyEvent(mark.key, 0, 0), release = KeyEvent(mark.key, 0, 1);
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

bool RealInputGoesThrough() { return g_replayInLoad && g_loadInputOpen; }

void DropPlaying() { g_playing.reset(); }

}  // namespace detail

using namespace detail;  // the public functions below use the shared state

bool PauseAtOn() { return g_pauseAtOn; }
void SetPauseAtOn(bool on) { g_pauseAtOn = on; }
int32_t PauseAtFrame() { return g_pauseAtFrame; }
void SetPauseAtFrame(int32_t frame) { g_pauseAtFrame = std::max(frame, 0); }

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

}  // namespace tas::replay
