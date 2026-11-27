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
