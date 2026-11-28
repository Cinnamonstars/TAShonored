# Dev log

Notes on how the tool works and why, written as we build it.

## 1. Getting code into the game (milestone 1)

**Processes and memory.** A running game is a process with its own memory. Every value the game
uses (your position, mana, the current level) sits at some address in that memory. Tools like
Cheat Engine and D-Trainer read it from *outside* the process (`ReadProcessMemory`).
TAShonored runs *inside* the process instead. That's the only way to draw into the game's frames,
and later to control its clock and inputs.

**DLL injection** (`src/loader/main.cpp`). A DLL is a library of code a program can load. The
loader writes the path of `TAShonored.dll` into the game's memory and starts a thread in the game
that calls `LoadLibraryW(path)`. Windows loads the DLL and calls its `DllMain`
(`src/dll/dllmain.cpp`). From then on our code runs as part of Dishonored.exe.

**Pointers and offsets** (`src/dll/game.cpp`). Objects like the player are created at runtime, so
their address changes every time you load a level. But the game keeps a pointer to the player at a
*fixed* address (`exe + 0xFCCBDC`, on 1.2). Follow that pointer and you get the player object.
Fields sit at fixed *offsets* inside it: position at +0xC4, velocity at +0x1B4. That's exactly what
D-Trainer's `memoryLibrary.ini` lists. Reads are wrapped in `__try/__except`: in a menu the pointer
can be garbage, and without the guard a bad read would crash the game.

**Hooking** (`src/dll/render_hook.cpp`). To draw on screen we need to run code every frame, right
before the frame is shown. The game calls Direct3D 9's `Present()` for that. MinHook overwrites
the first bytes of `Present` with a jump to our function (`HookedPresent`). We draw the overlay, then
call the original through a "trampoline" MinHook builds for us. To find `Present`, we create a
throwaway D3D9 device and read the function's address out of its *vtable* (the table of function
pointers every COM object starts with). The game's device uses the same functions.

**Dear ImGui** (`src/dll/overlay.cpp`). An "immediate mode" UI library: every frame you just call
`ImGui::Text(...)` for what you want shown, and it builds the vertices and draws them. There's no
UI state to keep in sync. That's why it's popular for game overlays (D-Trainer uses it too, as a
separate window).

**Clean unload.** Ctrl+End removes the hooks and unloads the DLL without closing the game, so the
dev loop is: unload → rebuild → run the loader again. Dishonored's load times make this worth it.

### Result

Worked on the first in-game test (1.2): overlay, readouts, F11, unload, and coexisting with
LiveSplit.Dishonored's speed-up. Health and mana turned out to be plain integers.

## 2. Reading the game's own code (milestone 2 research)

Most of Dishonored's gameplay logic is **UnrealScript**, compiled to bytecode and stored in the
`.upk` packages in `CookedPCConsole`. A decompiler turns that bytecode back into nearly the
original source. Dishonored compresses its packages with LZO, so `tools/UpkDump` first rebuilds
an uncompressed copy (`Unpacker.cs`), then UELib decompiles every class to a `.uc` file.

The decompiled code is the game's own, so it stays out of this repo. We only publish what we learn.

What it told us: the player is a `DishonoredPlayerPawn`, and it declares `m_Mana`, `m_ManaMax` and
`m_PreviousMana` next to each other. The `+0xA58` mana offset from D-Trainer is `m_Mana`. The
scripts give *names and types*, but not *offsets*: those are decided when the engine loads the
classes. The engine keeps a table of every class and field at runtime (the "reflection" data in
`GNames`/`GObjects`), so reading that table from the running game is the next step.

### Exercise (milestone 1 code): add the camera readout

D-Trainer's `memoryLibrary.ini` has `CAMERA_BASE_ADDR=0xFCC984` and `CAMERA_OFFSET=0xD0` for 1.2.
Try adding it to the panel:
1. In `game.cpp`, add `camera` fields to `Offsets` and `kOffsets12`.
2. In `game.h`, add something to `PlayerSnapshot` to hold it. Guess a type: rotation in UE3 is often
   three `int32` (pitch, yaw, roll, where 65536 = 360°).
3. Read it in `ReadPlayer()` (note: it's a *different* base pointer than the player).
4. Print it in `DrawPanel()` in `overlay.cpp`, rebuild, test. Does it change when you look around?
   (Tip: `sdk.txt` from section 3 now tells you what the camera object's fields are called.)

## 3. The engine's own map of memory (reflection)

UE3 keeps two big tables in memory while the game runs:
- **GNames**: every name the engine knows ("None", "Actor", "m_Mana", ...), as a numbered list.
- **GObjects**: every live object. That includes every *class* and every *field* of every class,
  because in Unreal those are objects too.

A field object (a `UProperty`) knows its own name, its type and its **offset**: where it sits inside
the objects of its class. Walk a class's field list and you get a complete, labelled map of its
memory. That's what "SDK dumps" for Unreal games are.

How we found them (`tools/probe`, reading the game from outside, read-only):
1. Names are registered in a fixed order at startup: 0 = "None", 1 = "ByteProperty", ... So we
   scanned the exe's data for an array whose first entries point at those strings → GNames.
2. Every object stores its own index in GObjects, so we looked for an array where `object[i]`
   contains `i` at a fixed spot → GObjects, plus the spot where each object keeps its name.
3. For the rest of the layout we used anchors we already knew: the field named `m_Mana` must
   contain `0xA58` somewhere (D-Trainer's offset), and `Actor.Location` must contain `0xC4`. Both
   showed up at +0x5C, so that's where a field stores its offset.
4. Then `dump_sdk.py` walks every class and writes all fields with offsets: 3,918 classes and
   structs. It confirmed position, velocity and health too.

### How mana regen works

We recorded mana at 50 Hz while blinking (`record_regen.py`):
- Every cast resets a **3 s countdown** and queues **20 mana** of regen (`m_ManaRegenAmount`).
- When the countdown reaches 0, regen adds **+1 mana every 0.1 s** until the 20 are back.
- So regen only ever gives back 20 per "last cast". Three quick blinks from 80 → 20 only regen to 40.
  Spacing casts at least 5 s apart (3 s delay + 2 s refill) gets the full 20 back after each one.

The tool now shows the exact value, the queued regen on the bar, when regen starts and finishes,
and a 12-second graph.

## 4. Controlling time (milestone 3)

**Why not just slow the game down?** Dishonored already has a "slow the world" knob (the one Bend
Time and the LiveSplit speed-up use). But it changes how much game time each frame covers, and
almost every trick in the run depends on the frame rate (KG, FPS jumps, Skaner clips). A slowed-down
KG wouldn't be the same trick.

**What we do instead** (`src/dll/time_control.cpp`): the engine measures each frame's duration
with `QueryPerformanceCounter`, a Windows function that returns a high-resolution clock. We hook it,
and also `timeGetTime` and `GetTickCount`, and hand the game a *virtual* clock that runs at, say, 25%
of real speed. With a 250 fps cap, the engine still runs 250 frames per virtual second, 4 ms each,
exactly like normal play. Each frame just takes 4x longer on your screen. This is the same idea as
Cheat Engine's speedhack.

When the speed changes, the virtual clock is "rebased": we note where both clocks are at that
instant and continue from there, so the game never sees time jump.

**Pause** (End by default) freezes the virtual clock right after a frame is shown. The engine then waits in its frame
limiter for time that never passes. **Frame advance** lets the clock run until exactly one more frame
has been shown, then freezes it again. Because the engine's own limiter decides when that frame
happens, each step is one frame at whatever FPS cap your binds set: 4 ms at 250, 400 ms at 2.5.

**Hotkeys moved to their own thread** (`src/dll/hotkeys.cpp`). Before, they were checked inside
`Present`, which is called once per frame, so with the game paused nothing would ever check for
the resume key.

Side effects to know about: audio isn't slowed (Wwise runs on its own clock), and the mouse covers
the same distance per *real* second, so it turns faster per game frame in slow motion.

## 5. Practice features (milestone 4)

**Drawing in 3D** (`src/dll/world_draw.cpp`). To put a trail on screen we need the camera. In Unreal,
`PlayerController.PlayerCamera.CameraCache.POV` holds the camera's position, rotation and field of
view. We turn the rotation into three direction vectors (forward, right, up: the same math as Unreal's
`FRotationMatrix`). For each world point we compute how far it is in front of, right of and above the
camera. Then we divide by the "in front" distance: that's perspective, which makes far things small.
Lines that pass behind the camera are cut at a "near plane" first, or they'd shoot across the screen.

**Trail and ghost** (`src/dll/trail.cpp`). Your feet position is recorded 60 times per *game* second,
so slow motion and pause don't distort it. An *attempt* starts when you load a saved position,
quickload or change map, and the previous attempt becomes the ghost. The ghost dot is found by
looking up where the ghost was at the same time into its attempt.

**Position save/load** (`src/dll/practice.cpp`, `game.cpp`). It saves the player's location,
velocity, rotation, view rotation (the controller's, which is where you look), physics mode, health,
mana and regen state, and writes them back on load. Only the player is touched: enemies, doors and
items stay as they are. Loading only works in the map where you saved.

**No-blind** (`src/dll/noblind.cpp`). The community's Cheat Engine table scales `Camera.FadeAmount`
before the game uses it. Disassembling that code showed the game does more than draw the black
overlay there: when the fade reaches 100% it also sets a flag on the World object after two timer
checks. With the CE table the fade never reaches 100%, so that flag is never set, and we don't yet
know what it does. TAShonored patches a few instructions later, after the game's own logic has run,
and only caps the opacity of the overlay it's about to draw. The patch is written in assembly as a
"naked" function, because it has to run in the middle of the game's code without disturbing any
registers.

## 6. Mission end, blink markers, camera in ghosts

**Finding out what LiveSplit does.** LiveSplit.Dishonored is open source, so we read its code
instead of guessing. It watches one flag: bit 0 of `bMovieIsOpen` on the mission stats screen (a
Scaleform "movie", like every menu in the game). It splits the moment that bit gets set, and
doesn't wait for the next loading screen. The pointer chain it uses reaches the same UI manager
object our pause-menu check does, just from a different starting pointer.

**Edges, not states.** "The stats screen is open" is true for many frames. "It just opened" is
true for exactly one. To get the second from the first, keep last frame's value and compare:
`now && !before` is a *rising edge*. Hotkeys use the same trick (key down vs key pressed).

So the trail now does two things at a mission end:
1. When the stats screen opens, the attempt's run time stops. That's your mission time, measured
   at the same moment LiveSplit splits. It's compared with the ghost's, if the ghost completed
   the same stretch.
2. When the next mission starts loading, the attempt is closed and kept, and the next mission
   gets a fresh one.

**Keeping more than one ghost.** Before, there was a single ghost: your previous attempt. That
breaks as soon as attempts end on their own. Finish mission 1, spend 5 seconds in mission 2, go
back to practice mission 1, and your completed run would have been replaced by those 5 seconds.
Now the trail keeps the last attempt *from each starting map*, and a new attempt picks its ghost
from that list. They're held through `std::shared_ptr`, a pointer that counts its owners: the
list and the current ghost can share one track, and it's freed when neither needs it any more.

**Detecting a blink.** The blink logic is native C++, so the decompiled script only gives us the
fields, not the code. The useful field is `m_BlinkMode`: 0 while aiming, 1 while moving, 2 after
arriving, 3 after a cancelled aim. A blink is the step into mode 1 (or straight to 2, if the
whole move fits in one frame), and it's over when mode leaves 1. This is checked every frame:
the trail only records 60 points per second, which could miss a blink that takes a few frames.
The start point is last frame's position, because by the frame we first see mode 1, the game may
already have moved you. The log prints every blink (distance, duration, steps). It also prints how
far the game's own `m_OriginalActorLocation` is from our start point, to learn what that field means.

**An arrow that faces you.** An arrowhead is a flat triangle, so seen edge-on it disappears. To
avoid that, its two back corners go *sideways*. Sideways means perpendicular to the arrow and to
the line from the arrow to the camera. The *cross product* of two directions gives exactly that:
a direction at right angles to both. Objects drawn to always face the camera are called
*billboards* in graphics.

**File formats that old and new builds can both read.** Ghost files now also hold the mission
time (`finish=`), the camera for each point (position, rotation, FOV, for future replays) and
the blinks (`blink=` lines). Nothing was renamed or reordered. New columns go at the *end* of
point lines, and new kinds of data get their own line prefix. A reader stops after the columns
it knows and skips lines it doesn't recognise. So older builds read new files (without the extras),
and new builds read old files (without camera data).

## 7. Readable ghosts, best runs, a clickable panel

**Telling the passes apart.** A mission that starts and ends in the same place draws its ghost
over itself twice. Two changes fix that. Blink takeoff (green) and landing (orange) now have
different colors. The ghost's trail also *fades by time*: each segment's color is mixed between
pale and pink by how far into the run it is. Colors are four 8-bit channels (red, green, blue,
alpha) packed in one 32-bit number. `Mix()` unpacks each channel with a shift and a mask
(`(color >> shift) & 0xFF`), blends it, and packs it back.

**Best runs.** Auto mode now races your *best completed run from the same starting point*. Times
only compare fairly when both runs start the same way, so "same start" means the same map and a
start within 2 m. Best runs are written to `ghosts\best\` the moment the stats screen opens, not
at the next load: if the game crashes in that loading screen, the run is already safe. Files are
only read when they're needed, once per start map ("lazy loading"). That way startup doesn't
pay for missions you aren't playing.

**The ghost list.** It's an ImGui combo box. Its contents are rebuilt when the drop-down opens:
inside `BeginCombo`, the current "window" is the drop-down itself, and `IsWindowAppearing()` is
true only on its first frame. That's when the ghosts folder is scanned, rather than on every frame.

**Fewer hotkeys.** Trail, blink markers, no-blind, new attempt, export and ghost choice are panel
widgets now. Their keys default to none, but can still be set in settings.ini. The panel becomes
clickable on its own while the Esc menu is open: the game is paused then and the cursor is free.
Our overlay only *reads* the mouse: the game gets every click as well. So the button that
clicks the panel shouldn't do anything in the Esc menu. Left would also click the game's menu item
under the panel. Right is the default, and settings.ini can change it (the middle button was the
first choice, but it's a common jump-macro bind). Really keeping a click from the game would mean
hooking its input code.

A checkbox in ImGui is immediate mode too: you pass it a bool, it draws it, flips it when clicked
and returns true. The tool then flips the real setting.
