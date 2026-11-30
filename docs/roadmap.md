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
| Replay that reproduces a run exactly | Hard (research) | In testing (milestone 5): a whole mission (Campbell, start to pub) replays in sync, across loading screens and fast-forwarded (devlog sections 19-21). The random numbers can still drift a little without moving the player |
| Full world rewind | Not realistic as in emulators | Done the realistic way (milestone 5): quickload, fast-forward the replay, pause, take over |
| Pickup highlights (potions, runes, charms, ammo) | Medium | Done (2026-11-28, devlog section 14) |
| Trigger and volume highlights | Medium | Done (2026-11-28, devlog sections 14 and 16), including map changes: doors and the conversations that end a mission |
| Input editing (frame-by-frame editor) | After replay works | Done (2026-11-28, devlog section 18): in-game piano roll, mouse only |

## Next steps

After the cleanup round of 2026-11-28 (devlog sections 11-15), in this order:

1. **Mark map-change triggers.** Done 2026-11-28 (devlog section 16), including the ring on Samuel.
   - Follow each trigger's Kismet events to see whether it leads to a map change:
     - Actor.GeneratedEvents +0x230 → SequenceEvent (SeqEvent_Touch) → SequenceOp.OutputLinks
       +0xAC (0x38-byte entries; Links +0: LinkedOp +0, InputLinkIdx +4).
     - Look for SeqAct_PrepareMapChange (MainLevelName +0x108), SeqAct_CommitMapChange,
       DisSeqAct_NotifyMissionEnd or SeqAct_LevelStreaming (LevelName +0x110).
     - Remote events: SeqAct_ActivateRemoteEvent.EventName +0xFC → SeqEvent_RemoteEvent.EventName
       +0x110.
   - Draw those triggers in their own color, labeled with the destination map
     (`src/dll/triggers.cpp`).
2. **Skip world drawing while fast-forwarding.** Done 2026-11-28 (devlog section 17).
   - No trail, pickups or triggers while `timectl::FastForward()` is on (`overlay.cpp` DrawWorld).
   - The trail costs up to 0.5 ms per frame, and fast-forward is limited by drawing (devlog
     section 15).
3. **Input editor** (frame-by-frame). Done 2026-11-28 (devlog section 18).
   - `.tasinputs` is text: per-frame event lines, plus keys/cursor/fps/check lines.
   - The panel only gets the mouse. An editor needs the keyboard fed to ImGui in interact mode, and
     kept from the game (`input_hook.cpp`).
4. **Recordings that continue through map transitions.** Done 2026-11-28 (devlog section 19):
   tested from Campbell's start to the pub. Replays of it drifted, and the drift was traced to
   one game system's random numbers coming a frame early or late. With a sequence per call site,
   a whole Campbell run replayed in sync (section 20), and on 2026-11-30 also fast-forwarded through
   the mission end (conversations and the stats screen run at normal speed).
   - A recording goes on through each loading screen, with a `load` line where the next map
     starts; frames count on across loads.
   - A replay presses the loading screen's "press any key" itself, with the key the recording
     used.
5. **Install a recording's bundled save.** Done 2026-11-30 (devlog section 21); a slot the
   account doesn't have is untested.
   - Not copied into a slot after all. The game reads saves through Steam's cloud storage, so
     TAShonored answers those reads with `<file>-<hash>.sav` (next to the recording) for that one
     load. No slot is overwritten, and Steam Cloud never sees it.
6. **Sequence-break research,** after the tool work.
   - Leads:
     - the fade flag World+0x184 (section 5);
     - the leaning-camera clip;
     - what the game checks before a level transition or cutscene;
     - gaps in blocking volumes (now visible with the Triggers highlight).
   - The exec command notes' slot numbers are off by one; the correct ones are in section 12.

Before a public release: compile the trace and probe code out (a CMake option, off in Release).

Small open checks:
- `determinism::SetForcedForInputs(false)` doesn't turn fixed step, lockstep and reseed back off
  after a recording. Is that intended?
- The TAS tab's armed-replay line says "load the save … was recorded from" even when the replay
  loads it by itself.
- Loading a recording's save copy into a slot the account doesn't have (someone else's manual
  save) is untested: the game might check its own list of saves first.
- Blink stretches of the trail are colored "slow" (blue), because the game's velocity stays near
  zero during a blink. They could get their own color.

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
   sections 9, 19-21): recordings from a save load replay exactly, across loading screens, and a
   replay can be taken over at any frame. A random number sequence per call site fixed the NPC
   face-job drift (section 20).*
5. **If step 4 works:** rewind and the input editor. *Both done (devlog sections 10 and 18).*

## Notes for the open features

- **Input recording and exact replay** (milestone 5): input is captured where the engine hands
  it to the game viewport client (keys, axes and characters), plus the game's direct keyboard and
  cursor reads. It runs with the fixed time step, the reseeded load and the lockstep clock
  (devlog sections 8 and 9). Real play with blinks, clips and fps binds replays to the last bit.
  Recordings go on through loading screens (section 19). The menus and gamepads are untested.
- **Determinism, open:** the NPC face-animation job (the job queue at 0x937270) still lands a frame
  early in some runs. It used to shift every random number after it, and that reached the player
  through the landing camera shake (from 0xC921E0): in section 9's replay, and in every Campbell
  replay (frame 13796). Devlog section 20: the face calls got their own sequence, then every
  call site got its own, and a Campbell replay went start to pub in sync (2026-11-29). Mode 3
  (appSRand per site, rendering in step) fixed most of the fast-forward vs normal difference.
  Left: calls that come later in one run than another (sound and other real-time things are the
  suspects), and loading screens that come a few frames off (background loading).
- **Rewind:** the game has too much state for emulator-style rewind. Realistic versions: rewind
  just the player (position save/load already does this), or rewind by loading a save and
  replaying inputs to an earlier frame, which is how PC TAS tools work. Replay plus take over
  already does this by hand, and Rewind puts it on one key (devlog section 10). Fast-forward is
  limited by drawing: 200-480 frames per second at a 250 fps fixed step, depending on the map
  (2026-11-30). Conversations and the stats screen run at normal speed, since voice lines and
  menus run on real time. Skipping drawing would likely desync, since what's on screen affects
  animation; time dilation (LiveSplit's cutscene speed-up) certainly does.
- **Input editor:** done (devlog section 18).

## Open checks and research leads

- **Save-file reads** (`savefiles.cpp`): answered. The game goes through Steam (devlog section 21),
  and the Steam hooks (FileWrite and FileRead) now give the trail's attempt logic the real save
  events (checked in-game 2026-11-30: a quicksave/quickload trick keeps the attempt, a mission
  start begins a new one).
- **`m_OriginalActorLocation`** (blink): when the game sets it. The trail logs its distance from
  the measured blink start.
- **Fade flag:** at 100% fade the game sets `World+0x184` after two timer checks. Its meaning is
  unknown; a lead for fade-based tricks (devlog section 5).
- **Keeping panel clicks from the game:** the overlay only reads the mouse, so the game also
  gets the click. The input hooks from milestone 5 can now keep it from the game; so far they only
  do that while recording (in interact mode).
