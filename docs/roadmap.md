# Roadmap

The feature plan from the start of the project, with its current status. How each finished
feature works is in `devlog.md`.

## Feature plan

| Feature | Planned difficulty | Status |
|---|---|---|
| Live readouts (speed, velocity, position, state) | Easy | Done (milestone 1) |
| Ability cooldowns / mana HUD | Easy-Medium | Done (milestone 2) |
| Slowdown / pause | Easy | Done (milestone 3). Changed from the plan, see below |
| Frame advance | Medium | Done (milestone 3) |
| Instant position save/load (position, velocity, view, mana) | Medium | In testing (milestone 4) |
| Path trail plus a ghost of your previous attempt | Medium | In testing (milestone 4) |
| Input recording | Medium | In testing (milestone 5) |
| Replay that reproduces a run exactly | Hard (research) | In testing (milestone 5): exact within one map from a save load, plus take over. Rare RNG drift |
| Full world rewind | Not realistic as in emulators | Done the realistic way (milestone 5): quickload, fast-forward the replay, pause, take over |
| Pickup highlights (potions, runes, charms, ammo) | Medium | Done (2026-11-28, devlog section 14) |
| Trigger and volume highlights | Medium | Done (2026-11-28, devlog section 14); map-change triggers not marked yet |
| Input editing (frame-by-frame editor) | After replay works | Not started |

**Change from the plan:** slowdown was meant to use the engine's time dilation (what Bend Time
uses). That changes how much game time each frame covers, and the run's tricks are frame-rate
dependent, so TAShonored scales the game's clock instead (devlog section 4).

## Proposed order

1. **Investigation:** read the scripts, find the object lists, generate the headers, test the
   time-step and seed options. *The first three are done (tools/UpkDump, tools/probe). The
   time-step and seed options exist in the 1.2 exe; the panel's Determinism section switches
   them at runtime and writes per-frame traces (devlog section 8). With the fixed step, a
   reseed at the start and end of a load and the lockstep clock, hands-off runs from the same
   save match for 15 s in one map and mostly for 57 of 60 s in another; one NPC face-animation
   job still sometimes lands a frame early. Not yet tested with input.*
2. **Foundation:** DLL plus overlay plus live readouts. *Done.*
3. **Quick practice wins:** time control, position save/load, trails and ghosts, ability HUD.
   *Done, milestone 4 in testing.*
4. **Research:** recording, replay and determinism. *Done, milestone 5 in testing (devlog
   section 9): recordings from a save load replay exactly, and a replay can be taken over at any
   frame. The NPC face-job wobble still drifts the random numbers in some runs; once it changed
   the camera by one unit.*
5. **If step 4 works:** rewind and the input editor. *Rewind done (devlog section 10); the input
   editor is next.*

## Notes for the open features

- **Input recording and exact replay** (milestone 5): input is captured where the engine hands
  it to the game viewport client (keys, axes and characters), plus the game's direct keyboard and
  cursor reads. It runs with the fixed time step, the reseeded load and the lockstep clock
  (devlog sections 8 and 9). Real play with blinks, clips and fps binds replays to the last bit.
  One map per recording (it ends at the next loading screen). The menus and gamepads are untested.
- **Determinism, open:** the NPC face-animation job (the job queue at 0x937270) still lands a frame
  early in some runs and shifts every random number after it. In one replay that reached the
  player: after a landing at the 2.46 fps bind, a random-number call (from 0xC921E0, probably a
  camera shake) came a frame apart, and the camera pitch was off by 1 two frames later.
- **Rewind:** the game has too much state for emulator-style rewind. Realistic versions: rewind
  just the player (position save/load already does this), or rewind by loading a save and
  replaying inputs to an earlier frame, which is how PC TAS tools work. Replay plus take over
  already does this by hand, and Rewind puts it on one key (devlog section 10). Fast-forward is
  limited by drawing (about 1.2-1.5x at 250 fps). Skipping drawing would likely desync, since
  what's on screen affects animation; time dilation (LiveSplit's cutscene speed-up) certainly does.
- **Input editor:** only after replay works.

## Open checks and research leads

- **Save-file reads** (`savefiles.cpp`): do the CreateFile hooks see the game read `Dis*.sav`
  from the Steam Cloud folder? If not, the attempt logic falls back to the start-position check.
- **`m_OriginalActorLocation`** (blink): when the game sets it. The trail logs its distance from
  the measured blink start.
- **Fade flag:** at 100% fade the game sets `World+0x184` after two timer checks. Its meaning is
  unknown; a lead for fade-based tricks (devlog section 5).
- **Keeping panel clicks from the game:** the overlay only reads the mouse, so the game also
  gets the click. The input hooks from milestone 5 can now keep it from the game; so far they only
  do that while recording (in interact mode).
