# TAShonored

A practice and TAS-style toolkit for **Dishonored (2012)** speedrunning: an in-game overlay
with live movement and mana readouts, and later time control (slowdown, pause, frame advance),
path trails, position save/load and input recording.

> **Practice only.** TAShonored is not allowed in leaderboard runs. While it's loaded it always
> shows a `PRACTICE TOOL` watermark, so footage recorded with it can't be mistaken for a run.
> Nothing in the game folder is modified. Close the game (or unload the tool) and it's gone.

## Status

- **Milestone 1 (done):** overlay, game version detection (1.2), position, velocity, speed, health.
- **Milestone 2 (done):** mana tracking. Exact mana, the queued regen on the bar, when regen starts
  and finishes, when the next blink's worth is back, blink state, and a 12-second mana graph.
- **Milestone 3 (done):** time control. Slow motion that keeps frame timing identical (the game
  still sees 250 fps), plus pause and frame advance. Movable panel, configurable hotkeys.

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
   | Ctrl+Insert | move the panel (drag with the middle mouse button) |
   | Page Up / Page Down | faster / slower (100%, 50%, 25%, 10%, 5%, 2%) |
   | Home | back to 100% |
   | End | pause / resume |
   | Delete | while paused: advance one frame (hold to repeat) |
   | Ctrl+End | unload TAShonored |

   All keys can be changed in `%LOCALAPPDATA%\TAShonored\settings.ini` (created on first load;
   changes apply the next time TAShonored is loaded).

To move the panel: **Ctrl+Insert**, then drag it with the **middle mouse button** (easiest in the
game's Esc menu). Press Ctrl+Insert again when done. The position is remembered.

TAShonored keeps its files in `%LOCALAPPDATA%\TAShonored\`: the log (`TAShonored.log`, which says
what happened if something goes wrong), the saved panel layout, and the copy of the DLL that the
loader injects. That way the original DLL is never locked and can be updated while the game runs.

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
