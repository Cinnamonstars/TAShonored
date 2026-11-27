# TAShonored: notes for Claude

Practice/TAS multitool for Dishonored 1 speedrunning. Open source (MIT). Machine-specific notes
live in `CLAUDE.local.md` (not committed).

## Build

- 32-bit only (Dishonored.exe is x86). CMake presets: `cmake --preset x86`, then
  `cmake --build --preset release`.
- Output: `build/x86/bin/Release/TAShonored.dll` + `TAShonoredLoader.exe`.
- The loader injects a copy (`%LOCALAPPDATA%\TAShonored\bin\TAShonored-<ticks>.dll`), so rebuilding
  works while the game runs. A link error "cannot open file" on the loader exe means a loader window is still open.
- Runtime files live in `%LOCALAPPDATA%\TAShonored\`: `TAShonored.log`, and `layout.ini` (ImGui window positions).

## Architecture

- `src/loader/main.cpp` injects the DLL into a running Dishonored.exe (CreateRemoteThread +
  LoadLibraryW). Nothing in the game folder is modified.
- `src/dll/dllmain.cpp`: worker thread; init, waits for the unload hotkey, then a clean unload
  (ImGui teardown on the render thread, then disable hooks, wait idle, FreeLibraryAndExitThread).
- `src/dll/render_hook.cpp`: hooks IDirect3DDevice9::Present (vtable 17) and Reset (16) using
  the dummy-device vtable trick + MinHook.
- `src/dll/overlay.cpp`: Dear ImGui overlay, non-interactive (NoInputs) except in layout mode
  (Ctrl+Insert). There, the cursor comes from GetCursorPos scaled to the back buffer, and the middle
  mouse button acts as ImGui's left button. The player is read once per frame. ImGui DeltaTime is overridden with real time, since its own QPC call sees the
  scaled clock.
- `src/dll/time_control.cpp`: hooks QPC/timeGetTime/GetTickCount and returns a rebased virtual
  clock (speed presets 100…2%). Pause = speed 0, applied after the next Present. Step = speed 1
  until the next Present. `RealSeconds()` uses the trampoline. Overlay FPS shows game and real fps.
- `src/dll/hotkeys.cpp`: all hotkeys, polled every 5 ms on the DLL's main thread (works while
  paused) and only while the game window is focused. They are configurable in
  `%LOCALAPPDATA%\TAShonored\settings.ini` ([Hotkeys], "Ctrl+End" syntax; modifiers must match
  exactly). Defaults: Insert panel, Ctrl+Insert move, PgUp/PgDn speed, Home 100%, End pause,
  Delete step (hold = repeat), Ctrl+End unload. The overlay shows the labels from the settings file.
- `src/dll/game.cpp`: version detection by SizeOfImage; per-version offsets; SEH-guarded reads.
- `tools/UpkDump` (C#): unpacks LZO-compressed UE3 packages and decompiles UnrealScript (UELib).
- `tools/probe` (Python): external read-only probes. They find GNames/GObjects, work out the object
  layout and dump every class's field offsets.

## Game facts (1.2)

- The exe has no ASLR (always at 0x400000). The community standardizes exes with DH Tweaks:
  1.2 SHA256 3A2874F1…, 1.5 66443F3D…. Versions are told apart by SizeOfImage (1.2 = 0x1160000).
- Renderer is D3D9 only. Input is DirectInput8, plus XInput for gamepads.
- Reflection: GNames exe+0xFA3624 (FNameEntry string at +0x10), GObjects exe+0xF915E0.
  UObject: Index +0x04, Outer +0x24, Name +0x28, Class +0x30. UField.Next +0x38.
  UStruct: SuperField +0x44, Children +0x48. UProperty: ArrayDim +0x3C, ElementSize +0x40,
  Offset +0x5C; subclass data (Struct / PropertyClass / BoolProperty BitMask) at +0x6C.
- Player pawn (DishonoredPlayerPawn) = [exe+0xFCCBDC]: Location +0xC4, Velocity +0x1B4,
  Health +0x344, m_Mana +0xA58, m_ManaMax +0xA5C, m_fManaRegenCountDown +0xFC4,
  m_ManaRegenAmount +0xFC8, m_bManaRegenIsInProgress +0x8A0 mask 0x100, m_pBlinkPower +0xAA0
  (Blink: m_bActive +0xA0 mask 1, m_fCooldownTimer +0x138, m_nBlinkStepsTaken +0x12C).
- Mana regen (measured, matches tweak data): each cast sets countdown = 3 s and queues 20 regen.
  At 0 the game adds +1 every 0.1 s until the queue is empty, so the last cast decides. Blink costs 20.

## Rules that constrain the design

- The tool must never be usable in runs: the PRACTICE TOOL watermark is always on. The leaderboard
  bans "any other means of speeding up the game" besides LiveSplit.Dishonored.
- LiveSplit.Dishonored detours `F3 0F 11 86 AC 03 00 00` (world/player speed write). Don't patch
  the same instruction, or chain onto its detour.
- The run's tricks are frame-rate dependent (KG, FPS jumps, Skaner clips, Blind Weepers). Planned
  slowdown = scale the game's clock (QPC/timeGetTime), not time dilation, so per-frame physics
  stay identical.
- Never commit game-derived dumps (decompiled scripts, sdk.txt). Publish findings only.
