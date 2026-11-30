#pragma once
#include <cstdint>

// What makes replays exact: the engine's fixed time step and its random number generators.
// Dishonored 1.2 only. See docs/devlog.md, section 8.
//
// - Fixed time step: Unreal Engine 3 can give every frame exactly the same length
//   (GUseFixedTimeStep / GFixedDeltaTime) instead of measuring it with the clock.
//   We switch it on at runtime; time_control.cpp then paces, pauses and steps the frames.
// - Random numbers: the game's rand() (from msvcr90.dll, one state per thread) and the
//   engine's appSRand() (one global seed). While loads are reseeded, each game-thread call site
//   gets its own sequence, so one caller's one-frame wobble can't shift everyone else's numbers
//   (devlog section 20), and rendering is kept in step with the game (OneFrameThreadLag off while
//   the fixed step is on). The results are hashed so a replay can tell when they differ.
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
};
RngInfo Rng();
bool ReseedOnLoad();        // reseed when a load starts and when it ends
void ToggleReseedOnLoad();
void ReseedNow();           // at the start of the next frame

// --- For input recording and replay (replay.cpp) ---
// Locks fixed step, lockstep and reseed-on-load on (the panel can't change them) while true;
// false puts back what they were before.
void SetForcedForInputs(bool on);
bool ControlsLocked();
void SetFpsOverride(float fps);  // a replay's fps for the coming frames (0 = back to normal)
uint32_t Seed();                 // what reseeding uses ([Research] Seed)
void SetSeed(uint32_t seed);     // saved; not while inputs are recorded
uint32_t RandHash();  // hash of every game-thread rand() result since the last reseed (not the faces')
bool LastLoadRng(uint32_t& calls, uint32_t& hash);  // the last load's random numbers (false if unknown)

}  // namespace tas::determinism
