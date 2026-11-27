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
