# TAShonored

A practice and TAS-style toolkit for **Dishonored (2012)** speedrunning: an in-game overlay
with live movement and mana readouts, time control (slowdown, pause, frame advance), path
trails and ghosts, position save/load, and input recording with exact replays.

> **Practice only.** TAShonored is not allowed in leaderboard runs. While it's loaded it always
> shows a `PRACTICE TOOL` watermark, so footage recorded with it can't be mistaken for a run.
> Nothing in the game folder is modified. Close the game (or unload the tool) and it's gone.

## Status

- **Milestone 1 (done):** overlay, game version detection (1.2), position, velocity, speed, health.
- **Milestone 2 (done):** mana tracking. Exact mana, the queued regen on the bar, when regen starts
  and finishes, when the next blink's worth is back, blink state, and a 12-second mana graph.
- **Milestone 3 (done):** time control. Slow motion that keeps frame timing identical (the game
  still sees 250 fps), plus pause and frame advance. Movable panel, configurable hotkeys.
- **Milestone 4 (in testing):** practice features.
  - Path trail colored by speed, plus a ghost of your previous attempt with a dot showing where
    you were at the same moment.
  - An attempt is a whole mission run, across map transitions. In each map you see every part of
    the ghost that passed through it, and entering a map shows a split against the ghost.
  - Loading a save made during the attempt (quicksave/quickload tricks, autosave loads) continues
    the run. Loading an older save, or loading more than 8 s after saving, starts a new attempt.
    The panel's **New attempt** button starts one manually.
  - Mission end: when the mission stats screen opens, the attempt's time stops (where
    LiveSplit splits) and shows your mission time against the ghost's. The attempt ends when the
    next mission loads, and the next mission gets a new one.
  - Blinks are marked on the trail: a green ring where each blink started, a bigger orange one
    where it put you, and an arrow between them. The ghost's blinks are marked too, fainter. The
    ghost's trail fades from pale (early) to pink (late), so routes that cross themselves stay
    readable.
  - Ghost choice in the panel. **Auto** races your best completed run from the same starting
    point, or your last attempt if you haven't completed one. You can also pick your **last
    attempt**, or any ghost file of this mission that passes through this map (yours or someone
    else's). Best runs are saved automatically and survive restarts.
  - Ghosts use game time with loading screens excluded, so a ghost made in slow motion can be
    raced at full speed.
  - Ghosts can be exported and shared. For a fair comparison, both attempts must start the same
    way: from the same save, quickloaded. Ghost files also store the camera (position, angle,
    FOV) for future replays.
  - Instant position save/load.
  - No-blind toggle.
  - **Pickups:** a marker with a label and distance at every mana and health potion, rune, bone
    charm, grenade, spring razor and bullet/bolt pickup, through walls. Picked-up ones disappear.
    Each kind can be switched off.
  - **Triggers:** wireframes of the level's trigger volumes and triggers, with their real shapes,
    named like the level scripts name them; faint when switched off. Optional: invisible walls
    (blocking volumes), pain and water volumes, level streaming volumes.
  - Blink aim distance and height.
- **Milestone 5 (in testing):** input recording and replay.
  - Record your inputs from a save load, then replay them from the same save. The game runs on a
    fixed time step with reseeded random numbers, so replays repeat the run exactly. Checkpoints
    on every frame show whether it stayed in sync.
  - **Take over** a replay at any frame and keep playing yourself. The result is a new recording,
    so you can redo just the part after a mistake.
  - **Rewind:** one key goes back a few seconds. It loads your quicksave, fast-forwards the replay
    to just before where you were, and pauses there for you to take over.
  - Recordings are plain text and can be edited in any text editor.
  - Known limit: a rare one-frame wobble in an NPC animation job changes the random numbers.
    Usually that doesn't affect the player, but once it moved the camera by one unit after a
    landing.
- **Next:** the input editor. See
  [docs/roadmap.md](docs/roadmap.md) for the full plan.

Mana regen, as measured: every cast restarts a 3 s delay and queues 20 mana. Regen then adds
+1 every 0.1 s until those 20 are back. Only the last cast counts, so quick chains of blinks
regen just 20 in total.

## Using it

1. Start Dishonored (patch 1.2, e.g. set up with [DH Tweaks](https://github.com/softsoundd/DishonoredTweaks)).
2. Run `TAShonoredLoader.exe` (keep `TAShonored.dll` in the same folder). It can also be
   started before the game; it waits for it.
3. In-game hotkeys:

   | Key | Action |
   |---|---|
   | Insert | show/hide the panel |
   | Ctrl+Insert | interact mode: use the panel's buttons and drag it (right mouse button by default) |
   | Page Up / Page Down | faster / slower (100%, 50%, 25%, 10%, 5%, 2%) |
   | Home | back to 100% |
   | End | pause / resume |
   | Delete | while paused: advance one frame (hold to repeat) |
   | F7 / F8 | save / load position (position, velocity, view, health, mana and regen state) |
   | Ctrl+End | unload TAShonored |

   Every key can be changed in the panel's **Settings** tab (or in
   `%LOCALAPPDATA%\TAShonored\settings.ini`), and every panel button can get a key there too.

4. The panel has three tabs. It's clickable while the game's Esc menu is open, or in interact
   mode (Ctrl+Insert). Click with the **right mouse button** (changeable in Settings → Panel; the
   game sees the click too, so with Left, the Esc menu item under the panel gets clicked as well).
   - **Practice:** speed, health and mana (with how many blinks you have and when regen brings
     the next one), position save/load, the attempt and its ghost, and toggles for the trail,
     blink markers and no-blind (see through fade-to-black for blind tricks). *New attempt*, and
     *Export last attempt* to a ghost file (on the stats screen, the mission you just completed). Hover over *Trail* for what the colors mean.
   - **TAS:** input recording and replay (below).
   - **Settings:** hotkeys (click *Set*, then press the key), what the panel shows (position and
     velocity numbers, the mana graph), the no-blind darkness, the rewind length, and developer
     readouts. Changes apply at once and are saved.

   | Practice | TAS | Settings |
   |---|---|---|
   | ![Practice tab](docs/panel-practice.png) | ![TAS tab](docs/panel-tas.png) | ![Settings tab](docs/panel-settings.png) |

5. Input recording (game patch 1.2), in the panel's **TAS** tab:
   - **Record:** click *Record from the next load*, then load a save (a quicksave works). Or click
     *Record from the start of <mission>*: it loads the mission's start save for you. That save is
     the same for everyone who reached the mission the same way, which makes the recording good
     for sharing. Recording starts when the level is loaded and ends with *Stop* or at the next
     loading screen. Files go to `%LOCALAPPDATA%\TAShonored\replays\<mission>\<map>\`, with a copy
     of the save the recording starts from (`DisMission1-<code>.sav`). The panel only lists the
     recordings of the mission and map you're in.
   - **Replay:** pick a recording and click *Replay*. It loads the save the recording starts from by
     itself, as long as that save slot still holds the same save; otherwise it tells you to load it
     yourself. While it plays, your keyboard and mouse don't reach the game, but pause, frame
     advance and slow motion work. The panel shows the frame and whether it's still in sync.
   - **Take over:** during a replay, click *Take over* (or press its key) and your own input
     starts at the next frame. Typical use: pause at the frame you want, hold the keys you want
     to be holding, take over, then advance or unpause. Keys the replay was holding are released
     unless you're holding them too. The new recording (`rec-…-from<frame>.tasinputs`) has the
     replayed frames followed by yours. With *Take over at the end* checked, a replay that reaches
     its last frame keeps recording your input.
   - **Rewind:** while recording or replaying (or afterwards, for your last recording), press
     *Rewind*. It stops, makes the game load the recording's save, replays the recording from its
     start as fast as your PC can draw, and pauses 2 s of game time before where you were
     (changeable in Settings → TAS). Then take over as above. You still dismiss the loading screen
     with a key, as usual.
   - **Fast-forward to frame:** check it next to *Replay* and pick a frame. The replay
     fast-forwards there and pauses.
   - While paused during recording or replay, the panel doesn't react to clicks (no frames are
     drawn). Use the hotkeys, or hold the click while you advance a frame.
   - While recording or replaying, the game runs on a fixed time step at your fps cap (fps binds
     work), and F8 (load position) is off. The *Engine timing* header shows those switches.
   - These have no keys by default; give them keys in Settings → Hotkeys.

To move the panel, drag it with the same mouse button. The position is remembered.

TAShonored keeps its files in `%LOCALAPPDATA%\TAShonored\`: the log (`TAShonored.log`, which says
what happened if something goes wrong), the settings, the saved panel layout, ghosts
(`ghosts\<mission>\`), input recordings (`replays\<mission>\<map>\`), and the copy of the DLL that
the loader injects. Missions are numbered like the main menu's list (`1 Dishonored` ...
`9 The Light at the End`). An intermission in the Hound Pits counts toward the mission after it,
as in LiveSplit's splits. That way the original DLL is never locked and can be updated while the game runs.

## Building

Requirements: Visual Studio 2022 with the "Desktop development with C++" workload (it
includes CMake). Dependencies (Dear ImGui, MinHook) are downloaded automatically.

- **Visual Studio:** File → Open → Folder → pick this folder, choose the `x86` preset.
- **Command line:**
  ```
  cmake --preset x86
  cmake --build --preset release
  ```

Output: `build/x86/bin/Release/TAShonored.dll` and `TAShonoredLoader.exe`.

## Credits

Memory addresses come from MrWalrus' D-Trainer and fatalis'
[LiveSplit.Dishonored](https://github.com/fatalis/LiveSplit.Dishonored).
Built with [Dear ImGui](https://github.com/ocornut/imgui) and [MinHook](https://github.com/TsudaKageyu/minhook).
