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

// --- Fixed time step ---
bool FixedStepOn();         // ours, or forced by -BENCHMARK on the command line
void ToggleFixedStep();
float FixedStepFps();       // frames per game second while the fixed step is on
void SetFixedStepFps(float fps);
bool LaunchedWithBenchmark();
// While the fixed step is on: the game thread's clock stands still during a frame and moves one
// step between frames, so code that times itself with the real clock does the same work every run.
bool LockstepClock();
void ToggleLockstepClock();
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
bool ReseedOnLoad();        // reseed when a load starts and when it ends, then trace
void ToggleReseedOnLoad();
void ReseedAndTrace();      // now (at the start of the next frame)

// --- Trace ---
bool Tracing();
float TraceSeconds();       // game seconds traced so far
float TraceLength();        // [Research] TraceSeconds
std::string LastTraceFile();  // file name only, in %LOCALAPPDATA%\TAShonored\traces\

}  // namespace tas::determinism
