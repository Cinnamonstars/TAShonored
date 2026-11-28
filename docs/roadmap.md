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
| Input recording | Medium | Not started |
| Replay that reproduces a run exactly | Hard (research) | Not started |
| Full world rewind | Not realistic as in emulators | Not started |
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
4. **Research:** recording, replay and determinism. *Next.*
5. **If step 4 works:** rewind and the input editor.

## Notes for the open features

- **Input recording:** capture at the engine's input layer each frame. The game reads the
  keyboard and mouse through DirectInput8 and gamepads through XInput.
- **Exact replay:** UE3 isn't deterministic. Frame times vary, and RNG, PhysX physics and AI all
  add variation. UE3 has a fixed-time-step mode and a fixed random seed option, and
  Dishonored 1.2 still has both (devlog section 8). Hands-off runs repeat exactly when the load
  is reseeded too; runs with input are the next test, once input recording exists. Even replays that only stay in sync
  within one room or one trick would be valuable. Ghost files already store the camera per point
  for this.
- **Rewind:** the game has too much state for emulator-style rewind. Realistic versions: rewind
  just the player (position save/load already does this), or rewind by loading a save and
  replaying inputs to an earlier frame, which is how PC TAS tools work. That depends on replay.
- **Input editor:** only after replay works.

## Open checks and research leads

- **Save-file reads** (`savefiles.cpp`): do the CreateFile hooks see the game read `Dis*.sav`
  from the Steam Cloud folder? If not, the attempt logic falls back to the start-position check.
- **`m_OriginalActorLocation`** (blink): when the game sets it. The trail logs its distance from
  the measured blink start.
- **Fade flag:** at 100% fade the game sets `World+0x184` after two timer checks. Its meaning is
  unknown; a lead for fade-based tricks (devlog section 5).
- **Keeping panel clicks from the game:** the overlay only reads the mouse, so the game also
  gets the click. Fixing that means hooking the game's input code, the same layer input
  recording needs.
