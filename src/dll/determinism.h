#pragma once
#include <cstdint>
#include <string>

// Research tools for exact replays (roadmap step 1): the engine's fixed time step and its
// random number generators. Dishonored 1.2 only. See docs/devlog.md, section 8.
//
// - Fixed time step: Unreal Engine 3 can give every frame exactly the same length
//   (GUseFixedTimeStep / GFixedDeltaTime) instead of measuring it with the clock.
//   We switch it on at runtime; time_control.cpp then paces, pauses and steps the frames.
// - Random numbers: the game's rand() (from msvcr90.dll, one state per thread) and the
//   engine's appSRand() (one global seed). We count the calls per frame, can reseed them,
//   and write a per-frame trace so two runs can be compared.
namespace tas::determinism {

bool Install();    // after MH_Initialize; false if this exe isn't supported
void Shutdown();   // on unload, before the hooks are disabled: back to the normal time step
void WaitIdle();   // on unload, after the hooks are disabled
bool Available();
uint32_t GameThreadId();    // 0 until the first engine frame after loading
uint32_t FrameCounter();    // engine frames since TAShonored was loaded (bumped at each frame's start)

// --- Fixed time step ---
bool FixedStepOn();         // ours, or forced by -BENCHMARK on the command line
void ToggleFixedStep();
float FixedStepFps();       // frames per game second while the fixed step is on
void SetFixedStepFps(float fps);  // saved
bool LaunchedWithBenchmark();
// While the fixed step is on: the game thread's clock stands still during a frame and moves one
// step between frames, so code that times itself with the real clock does the same work every run.
bool LockstepClock();
void ToggleLockstepClock();  // saved
// The fixed step's fps follows the engine's fps cap (your "set Engine MaxSmoothedFrameRate" binds)
// while the cap is on; otherwise it's FixedStepFps(). EffectiveFps() is what it uses right now.
bool FollowCap();
void ToggleFollowCap();      // saved
float EffectiveFps();
double LastDeltaMs();       // the engine's last frame length (GDeltaTime), game time

// --- Random numbers ---
struct RngInfo {
    uint32_t gameCallsPerFrame = 0;   // rand() calls on the game thread, last frame
    uint32_t otherCallsPerFrame = 0;  // rand() calls on all other threads, last frame
    uint32_t srandCalls = 0;          // srand() calls seen since TAShonored was loaded
    uint32_t lastSrandSeed = 0;
    bool launchedWithFixedSeed = false;  // -FIXEDSEED on the command line
    uint32_t seed = 0;                // what "reseed" uses ([Research] Seed)
};
RngInfo Rng();
bool ReseedOnLoad();        // reseed when a load starts and when it ends (then trace, if WriteTraces)
void ToggleReseedOnLoad();
void ReseedAndTrace();      // now (at the start of the next frame); traces only if WriteTraces

// --- For input recording and replay (replay.cpp) ---
// Locks fixed step, lockstep and reseed-on-load on (the panel can't change them) while true.
void SetForcedForInputs(bool on);
bool ControlsLocked();
void SetFpsOverride(float fps);  // a replay's fps for the coming frames (0 = back to normal)
uint32_t Seed();                 // what reseeding uses ([Research] Seed)
void SetSeed(uint32_t seed);     // saved; not while inputs are recorded
// How game-thread rand() calls get their numbers while loads are reseeded, so that one caller's
// one-frame wobble can't shift everyone else's (devlog section 20): 0 = the game's one sequence,
// 1 = NPC face animation apart, 2 = a sequence per call site, 3 = that plus appSRand's game-thread
// calls per site and rendering in step with the game (OneFrameThreadLag off while the fixed step
// is on; the default). A replay sets its recording's (facerand=1 / rand=persite /
// srand=persite in the file), SetForcedForInputs(false) goes back to 3.
void SetRandMode(int mode);
int RandMode();
uint32_t RandHash();  // hash of every game-thread rand() result since the last reseed (not the faces')
bool LastLoadRng(uint32_t& calls, uint32_t& hash);  // the last load's random numbers (false if unknown)

// --- Trace (research only; off unless [Research] WriteTraces) ---
bool WriteTraces();
void SetWriteTraces(bool on);  // saved
bool Tracing();
float TraceSeconds();       // game seconds traced so far
float TraceLength();        // [Research] TraceSeconds
void SetTraceLength(float seconds);  // saved
std::string LastTraceFile();  // file name only (the folder is %LOCALAPPDATA%\TAShonored\traces)

}  // namespace tas::determinism
