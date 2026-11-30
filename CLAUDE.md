# TAShonored: notes for Claude

Practice/TAS multitool for Dishonored 1 speedrunning. Open source (MIT). Machine-specific notes
live in `CLAUDE.local.md` (not committed).

## Build

- 32-bit only (Dishonored.exe is x86). CMake presets: `cmake --preset x86`, then
  `cmake --build --preset release`.
- Output: `build/x86/bin/Release/TAShonored.dll` + `TAShonoredLoader.exe`.
- The loader injects a copy (`%LOCALAPPDATA%\TAShonored\bin\TAShonored-<ticks>.dll`), so rebuilding
  works while the game runs. A link error "cannot open file" on the loader exe means a loader window is still open.
- Runtime files live in `%LOCALAPPDATA%\TAShonored\`: `TAShonored.log`, `layout.ini` (ImGui window
  positions), `settings.ini`, `ghosts\<mission>\` (best runs in its `best\`)
  and `replays\<mission>\<map>\` (input recordings). Mission folders are named
  "<1-9> <menu name>" or "Other" (`paths::MissionFolder`); `game::CurrentMission()` picks the
  mission: the map's own mission (table in game.cpp), and for hub maps (L_Pub_*, the Outsider's
  dream) the game's number + 1, since an intermission belongs to the next mission like LiveSplit's
  splits.

## Architecture

- `src/loader/main.cpp` injects the DLL into a running Dishonored.exe (CreateRemoteThread +
  LoadLibraryW). Nothing in the game folder is modified.
- `src/dll/dllmain.cpp`: worker thread; init, waits for the unload hotkey, then a clean unload
  (ImGui teardown on the render thread, then disable hooks, wait idle, FreeLibraryAndExitThread).
- `src/dll/render_hook.cpp`: hooks IDirect3DDevice9::Present (vtable 17) and Reset (16) using
  the dummy-device vtable trick + MinHook.
- `src/dll/overlay.cpp`: Dear ImGui overlay, non-interactive (NoInputs) except in interact mode
  (Ctrl+Insert, the `MovePanel` action) and while the game's Esc menu is open. Then the cursor
  comes from GetCursorPos scaled to the back buffer, and the click button ([Panel] ClickButton,
  default Right; the owner's middle button is a jump macro) acts as ImGui's left button. The
  game's input gets that click too; `KeepClickFromGame` (replay.cpp) keeps it from the game while
  the cursor is over the panel (`overlay::MouseOverPanel`, from WantCaptureMouse), the press
  deciding for its repeats and release. Measured: with Left, the Esc menu (Scaleform) item under
  the panel isn't clicked any more, so the menu takes its mouse clicks through the same input. The player
  is read once per frame. ImGui DeltaTime is overridden with real time, since its own QPC call
  sees the scaled clock. overlay.cpp draws the status line and a tab bar; the selected tab is saved
  in [Panel] Tab (ImGui doesn't persist it). The tabs are in `panel_practice.cpp` (readouts, mana
  bar/graph, position, attempt, ghost list, trail/no-blind toggles), `panel_tas.cpp` (recording,
  replay, "Engine timing" header) and `panel_settings.cpp` (hotkeys, [Panel] display switches
  ShowPositionNumbers/ShowManaGraph/ShowTrailLegend/ShowBlinkAim, other settings, developer readouts).
  `panel.h` has the shared colors, KeyHint and Options. The panel gets no keyboard, so number
  settings are sliders that apply when let go (each change writes settings.ini).
- `src/dll/time_control.cpp`: hooks QPC/timeGetTime/GetTickCount and returns a rebased virtual
  clock (speed presets 100…2%). Pause = speed 0, applied after the next Present. Step = speed 1
  until the next Present. `RealSeconds()` uses the trampoline. Overlay FPS shows game and real fps.
- `src/dll/hotkeys.cpp`: all hotkeys, polled every 5 ms on the DLL's main thread (works while
  paused) and only while the game window is focused. A binding is one atomic uint32 (vk | Ctrl
  0x100 | Shift 0x200 | Alt 0x400), read by three threads without a lock; `Label()` builds the text
  from it. Rebinding (Settings tab): the panel sets the action to capture, the hotkey thread takes
  the next named key that goes down (keys already held don't count, Esc cancels) and saves it;
  `Generation()` bumps so replay.cpp's "is this our key" cache is cleared. They are configurable in
  `%LOCALAPPDATA%\TAShonored\settings.ini` ([Hotkeys], "Ctrl+End" syntax; a binding's modifiers
  must be held, extra ones are ignored (Shift = sprint), and when two bindings share a key the
  one naming more held modifiers wins; empty or "None" = no key). Defaults: Insert panel, Ctrl+Insert interact, PgUp/PgDn
  speed, Home 100%, End pause, Delete step (hold = repeat), F7/F8 save/load position, Ctrl+End
  unload. ToggleTrail, ToggleNoBlind, ExportGhost, ImportGhost (next ghost choice),
  RestartAttempt, ToggleFixedStep, Reseed, RecordInputs, ReplayInputs, StopInputs and
  TakeOver have no key by default (they're panel buttons), but can be bound.
- `src/dll/settings.cpp`: settings.ini access. Missing keys are written with their defaults.
  Set* functions write a value at once (WritePrivateProfileStringW; the line's `; comment` is
  lost). Modules apply settings live and save them: trail toggles, no-blind darkness, rewind
  seconds, take over at end, fixed step fps/follow cap/lockstep/seed, click button, blink aim
  indicator.
- `src/dll/world_draw.cpp`: projection from the camera POV (FRotationMatrix axes, horizontal FOV),
  near-plane clipping (lines, and filled convex polygons), ground circles.
- `src/dll/trail.cpp`: render-thread-only. An attempt is a whole mission run (60 Hz, up to
  30 min). Each point is tagged with its map, and runs are stretches in one map. Run time is game
  time and stops during loading screens.
  - Measured in-game: a map transition keeps the same pawn, while loading a save creates a new
    one. So a pawn change is a "load", decided by `LoadIsReset`. A save read that was written
    during this attempt at most 8 s earlier means the attempt continues (a trick); anything else
    means a new attempt. The read counts if it came at most 20 s before the loading screen
    appeared (the screen then waits for a key). The reads and writes come from the Steam hooks
    (savefiles); until 2026-11-30 none were seen, so the trail always fell back to the next rule,
    which let an attempt run on into another mission's start save. With no save read seen, fall
    back to the position being back at the attempt start.
  - Mission end: the stats screen opening (LiveSplit's split moment) freezes run time and sets
    `finishTime`. The attempt is closed when the next load starts, or on a pawn change if the
    loading screen was missed.
  - Finished attempts are kept, the last one per starting map (`g_finished`, shared_ptr). Best
    completed runs (`g_best`) are kept per starting point (same start map, start within 2 m,
    same finish map). They're saved to the attempt's mission's `best\` folder when the stats
    screen opens, and loaded lazily per mission and start map. An attempt's mission is
    `CurrentMission()` when it starts. F7 (`StartFresh`) forgets only attempts through this map; best runs stay.
  - Ghost choice (`GhostMode`), applied at attempt start. Auto: best run from the same start,
    else the last attempt from that map, else the last one through it. Last attempt mode.
    File mode: a ghost file of the current mission through this map, pinned while it covers the start map. The
    panel combo lists [auto, last attempt, files]; it rescans the folder when it opens.
  - Blinks are detected every frame from m_bActive + m_BlinkMode. The start is the previous
    frame's feet; the end is where mode leaves 1 (move). They're drawn as a green takeoff ring, an
    orange landing ring and an arrow in the landing color (`world::Arrow`, the head faces the
    camera). The ghost's are the same colors, fainter. The ghost's trail fades from pale to pink
    by its run time. Your trail is white where a blink moved you (`Point::blink`: samples while
    mode is 1, plus the first after; the game's velocity stays near 0 then, so the speed color
    said "slow"). Trail (lines + ghost dot) and blink markers are separate toggles, saved as
    [Trail] Show / ShowBlinks.
  - Entering a map shows a split against the ghost's n-th entry into the same map.
  - The ghost is drawn per map; the ghost dot is at the same run time.
  - Ghost files: `*.ghost`, text v2: `map=` lines, an optional `finish=`, point lines with a map
    index, camera columns (cam xyz, pitch/yaw/roll raw, fov; for future replays) and a blink
    flag (15th column; 14-column files have none), `blink=` lines. Readers skip unknown lines and
    extra columns. Only segments within
    80 m are drawn. Export writes the run just completed (on the stats screen), else the last
    finished attempt, else the current one.
  - The hotkey thread only sets atomic request flags.
- `src/dll/savefiles.cpp`: the game's `Dis*.sav` reads and writes. Saves live in
  Steam Cloud's folder (`userdata\<id>\205100\remote\`, Steam's manifest `remotecache.vdf` has each
  file's size and SHA). The game never opens them itself (CreateFile hooks saw nothing): it goes through Steam's
  ISteamRemoteStorage (v006; pointer at exe 0x13C910C), and Steam opens the files (devlog
  section 21). Its save reader (0x459DBC) calls vtable slots 6 FileExists, 8 GetFileSize, 1 FileRead
  (the writer 0x45A30A: slot 0 FileWrite). All four are hooked (thiscall = `__fastcall` with an
  unused edx): every `Dis*.sav` read and write is logged and queued for the trail (`TakeEvents`),
  and `Serve(slot, bytes)` answers one slot's reads from memory until `StopServing` (ReadSlot
  returns the served bytes too). Nothing on disk changes. Measured: the game also reads
  DisQuickSave.sav by itself (probably after each autosave), and the main menu's Load list and a
  quicksave read all ~40 saves; so a read alone isn't a load.
- Clock hooks use a seqlock: readers never write shared memory. Until the first speed change
  they pass straight through to the real functions.
- `src/dll/practice.cpp`: position save/load via game::CaptureState/RestoreState (same map only).
- `src/dll/pickups.cpp`, `src/dll/triggers.cpp`: world highlights (render thread). Both use
  `game::LevelActors` (the persistent level's and each visible streaming level's actor list,
  native ULevel.Actors TArray at +0x38, checked by Actors[0] == WorldInfo) and classify actors by
  walking Class -> SuperField names (cached per class). Pickups: rescan on a new pawn and every
  1 s; each frame reads flags and location and skips hidden, deleted, being-destroyed or
  flying-to-player ones. Runes = DisAbstractItemPickup whose item is the pawn tweaks' rune item;
  DisStatPickup labels come from m_CurAmmo[8]. Triggers: TriggerVolume (yellow), Trigger (orange
  cylinder), optional Blocking / pain+water / LevelStreaming volumes; shapes from
  BrushAggGeom.ConvexElems transformed by LocalToWorld, diagonals of flat faces dropped, checked
  against PrimitiveComponent.Bounds (falls back to that box). Faint = bCollideActors off (or
  disabled). Optional hidden collision meshes (devlog section 23): invisible walls can be static
  meshes, components of a StaticMeshCollectionActor (cooking merges static meshes into those);
  kept per component when HiddenGame + BlockActors, drawn as the mesh's BodySetup box elements
  (else its bounds) through the component's LocalToWorld. Blocking volumes and hidden meshes
  (invisible walls) are drawn as see-through solid blocks: faces per convex piece (triangles in
  one plane merged), only those facing the camera (all from inside), shaded by a light from
  above; no depth test, it's an overlay (devlog section 24). Settings [Pickups], [Triggers].
- `src/dll/kismet.cpp`: does an actor's Kismet lead to a map change (devlog section 16; render
  thread, called from triggers.cpp's scan).
  - It follows Actor.GeneratedEvents through SequenceOp.OutputLinks, memoized per op.
  - The links it follows itself: remote events (an index per level script, built from
    ParentSequence and SequenceObjects), Sequence ops (into their SequenceActivated events),
    FinishSequence (to the parent's outputs).
  - What counts: PrepareMapChange (MainLevelName), CommitMapChange (a lone commit takes the
    level's single prepared map), NotifyMissionEnd / ShowMissionStats, and ConsoleCommand
    "open <map>".
  - Measured: no trigger volume changes the map. Doors are DishonoredUsableObject +
    DisSeqEvent_Used → Prepare/CommitMapChange. Mission ends are a conversation choice:
    DisDialogOneShot's DisSeqEvent_DialogOutputs.
  - Triggers and volumes count all their events. Other actors (interactables) count only
    SeqEvent_Used, DisSeqEvent_Used, DisSeqEvent_Interact and DisSeqEvent_DialogOutputs, and are
    drawn as a ring at Actor.Location.
  - A conversation is drawn at its speaker's feet instead. It reads DisDialogOneShot.m_MeSpeaker
    +0x254: nickname FName +0, m_pSpawner +8, m_pAttachedActor +0xC, m_pVoiceData +0x10. The
    speaker is found at each scan, in this order:
    - the attached actor, unless it's a spawner (Samuel's is);
    - the DishonoredNPCPawn whose m_SpawnerInfo.m_DialogOneShots (+0xC84, 8-byte entries,
      m_pOneShot +0) has that voice data;
    - DishonoredSpawner.m_SpawnedPawns +0x264 (probably empty for Samuel);
    - the spawner itself.
  - Drawn magenta with "-> <map>"; faint with "(event off)" when every event is off (bEnabled)
    or used up (MaxTriggerCount).
- `src/dll/overlay.cpp` skips all world drawing while `timectl::FastForward()` is on, with a
  FAST-FORWARD banner (devlog section 17).
- `src/dll/noblind.cpp`: naked-asm MinHook detour at 0x6C5C0A that caps the fade overlay alpha
  [ebp-58h]. It runs after the game's own fade logic, unlike the CE table (see devlog section 5).
- `src/dll/determinism.cpp`: research tools, 1.2 only. Hooks appUpdateTimeAndHandleMaxTickRate
  (0x9DDA00, once per frame, game thread) and msvcr90 rand/srand (via the exe's import slots).
  Fixed step = writes GUseFixedTimeStep/GFixedDeltaTime at frame start; the engine then skips its
  limiter, so `timectl::OnFixedFrame` paces, pauses and steps there. Reseed = srand on the game
  thread + GSRandSeed. "Reseed each load" reseeds at load start (the load's first game-thread
  rand, or the loading flag) and at load end. Needed: actors made during the load
  (e.g. DisRatSwarm's first m_FramesUntilDetection) draw random numbers. Lockstep clock
  (`timectl`, fixed step only): the game thread's QPC stands still within a frame and moves one
  step per frame (valve: real time after 0.25 s in one frame), because Arkane's job queue
  (0x937270) runs jobs on a 0.9 ms real-time budget. Measured: hands-off runs identical for 900
  frames (L_TowerRtrn_Yard_P), 2 of 3 for 3438 frames (L_Bridge_Part1a_P); the remaining split
  is an NPC face job a frame early. Measured in every trace pair: the first drift is always one of
  13 rand call sites in 0x9532A0, 0x94ED90 (via appFrand 0x401090, found one stack level up),
  0x93CA80 and 0x93CC70; more rarely others (0x961333, 0xB79064). So while reseed-on-load is on,
  every game-thread rand() call site gets its own sequence (same LCG as msvcr90, keyed by
  return address, plus the caller for 8 helpers such as appFrand 0x40109A; reset at each reseed);
  the face sites stay out of the rand hash (devlog section 20). Also: appSRand
  (0x4010F0, hooked; one GSRandSeed shared by all threads) per call site on the game thread, and
  GSystemSettings.bAllowOneFrameThreadLag (0x13B0ED0+0x70 = 0x13B0F40, read only by the
  end-of-frame sync at 0x9E026F) forced to 0 while the fixed step is on, so rendering never trails
  the game. Measured: same-speed runs match exactly; fast-forward vs normal speed moved a call at
  0xB79064 by a frame. Recordings say `rand=persite srand=persite threadlag=0` (not read back;
  the modes for older recordings are gone). Measured: appSRand's state matches across runs, normal speed vs
  fast-forward matched to frame 14623, and recording vs replay differ only by calls shifting in
  time (0xC921E0, 0xC95266, 0xC9D283 by 12-125 frames). 0xC921E0 is NOT UnrealScript's FRand:
  it's in 0xC92040, a 5-argument C++ function called from 0xC954E0. Real time: replays drop
  fast-forward while `game::PlayerInConversation()` (pawn +0xA24 m_pPlayerMasterFSM -> +0x84
  state class StatePlayerMasterInDialog / InScriptedChoice; voice lines play in real time, and a
  fast-forwarded replay lost Samuel's mission-ending choice) or the stats screen is open. The per-frame trace
  files used to find the drift are gone (devlog section 22); replays use the rand hash.
  [Research] FixedStepFps, Seed, LockstepClock, FixedStepFollowsCap
  (the fixed step uses the engine's fps cap, so fps binds work; 1-1000 fps).
- `src/dll/input_hook.cpp`: hooks the game viewport client's InputKey/InputAxis/InputChar
  (FViewportClient vtable slots 6/8/10) and UWindowsClient::Tick, where a replay injects each
  frame's events through the trampolines. It also hooks GetKeyState/GetAsyncKeyState/GetCursorPos
  (game thread only): a recording notes their answers, and a replay supplies them. A depth counter
  makes only outermost calls count. `PhysicallyDown` reads through the trampoline.
- Input recording and replay, four files sharing `replay_internal.h` (namespace
  `tas::replay::detail`; the rest of TAShonored only uses `replay.h`):
  - `src/dll/replay.cpp`: the mode, the panel's and hotkeys' requests, loading a save
    (`SendLoad`, `PrepareSave`), rewind and the mission-start recording, and the hooks' entry
    points (OnLoadStart/End, OnFrame, OnClientTick, HandleRealEvent);
  - `src/dll/replay_file.cpp`: parsing `.tasinputs` (`LoadRecording`) and the recordings list;
  - `src/dll/replay_recorder.cpp`: writing them (a recording, or a replay's shadow file), the start
    save;
  - `src/dll/replay_player.cpp`: playing back, sync checks, loading screens, take over, held keys.

  Idle / ArmedRecord / Recording / ArmedReplay / Replaying. Frame 0 = the
  first frame after a loading screen (determinism's load-end edge).
  - **Loading screens** (devlog section 19): a recording goes on through them, unless
    `[Replay] ThroughLoads` is 0 (the TAS tab checkbox). Then it ends at the next one.
    - `WriterLoadStart` / `WriterLoadEnd` are shared with the replay's `.part`. The loading
      screen's frames aren't written; `g_frame` continues, and a line
      `load <frame> map= mission= rng=<calls> <hash> slot= key=` marks the first frame after a
      load. It comes before that frame's fps/check lines.
    - A replay follows the file's `LoadMark`s:
      - an expected load (`ReplayLoadStart`, mark at the next frame): every 10 frames it injects
        the mark's key (Pressed+Released) to get past "press any key". After 20 s your keys go
        through too. Measured: that key is often still held after the load (its Pressed came
        during the load, its Released after). If the key's first event after the load is a
        Released or Repeat (`LoadMark::keyHeld`), the last press stays down;
      - a load up to 30 frames before the file's next one (background map loading takes as long
        as the disk): accepted, the skipped frames' key Pressed/Released go in during the load
        (`g_skippedKeyEvents`), and `g_frame` jumps to the mark;
      - a load where the file has none: the replay ends;
      - the file loads but the game doesn't within 30 frames: the replay ends.
    - Recordings: your own key gets past the loading screen and is noted as `key=`.
    - Take over requests wait for the first frame after a load.
  - Arming forces fixed step, lockstep and reseed-on-load; when the recording or replay ends they're
    put back as they were. F8 and the research controls are locked meanwhile. The armed-replay
    line says when TAShonored loads the save itself (`ReplayStatus::loadingSave`).
  - `*.tasinputs` is text (header: map=, mission=, difficulty=, start=, load=, fps=, settings=): per-frame event lines, `keys`/`cursor`/`fps` change lines, and
    a `check` line per frame (pos, vel, yaw, pitch, rand hash; compared exactly), plus `load`
    lines. Unknown lines are skipped.
  - A replay parses on the hotkey thread into a `shared_ptr<const Recording>`, drops all real
    events, and runs each frame at the recorded fps.
  - Every replay also records itself to a `.part` file (deleted without a take over).
    **Take over** (hotkey/panel, or [Replay] TakeOverAtEnd) switches to real input at the next
    frame. The same file goes on and is renamed `rec-…-from<N>.tasinputs`, with a `branch=` line.
    Writing frames 0..N at once could exceed the lockstep valve.
  - When a replay ends or is taken over, `ReconcileHeldKeys` compares the replay's held keys with
    the physical keys and queues the Released/Pressed events (they're recorded after a take over).
    A real Pressed within 5 frames of a synthetic one is dropped.
  - TAShonored's own hotkeys never reach the game while armed or recording.
  - **Start save** (devlog section 13): while armed, `OnLoadStart` reads m_SavegameSlot (the slot
    being loaded) and that file (`savefiles::ReadSlot`, from Steam's userdata\<account>\205100\remote,
    found via the registry; our own reads don't count as the game's). At frame 0 it was a save load
    if that slot's file is the last save the game read through Steam, during the load or 10 s before
    (`savefiles::GameReadSlot`; the old "new pawn" test never worked, all 33 recordings until
    2026-11-30 have save=none); the header gets `save=<slot> <file> <hash>` (FNV-1a 64) or `save=none` (a map
    transition). A kept recording gets a copy `<file stem>-<hash>.sav` next to it (shared by
    recordings of the same save). Replay and Rewind load the recording's slot themselves
    (`PrepareSave`): if the slot holds that hash, as it is; else, if the copy next to the recording
    matches, it's served for that one load (`savefiles::Serve`; ended in `OnLoadEnd`, or in `Tick`
    once the mode isn't ArmedReplay). Otherwise they only arm. "Record from the start of <mission>"
    arms and loads slot 2 + `CurrentMission()`.
  - **Loading a slot** (`SendLoad`, game thread in `OnClientTick`): inject a Pressed + Released key
    event *named* `GBA_QuickLoad`. For a slot other than 13 the binding's Command FString is
    rewritten in place to "Dis_Load <slot>" just before and put back right after (the command runs
    while the Pressed is handled; measured working).
  - **Rewind** (hotkey thread, `TickRewind`): stop, wait for idle, re-parse the file, arm it with a
    pause frame [Replay] RewindSeconds of game time back (per-frame fps from the file), and load
    its save. Replays with a pause frame (also the panel's "Fast-forward
    to frame") run `timectl::SetFastForward` until it, then `timectl::Pause`. Fast-forward also
    covers the quickload fade-out, until OnLoadStart or at most 10 s. Lines in .tasinputs can be
    any length (a frame after a pause had 11,593 chars of mouse-wheel events).
- **Input editor** (devlog section 18).
  - `src/dll/tasinputs_edit.cpp` is the file model, with no game access. It keeps lines per frame
    and a piano roll (held per key column and frame, the mouse axes).
  - Measured format facts:
    - a key press is `K <key> Pressed | C <char>` (lowercase, capital with Shift; shifted digits
      get no C);
    - mouse buttons get `Pressed | Repeat`, then a Repeat every held frame, after MouseX/MouseY;
    - keys lines: held = FF80, bit 0 = toggle, flipping per press.
  - Edits change only what they change: the held bits where the held state changed, and the
    toggle flipped from an added or removed press. The file's reads stay otherwise (they jump at
    a take over).
  - Unedited files are written back byte-identical (CRLF kept). Edited files drop checks from
    `firstEdited` on and get `edit=<source> <frame>`.
  - A `load` line stays with its frame:
    - Insert at that frame puts the new frames before the load;
    - DeleteFrames refuses a range containing one (it returns false);
    - the Sync column shows "load", with the map in its tooltip;
    - the key state starts afresh there, like at frame 0 (`HeldBefore`): a key's first event up
      to the next load says whether it was already down (Released/Repeat = yes), else the reads.
  - `src/dll/keynames.cpp`: the UE3 key name ↔ VK table, shared with replay.cpp.
  - `src/dll/panel_editor.cpp`: the ImGui window, opened by the TAS tab's Edit button. Mouse
    only:
    - paint cells; drag MouseX/MouseY;
    - Insert before / Delete from here;
    - Save as new (`<stem>-edit<n>`, never overwrites);
    - Replay to here = save, select it, pause-at = selected frame, ToggleReplay.
    It's unusable while a fixed-step replay is paused (nothing is drawn).
  - `tools/tasinputs_check` (`TasInputsCheck.exe`, dev only) tests the model on every recording:
    round trip, key reads vs events, edit+undo identity, consistency after edits. `--hold`
    makes one edit to a file.
- `time_control.cpp` fast-forward: no pacing between fixed-step frames. Only replay.cpp uses it;
  live play must never be sped up. It's limited by the game's drawing (1.6-2.1x at 250 fps once our world drawing is skipped). Skipping drawing
  or time dilation would desync.
- While paused in fixed-step mode the game thread is held, so nothing is drawn and the overlay
  (drawn in Present) can't be clicked; hotkeys still work.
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
- Camera: Pawn.Controller +0x26C, PlayerController.PlayerCamera +0x384, CameraCache.POV
  Location +0x330, Rotation +0x33C, FOV +0x348 (static [exe+0xFCC984] = PlayerController).
  Actor.Rotation +0xD0, Physics +0x104 (1 walking, 2 falling). CylinderComponent +0x3E0 →
  CollisionHeight +0x1C4. Map name: GWorld [exe+0xFB7838] → +0x2C0 → +0x314 → [0] → +0x38 = FName index.
  Globals: [exe+0xFB51CC] = GEngine (DishonoredEngine).
- World actors: ULevel.Actors at +0x38 (native; Actors[0] is the WorldInfo), WorldInfo.Outer is the
  persistent level, WorldInfo.StreamingLevels +0x314 (LevelStreaming: LoadedLevel +0x40,
  bIsVisible +0x5C bit 0). Actor flags +0x120 (bHidden 0x2, bDeleteMe 0x8), +0x124 (bPendingDelete
  0x400000, bCollideActors 0x10000000), Tag +0x170, CollisionComponent +0x208. UStruct.SuperField
  +0x44. PrimitiveComponent: LocalToWorld +0x60 (row-vector matrix), Bounds +0xCC (origin,
  extent, sphere radius). BrushComponent.BrushAggGeom +0x1C8 (ConvexElems +0x24; KConvexElem
  0x64 bytes: VertexData +0, FaceTriData +0x18). Trigger.CylinderComponent +0x248
  (CollisionHeight +0x1C4 = half height, CollisionRadius +0x1C8). Actor.Base +0x110 (what it
  stands on), Actor.AllComponents +0x44, ActorComponent.Owner +0x48. PrimitiveComponent +0x114
  (HiddenGame 0x4), +0x118 (CollideActors 0x10, BlockActors 0x40). StaticMeshComponent.StaticMesh
  +0x1DC. StaticMesh: BodySetup +0x88 (AggGeom +0x44, BoxElems +0x50; KBoxElem 0x50 bytes: TM +0,
  full sizes X/Y/Z +0x40), Bounds +0x8C (native, measured), UseSimpleBoxCollision +0xC4.
- Pickups: DisPickup_Base flags +0x384 (being destroyed 0x2, on an NPC 0x4), m_pTravellingTowardPC
  +0x388. DisElixirMana / DisElixirHealth / DisWhaleBoneCharm by class.
  DisAbstractItemPickup.m_pTweaks +0x3B0 -> m_pAbstractItem +0xDC, compared with pawn
  m_pPawnTweaks +0x748 -> m_pRuneItem +0x1E4 (m_pMoneyItem +0x1E0). DisStatPickup.m_CurAmmo[8]
  +0x3B0: bullet, explosive bullet, bolt, sleep dart, incendiary bolt, spring razor, grenade,
  sticky grenade.
- Blink: m_fBlinkDistanceMax +0x90, m_BlinkMode +0xC9 (0 warmup, 1 move, 2 cooldown),
  m_TargetPoint +0x60 (destination), m_TargetingDisplayGroundPoint +0xD0 (ground below it).
  Aiming = m_bActive && mode 0, measured in-game. The indicator component's bAttached stays 0,
  so don't use it. Mode 3 = cooldown after a cancelled aim. m_OriginalActorLocation +0xB0
  (when it's set is unverified; not read any more).
  The blink logic itself is native: the .uc file only declares fields.
- Loading screen: byte at binkw32.dll+0x312F4 (LiveSplit's load remover flag).
- Mission and saves (measured, devlog section 12). DishonoredGameInfo ([exe+0xFDEB08] +0x24):
  m_Difficulty +0x444 (byte), m_CurrentMissionNum +0x448 = the main menu's Missions index
  (0 Dishonored ... 8 The Light at the End; -1 in the menu), m_CurrentChapterTag +0x44C (FName,
  e.g. Chapter4Info_HighOverseer, Chapter4AInfo_OverseersDone in the pub after it). In the
  intermission the number stays at the finished mission; it changes when the next mission's first
  map loads, which also writes its start save. GEngine m_SavegameSlot +0x784 = the slot last
  loaded or written: `Dis_Load` slots 2-10 = DisMission0-8.sav (a mission start loads 2 + N),
  11/12 autosaves (also written at map transitions), 13 quicksave, 14+N = manual save N.
  Mission starts skip the intermission: Dishonored loads into L_Prison_P, Campbell into
  L_Streets1_P's boat cutscene, Boyle into L_Boyle_Ext_P's cutscene. Input.Bindings (PlayerInput
  = PlayerController +0x464, TArray at +0x68, KeyBind 0x18 bytes: Name +0, Command FString +8)
  holds GBA_QuickLoad = "Dis_Load 13".
- Esc menu open: pawn → Actor.WorldInfo +0x160 → WorldInfo.Game +0x410 →
  DishonoredGameInfo.m_pGlobalUIManager +0x41C → m_pPauseMenu +0x2D8 → GFxMoviePlayer.bMovieIsOpen
  (+0xC4 & 1). Run time pauses while the menu is open unless settings.ini [Trail]
  PauseWithMenu=0.
- Mission stats screen: LiveSplit's chain [exe+0xFDEB08] +0x24 (DishonoredGameInfo) +0x41C
  +0x2E0 (m_pMissionStats) → +0xC4 & 1. LiveSplit splits for Mission End the moment the bit gets
  set. It doesn't wait for the load. (1.3+ use +0x2F4 instead of +0x2E0.)
- The log is opened with _SH_DENYNO, so it can be read while the game runs.
- Fade (0x6C5B9A): alpha = clamp(Camera.FadeAmount). At 100% it also sets World+0x184 = 1 if
  Camera+0x3F4 > Engine+0x474 and World+0x180 > Engine+0x478. That flag's meaning is unknown.
- Time/RNG globals: GIsBenchmarking 0x1380974, GUseFixedTimeStep 0x138922C (read, never set),
  GFixedDeltaTime 0x11ED6B0 (double, 1/30 or -FPS=), GDeltaTime 0x11ED6B8, GCurrentTime 0x1389198,
  GSRandSeed 0x13891A8. -FIXEDSEED: srand(0) + GSRandSeed 0 at startup (0x5FF1E0); 0x576F10 also
  reseeds from QPC unless -FIXEDSEED. msvcr90 rand state is per thread (_tiddata+0x14).
- Input: GEngine → GameViewport +0x48C (GameViewportClient). Its FViewportClient vtable is at
  +0x38; slots 6/8/10 = InputKey 0x6BA1F0, InputAxis 0x6BA440, InputChar 0x6C18A0. FViewport* is
  GameViewportClient.Viewport +0x40. UWindowsClient::Tick 0x9C9EA0 delivers all input on the game
  thread: queued window messages first, then mouse polling. Messages are pumped at the end of a
  frame and delivered in the next one. Direct reads every frame: GetKeyState (5 modifiers plus a
  ~100-key scan that releases keys no longer down) and GetCursorPos x3. The loading screen waits
  for "press any key" (bAlwaysAutoStart=false), so input during a load must pass.
- Fps cap: GameEngine bSmoothFrameRate +0x2B8 mask 0x200, MaxSmoothedFrameRate +0x4A8 (float).
- Key binds: your binds come from the profile (OnlineProfileSettings PSI_GBA_*); DishonoredInput.ini
  only has the defaults. A key runs a `GBA_*` alias, and BaseBindings maps that to the real command
  (GBA_QuickLoad = `Dis_Load 13`, a native exec function on DishonoredEngine). Input looks event
  names up in the same binding list, so an event named GBA_QuickLoad quickloads.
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
