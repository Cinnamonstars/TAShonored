#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Input recording and replay (milestone 5, docs/devlog.md section 9).
//
// Recording starts at a load: arm it, load a save, and from the first frame after the
// loading screen (frame 0, the same moment the random numbers are reseeded) every input event
// the game receives is written to a text file, tagged with its frame. Each frame also gets a
// checkpoint (the player's position, velocity, view and the random-number hash).
//
// Replay works the same way round: arm it with a recording, load the same save, and from frame 0
// the recorded events are handed to the game instead of your real input. Each frame is compared
// with its checkpoint, so the panel can say whether the replay is still in sync, and if not,
// from which frame.
//
// Loading screens (devlog section 19): a recording goes on through them ([Replay] ThroughLoads),
// across maps and missions. The loading screen's own frames aren't recorded; the frame numbers just
// go on, and a "load" line marks where the next map starts. A replay goes through them too, and
// presses the key that gets past "press any key" itself.
//
// Take over: a replay also writes its own recording as it plays (the events it hands over, the
// answers the game got, this run's checkpoints) to a temporary ".part" file. Taking over switches
// the input source to your keyboard and mouse at the next frame and keeps writing the same file,
// so the result is a new recording: the replayed frames, then your own play. Without a take over
// the temporary file is deleted when the replay ends.
namespace tas::replay {

enum class Mode {
    Idle,
    ArmedRecord,  // waiting for a load to start recording
    Recording,
    ArmedReplay,  // a recording is loaded; waiting for a load to start replaying it
    Replaying,
};

// One input event, as the game's viewport client received it.
struct Event {
    char kind;            // 'K' InputKey, 'A' InputAxis, 'C' InputChar
    int32_t controller;
    int32_t name;         // FName index of the key ("SpaceBar", "MouseX"); 0 for InputChar
    int32_t nameNumber;   // FName number suffix (almost always 0)
    int32_t event;        // InputKey: 0 Pressed, 1 Released, 2 Repeat, 3 DoubleClick, 4 Axis
    float amount;         // InputKey: how far it's pressed (1 for keys)
    float delta;          // InputAxis: the movement
    float deltaTime;      // InputAxis: the frame time the engine passed along
    int32_t gamepad;
    uint32_t character;   // InputChar
};

Mode GetMode();
bool Busy();  // not idle: position load (F8) and the research controls are locked

// Panel and hotkeys (any thread):
void ToggleRecord();  // idle -> armed, armed -> idle, recording -> stop
// idle -> armed with the selected recording, armed -> idle, replaying -> stop. A recording that
// knows its save (save= line) and whose slot still holds it loads that save by itself.
void ToggleReplay();
// Arms a recording and loads the current mission's start save (slot 2 + mission).
void RecordFromMissionStart();
// The save a recording starts from, from its header: "DisMission1.sav", "none" (a map
// transition) or "" (no save= line, or unreadable). The file is from the Recordings() list.
std::string StartSaveOf(const std::string& file);
void Stop();
// Rewind: stops the recording (or replay) and replays it from its save, fast-forwarding up to
// RewindSeconds() of game time before where you were, and pauses there, ready to take over. It
// makes the game load that save itself. [Replay] RewindSeconds,
// default 2. From idle it rewinds the last recording from its end.
void Rewind();
float RewindSeconds();
void SetRewindSeconds(float seconds);  // saved
// A replay started from the panel can also fast-forward to a frame and pause there.
bool PauseAtOn();
void SetPauseAtOn(bool on);
int32_t PauseAtFrame();
void SetPauseAtFrame(int32_t frame);
uint32_t FramesIn(const std::string& file);  // a recording's length (from its end line; 0 if unknown)
void TakeOver();          // replaying -> recording from the next frame (with your own input)
bool TakeOverPending();   // asked for, waiting for the next frame (e.g. while paused)
bool TakeOverAtEnd();     // a replay that reaches its last frame takes over by itself
void ToggleTakeOverAtEnd();  // saved
// A recording goes on through loading screens (map changes, deaths, quickloads): [Replay]
// ThroughLoads, on by default. Off: it ends where the next load begins. A replay always goes
// through the loading screens its recording has, whatever this says.
bool ThroughLoads();
void ToggleThroughLoads();  // saved
std::string LastFile();    // the last recording's file name
uint32_t RecordedFrames();  // frames so far in the current (or last) recording
// The recordings of the current mission and map, newest first: the folder
// %LOCALAPPDATA%\TAShonored\replays\<mission>\<map>. The hotkey thread reads it again when the map
// or mission changes; `rescan` reads it now.
std::vector<std::string> Recordings(bool rescan);
std::wstring RecordingsFolder();  // the folder Recordings() lists
int SelectedRecording();  // index into Recordings()
void SelectRecording(int index);

struct ReplayStatus {
    std::string file;
    uint32_t frame = 0, frames = 0;   // where the replay is / its length
    int32_t rngDriftFrame = -1;       // first frame whose random-number hash differed (-1 = none)
    int32_t desyncFrame = -1;         // first frame where the player's position or velocity differed
    float desyncDistance = 0.0f;      // how far off the player is now
    float maxDistance = 0.0f;         // the most it has been off
    int32_t viewFrame = -1;           // first frame where the camera's yaw or pitch differed
    int32_t maxViewDiff = 0;          // the most it has been off, in rotation units (65536 = 360 degrees)
    std::string warning;              // e.g. a different map or save than the recording's
    bool finished = false;            // the last replay ran to its end
    int32_t takeOverFrame = -1;       // taken over: the first frame of your own input (-1 = not)
    int32_t pauseAt = -1;             // fast-forwarding to this frame, then pausing (-1 = no)
    bool loading = false;             // going through one of the recording's loading screens
    std::string loadingMap;           // ...to this map
    // Armed: the save TAShonored is loading for it ("" = you load it), or it starts at a transition.
    std::string loadingSave;
    bool fromTransition = false;
};
ReplayStatus Status();

void Tick();  // hotkey thread, every few ms: reads the file for a replay that was asked for

// From determinism.cpp's frame hook (game thread):
void OnLoadStart();
void OnLoadEnd();   // frame 0 starts (right after the reseed)
void OnFrame();     // start of every frame, before the world ticks
// From input_hook.cpp (game thread):
void OnClientTick();  // UWindowsClient::Tick: a replay hands over this frame's events here
// Returns false to keep a real event from the game (TAShonored's own hotkeys while armed or
// recording, and every real event during a replay). Outermost calls only.
bool HandleRealEvent(const Event& event);
void NoteKeyRead(int virtualKey, short result);  // GetKeyState / GetAsyncKeyState (recording)
void NoteCursorRead(long x, long y);             // GetCursorPos (recording)
bool ReplayKeyRead(int virtualKey, short& result);  // replaying: the recorded answer
bool ReplayCursorRead(long& x, long& y);

void Shutdown();           // on unload, before the hooks are disabled
void FinishAfterUnhook();  // on unload, after: closes an open recording

}  // namespace tas::replay
