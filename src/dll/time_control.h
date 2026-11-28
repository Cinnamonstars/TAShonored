#pragma once

// Slow motion, pause and frame advance by controlling the game's clock.
//
// The engine measures each frame's duration with QueryPerformanceCounter. We hook
// it (plus timeGetTime and GetTickCount) and return a "virtual" time that runs at
// a chosen speed. At 25% speed with a 250 fps cap, the engine still simulates
// 250 frames per *virtual* second, 4 ms each, exactly like normal play. Those
// frames just take 4x longer in real time. That keeps frame-rate-dependent tricks
// (KG, FPS jumps, Skaner clips) behaving the same as at full speed.
namespace tas::timectl {

bool Install();       // create and enable the clock hooks
void Shutdown();      // back to normal speed (before the hooks are removed)

double RealSeconds(); // real time, unaffected by slow motion (for our own UI timing)
double Speed();       // the selected slow-motion speed (1.0 = normal)
bool IsPaused();      // paused, about to pause, or stepping one frame

void SpeedUp();       // next faster preset (max 100%)
void SpeedDown();     // next slower preset
void ResetSpeed();    // back to 100%
void TogglePause();
void Pause();         // pause (no change if already paused); any thread
void StepFrame();     // while paused: run exactly one more frame

void OnPresent();     // render thread, after each frame is shown: applies pause / ends a step
void Tick();          // hotkey thread, every few ms: fallbacks if no frame gets shown

// Fixed time step mode (determinism.cpp). Every frame then covers exactly `fixedDelta`
// seconds of game time, and the engine skips its own frame limiter, so it would run as
// fast as the GPU allows. Frame pacing, pause and frame advance happen here instead, at the
// start of each engine frame on the game thread. Slow motion = longer real waits between frames.
void SetFixedMode(bool on);
// Game thread; may block while paused. `lockstepClock`: the game thread's QueryPerformanceCounter
// stands still during the frame and moves exactly fixedDelta between frames (see the .cpp).
void OnFixedFrame(double fixedDelta, bool lockstepClock);
bool LockstepActive();
// Fast-forward (fixed mode only): frames start as soon as the previous one is done, without
// pacing. Only replay.cpp turns it on: for a replay up to its pause frame, and for a rewind's
// quickload fade-out (at most 10 s, until the loading screen), so live play can't be sped up.
// The game's own clock still moves one fixed step per frame.
void SetFastForward(bool on);
bool FastForward();

}  // namespace tas::timectl
