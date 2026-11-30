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

## 8. Fixed time step and fixed seed (research, roadmap step 1)

An exact replay needs two things to be the same every time: how long each frame is, and the
random numbers. Unreal Engine 3 has an option for each. The question was whether Dishonored's
build still has them.

**Finding them without source code.** UE3 reads its command line options by name, and names are
text in the exe. TAShonored's scripts search `Dishonored.exe` for the option names (as UTF-16,
the engine's text format), then for code that uses each string's address (a *cross-reference*:
with no ASLR the address appears as a plain 4-byte number in the instruction). A disassembler
(capstone, a Python library) turns those bytes back into instructions. `-BENCHMARK`, `-FPS=` and
`-FIXEDSEED` are all there.

**The time step** (`appUpdateTimeAndHandleMaxTickRate`, 1.2 at 0x9DDA00, once per frame on the
game thread):

    if (GIsBenchmarking || GUseFixedTimeStep)  GDeltaTime = GFixedDeltaTime   // every frame equal
    else                                       GDeltaTime = measured with QPC, then the fps cap waits

- `GFixedDeltaTime` defaults to 1/30 s; `-FPS=N` makes it 1/N.
- `GUseFixedTimeStep` is still read, but nothing in this build ever sets it (no command line
  option). `-BENCHMARK` turns the fixed step on too, but it also changes other things (it
  writes `benchmark.log`, among others).
- So TAShonored writes `GUseFixedTimeStep` itself, at runtime, at the start of a frame
  (`src/dll/determinism.cpp`). That needs no command line and can be switched off again.
- In fixed mode the engine skips its frame limiter and runs as fast as the GPU allows: at 1/60
  per frame and 300 real fps, the game would run 5x too fast. So `time_control.cpp` paces the
  frames instead (`OnFixedFrame`): one frame every `fixedDelta / speed` real seconds. Pause and
  frame advance hold the game thread there, at exact frame boundaries.

**Random numbers.** The game uses two generators:
- `rand()` from the C runtime (msvcr90.dll). UnrealScript's `Rand()` and `FRand()` end up here.
  Its state is per *thread*: each thread has a `_tiddata` block, and the state is at +0x14
  (`srand` writes the seed there; `rand` does `state = state * 214013 + 2531011`). A new thread
  starts at state 1. So reseeding must happen *on the game thread*: TAShonored does it inside its
  per-frame hook, which runs there.
- `appSRand()`, the engine's own, with one global state `GSRandSeed` (0x13891A8).
- At startup, `-FIXEDSEED` calls `srand(0)` and sets `GSRandSeed = 0`; without it both are seeded
  from the clock. A second place (0x576F10) seeds `rand()` from the clock again unless
  `-FIXEDSEED` (or `-BENCHMARK`) was given. When it runs is unknown: the `srand` hook logs every
  call with its caller's address.

**The test.** Two runs from the same load, without touching anything, should produce identical
traces if the game is deterministic. A trace (`traces\trace-*.txt`) has one line per frame: frame
length, `rand()` calls on the game thread and on others, a hash of every game-thread result,
both RNG states, and the player's position, velocity and view. The first line that differs
between two traces shows where the runs part ways.

**First results** (2026-11-28, L_TowerRtrn_Yard_P, the same quicksave loaded twice, hands off, 15 s):
- No `srand` calls at all during the loads. The game doesn't reseed on its own, so the
  0x576F10 clock reseed isn't a problem here.
- **Fixed step works:** 900 frames of exactly 16.666667 ms in both runs, and 15.0 s of real time.
  Without it: 3726 vs 3725 frames, with different lengths from the very first frame.
- **The reseed works**, but it's not enough. With the fixed step, the first frames are identical
  in both runs (same `rand()` count, same results, same states). On frame 3 one run makes 96
  `rand()` calls and the other 95, and from there both generators differ.
- The game thread draws about 5,650 random numbers per *game second* at 60 fps *and* at 250 fps
  (94 vs 23 per frame). So most of them come from something time-based (a fixed-rate update, or
  spawn rates), not from something that runs once per frame.
- The player stood still, so the position columns can't show the split yet.

**Second run: who calls `rand()`.** Each trace line now lists the callers by *return address*
(where `rand()` goes back to, inside the calling function). The first difference is on frame 2,
at 0x401967: two calls in one run, one in the other. That address is inside a tiny shared helper,
UE3's `appRandHelper(N)` at 0x401940 (a random whole number below N). Two more helpers show up
the same way: `appFrand()` at 0x401090 (a random fraction 0..1) and `VRand()` at 0x402240 (a
random direction, 3 calls). Lots of systems use these, so the helper's own address doesn't say
who wanted the number.

**Climbing the call stack.** Most functions start with `push ebp / mov ebp, esp`. After that,
`[ebp]` holds the caller's `ebp` and `[ebp+4]` the address to return to in the caller: a linked
list through the stack, the *frame pointer chain*. Following it two steps from our hook gives
the helper's caller and the one above. Each pointer is checked to lie inside the thread's stack
(from the TEB, the per-thread info block at `fs:[0]`), so a function that uses `ebp` for
something else can't crash the walk. A function with inline `__asm` always gets a standard frame
from the compiler, which is how the hook knows its own `ebp`.

**Third run: it's the rats.** The first difference (frame 3) is `appRandHelper` called from
0xC784D1, inside a virtual function at 0xC78450. Functions have no names in the exe, but their
*field offsets* give them away: it reads `+0x294` (a float it adds the frame time to), `+0x2B0`
(a counter), `+0x2E4` and a pointer at `+0x310` whose target has ints at `+0xBC` and `+0xC0`.
Searching the reflection dump for a class with exactly those fields finds one: `DisRatSwarm`
(`m_fTimeSinceSpawn`, `m_FramesUntilDetection`, `m_HiddenRatCount`, `m_pTweaks`), with
`DisTweaks_RatSwarm.m_PawnDetectionCheckFrameInterval` / `...Randomness`. So the rat swarm's tick
counts frames down to its next "is a pawn nearby?" check, then picks the next gap as
`interval + random(randomness)`.

In one run a swarm made its check one frame later. Its *first* countdown is set in another
function (0xC6C8xx, the swarm's setup), and that one never shows up in the traces: it runs
during the load, before the reseed at the end of the loading screen. So it draws from whatever
state the previous play left behind. Fix to test: reseed when the loading screen *starts* too
(or at the load's first `rand()` call, whichever comes first), and log how many random numbers
each load uses. Two loads of the same save should then match.

**Fourth run: identical.** Both loads drew exactly 1484 random numbers on the game thread, with
the same results hash (FD86485C). The two 15 s traces after them match on every game-thread
column for all 900 frames: frame lengths, `rand()` counts, results hash, both RNG states, the
callers, and the player's position and view. 84,820 random numbers, all equal. Only the other
threads' `rand()` counts differ (audio and the like), and so far they don't leak into the game
thread.

So with the fixed time step plus a reseed at the start and end of each load, Dishonored 1.2
repeats itself exactly, *at least while nobody touches anything*, in one spot of one map. Still
open: runs with input (that needs input recording and replay first), longer runs, other maps,
and whether the other threads (PhysX, AI pathing, audio) ever feed back into the game.

**Fifth run: 60 s in L_Bridge_Part1a_P.** The loads matched again (495 calls, same hash), and the
traces match for 147 frames. On frame 148 a batch of 10 random numbers comes one frame later in
one run. The call stack leads to code whose neighbouring strings are `eye_R_jnt`,
`EyeControl_Left`, `BlinkBlender` and `Blink`: an NPC's *face* animation (eye blinks and eye
movement), part of Arkane's own character component system (`ArkCpntType_Locomotion`,
`ArkCpntType_FaceTo`, `ArkCpntType_Lookat`). The batch is one of seven command types in a queue
that this component works through every frame, so the real question is why a command arrived a
frame later, and the `rand()` stacks can't show who queued it.

Face animation is the kind of thing an engine only updates while the character is *on screen*,
and "was it drawn last frame" is set from the rendering thread, which runs on its own schedule.
That would explain a one-frame wobble. Test: the exe still honours `-ONETHREAD`, which skips
starting the rendering thread (`if (GIsClient && !ONETHREAD && cores > 1) StartRenderingThread()`
at 0x9E34E5), so drawing happens on the game thread, in order. If the traces match with it, the
rendering thread's timing is the cause.

**Sixth run: not the rendering thread.** With `-ONETHREAD` (checked in the game's command line)
three runs still split on the same face batch: at frame 148 in one run, 149 in the others, and
two of them a frame apart again at frame 1103. Run 1 even matched the earlier *threaded* run A
for 418 frames. So the batch lands on one frame or the next whether the rendering thread exists
or not.

**The real cause: a job queue on a time budget.** A wobble of exactly one frame, either way,
points at code that reads the real clock. The face code's neighbourhood has one function that
calls `QueryPerformanceCounter` twice (0x937250). It works through a queue of jobs and, before
each one, checks the time: `budget = 0.0009 - (now - start)`, and it stops when the budget runs
out. That's *time slicing*: at most 0.9 ms of jobs per frame, however many that turns out to be.
On a fast frame one more job fits, and the face command behind it runs a frame earlier. No seed
can fix that, because the deciding input is the CPU's speed at that moment.

**Fix: a lockstep clock.** While the fixed step is on, the game thread's
`QueryPerformanceCounter` (through our clock hook) stands still during a frame and moves exactly
one fixed step between frames. The job queue then always sees 0 ms used, so every run does the
same jobs per frame (it still has its own maximum job count). Other threads keep the normal
clock. A clock that never moves would hang any code that *waits* for time to pass, so after
0.25 s in one frame (a load, say) real time runs on from where it stood, and the next frame never
starts below a value already handed out. The panel has a checkbox for it ("Lockstep clock"), on
by default, `[Research] LockstepClock`.

**Seventh run: better, not perfect.** With the lockstep clock, two of three 60 s runs matched
for 3438 frames (57 s); the third still had the face batch a frame early, at 148. (One run's
camera pitch moved by 10 units at frame 587: a touched mouse, not the game.) Best guess: the job
queue is already in a different state when the load ends, because the load is one long
game-thread "frame" (~2.5 s) and the lockstep valve hands it real time after 0.25 s. The queue
(0x937270, called from 0x93AAD7) keeps its jobs at `+0x1C` (count at `+0x20`), takes them from
the end, stops when a job reports it isn't done, and refills from a pending list at `+0x4`.

**Where this was left (2026-11-28).** Good enough to build input recording and replay on:
fixed step + reseed at load start and end + lockstep clock. The remaining split moves one NPC's
eye-blink job by a frame. That changes every random number after it, but so far not the
player. If replays drift, the traces show where, and this queue is the first suspect.

## 9. Input recording and replay (milestone 5)

**Where input enters the game.** Every device ends up in the game viewport client's three C++
input functions: `InputKey` (a key name like `SpaceBar` plus Pressed / Released / Repeat),
`InputAxis` (a name like `MouseX` plus an amount) and `InputChar` (typed text). The viewport
client is an UnrealScript object (`GEngine.GameViewport`) that also implements the C++ interface
`FViewportClient`, so it has a second vtable pointer at +0x38. Its slots 6, 8 and 10 are the three
functions (0x6BA1F0, 0x6BA440, 0x6C18A0). They were picked out by the size of their arguments: a
function's `ret N` says how many bytes of arguments it removes from the stack (InputKey and
InputAxis take 7 four-byte values, `ret 1Ch`; InputChar 3, `ret 0Ch`).

**What the probe saw** (a logging-only build, 2026-11-28):
- Every event arrives on the game thread, *inside* the engine's tick, after our frame hook. They
  all come from one function, `UWindowsClient::Tick` (0x9C9EA0, called by the engine's tick as
  `GEngine.Client->Tick(DeltaTime)`). It first works through queued window messages (keys, mouse
  buttons, typed characters, 0x9C990E), then polls the mouse (0x9C9F0A): movement as whole
  mouse counts (`MouseX 14`), the wheel, and a `Repeat` every frame while a mouse button is held.
- The Windows message pump runs at the *end* of a frame. Its key messages are only queued there
  and handed to the game in the next frame's tick. So an event belongs to the frame whose tick
  delivers it, and that's how a recording labels it.
- Mouse movement only comes when it's not zero. Keyboard auto-repeat shows up as `Repeat` events
  at Windows' own repeat rate.
- **The game also reads the keyboard directly**, which a replay has to cover too. Every frame,
  `GetKeyState` is called for 5 modifier keys (0x9C459F to 0x9C45C8), about 100 more times in
  a scan of held keys (0x9C7694, next to the code that makes the held-button `Repeat` events), and
  twice more (0x9C76B0/0x9C76D1). `GetCursorPos` is called 3 times a frame (0x9C35F3/3623/3653).
  So a recording also stores, per frame, which keys those reads saw as held and where the cursor
  was, and a replay answers those reads from the recording.

The probe also confirmed the plan's frame layout: the engine's frame hook (section 8) starts each
frame, input arrives during that frame's tick, and a replay hands the recorded input over at the
start of `UWindowsClient::Tick`, exactly where real input would arrive.

**A hang, and why.** The first recording build froze the game at the end of a load. The plan
had been to block all input from the start of a load to frame 0, so that recording and replay
see the same thing. But Dishonored's loading screen waits for "press any key" once the level is
loaded (`bAlwaysAutoStart=false` in `DishonoredEngine.ini`, with only the main menus in
`MapsToAutoStart`). The loading flag stays set until that key arrives, so the key was blocked,
and the game waited forever. Input during a load now always goes through. Frame 0 comes after
that key press, so it isn't part of a recording anyway.

**Recording and replay work (2026-11-28).** Two recordings in `L_Pub_Day_P` (the Hound Pits
intermission): 8968 and 6530 frames of real play, including blinks, floor clips, slip clips,
cutscenes and fps binds. Both replays from the same quicksave kept the player exactly in sync,
to the last bit, on every frame to the end. The random numbers drifted partway through both
(frame 1778 and frame 5279), the known face-animation wobble from section 8, and it never reached
the player. The loads matched too: 366 random numbers and the same hash each time.

How a replay works, briefly:
- It reads the file on the hotkey thread (not the game's), turns key names back into FName
  indices (`game::FindName`, which reads the engine's name table once) and hands the result to
  the game thread as a `shared_ptr` to a const object.
- At the start of `UWindowsClient::Tick` each frame it calls the original viewport-client
  functions with that frame's events, and drops all real ones.
- The game's own `GetKeyState` and `GetCursorPos` calls are answered from the recording.
- Each frame runs at the fps the recording says (an fps override in `determinism.cpp`).
- At each frame's start it compares the player with the checkpoint. Positions are compared
  exactly, because a deterministic replay doesn't drift at all.

**A clamp that was wrong.** The fixed step had a 10 fps minimum, so the 2.46 and 5 fps binds
were recorded and replayed as 10 fps. That's consistent between record and replay, but not what
the real game does with those binds, and low-fps tricks depend on it. The minimum is now 1 fps.

**Take over (step 6, 2026-11-28).** Replay to frame N, then keep
playing yourself; the result is a new recording (`rec-<date>-<time>-from<N>.tasinputs`) whose
first N frames are the replay's.
- *Why every replay writes a file.* The obvious way would be to write frames 0..N-1 out at the
  moment you take over. For a long recording that's tens of megabytes of text in one frame,
  easily more than 0.25 s. That's the lockstep clock's valve (section 8): real time would leak
  into the game's job queue on exactly that frame, and the new file might not replay the same.
  So a replay records itself as it plays, through the same code as a recording: the events it
  hands over, the key and cursor answers, this run's checkpoints. The file is a `.part` (not in
  the panel's list). Taking over only switches where the input comes from, and the file carries
  on. Without a take over it's deleted. A nice side effect: the checkpoints are this run's, so
  the new file replays consistently even after RNG drift.
- *Frame boundary.* Pause holds the game thread at the very start of a frame, before the replay
  code runs. So "paused at frame N, Take over, step" makes N+1 the first frame of your input.
- *Held keys.* During a replay the game never sees your real key presses. When control comes back,
  TAShonored compares the keys the replay holds with the ones you physically hold. Those are read
  through the `GetAsyncKeyState` trampoline, because the hooked one would answer with the replay.
  It then sends the missing Released / Pressed events, and records them. So you can hold W while
  paused, take over, and W is held on the first live frame. The same fix runs when a replay just
  ends (step 5's open point).
- *The double press.* A key pressed while paused is still waiting in Windows' message queue (the
  game thread isn't pumping messages). One frame after our Pressed, the game's own Pressed
  arrives. UE3's input code would ignore it, but to be safe a real Pressed within 5 frames of ours
  is dropped.
- *Take over at the end* (panel checkbox, `[Replay] TakeOverAtEnd`): a replay that reaches its last
  frame keeps recording your input. For editing a file by hand, replaying it and playing on.

**Take over, tested (2026-11-28, L_Tower_P).** Six branches, taken over mid-replay (paused, then
resumed) and at the end. Branches of branches work too. Of four replays of branches, three stayed
in sync to the end, and the fourth is the drift case below. The
log shows each take over releasing the keys the replay held (Shift, Space, the right mouse
button). In the "hold W, pause, take over" test nothing had to be pressed: the replay had pressed
W itself at frame 18 and never let go, so the game already held it.

The real test came next: take over while standing still, holding W during the pause. The log
says "released S; pressed W" at the take over, and 15 ms later "Dropped a second press of W": the
W from Windows' queue, one frame after ours, as expected. The checkpoints show the player turning
from walking backwards (S) to forwards within a few frames. Replaying that branch from the right save stayed in sync for all 4975 frames. (The first
try loaded a save in another map: the replay warned and was out of sync from frame 0, as it
should be.)

**The drift reached the player once.** One branch, replayed, went out of sync at frame 5482:
position exact, camera pitch -5273 instead of -5274. The traces of the run and its replay show
the sequence:
- The random numbers had drifted from frame 1103 on (the face-job wobble from section 8).
- On frame 5478 the player landed from a jump at the 2.46 fps bind. After that the camera moved by
  itself for a few frames, with no mouse input.
- On frame 5480 one random-number call (from 0xC921E0) came in the recorded run but not in the
  replay. Two frames later the pitch was 1 apart.

So the drift isn't always harmless: something on the camera (probably a landing camera shake)
draws random numbers, and with the drift it got different ones. The rand() generator itself
always gives the same sequence after a reseed. A "drift" only means a different caller got a
given number, which is why the two runs' hashes can match again on frames apart. The fix is
still the job queue (section 8). Until then, a replay can drift after a big landing.

## 10. Rewind (roadmap step 5)

The game has far too much state to snapshot, so rewind works the way PC TAS tools do it: load
the save the recording started from, replay its inputs up to an earlier frame, and pause there.
From there you can step, watch or take over. Replay and take over (section 9) already did all of
that by hand; rewind just puts it on one key:
- **Rewind** (hotkey or panel, while recording, replaying or idle) stops what's running, arms a
  replay of that recording, and sets it to pause `[Replay] RewindSeconds` (default 2) of *game
  time* before where you were. It counts back frame by frame with the recording's own fps, since
  fps binds make frames different lengths. Then it makes the game quickload.
- **Quickload.** The first build read the quickload key from `DishonoredInput.ini`. That file had
  F9, but F9 wasn't the owner's quickload key. The ini only holds the defaults; your own binds come
  from your profile (`OnlineProfileSettings` has a `PSI_GBA_QuickLoad` entry). The game's bindings
  work in two steps:
  - your key runs the command `GBA_QuickLoad`;
  - that's the name of another binding (`BaseBindings`) whose command is `Dis_Load 13`, a native
    exec function of the engine (save slot 13).
  The input code looks a key event's *name* up in that one list of bindings. So TAShonored sends
  an event named `GBA_QuickLoad` (a Pressed and a Released, like recorded input), and that runs
  `Dis_Load 13` whatever key you use. If the recording didn't start from the current quicksave,
  the replay warns and is out of sync from frame 0. The loading screen still waits for "press any
  key".
- **Fast-forward** up to the target: `time_control` stops pacing the fixed-step frames, so each
  one starts as soon as the last is done. The game's own clock still moves one fixed step per
  frame, so nothing in the game sees a difference. It can't skip *drawing* frames, though. What's
  drawn feeds back into the game: characters on screen animate differently from ones off screen
  (UE3 skips animation updates for meshes that weren't rendered). So fast-forward goes only as fast
  as the PC can render uncapped. The log says how fast it got. Fast-forward only runs during a
  replay, before its target, so live play can never be sped up.
- The panel also has **Fast-forward to frame N** for a normal replay: a slider over the
  recording's length plus +-1/+-10 buttons. The panel only gets the mouse, so you can't type a
  number.

**First test (2026-11-28).** Rewind while replaying works, including a second rewind from the
paused target. "Fast-forward to frame" works. Results:
- **Fast-forward speed:** 288-371 frames per second, so 1.2-1.5x for 250 fps recordings. That's
  as expected, since drawing each frame is the limit. LiveSplit's 10x cutscene speed-up is no way
  around it: that one is *time dilation* (the world speed value). Each frame then covers 10x
  the game time, so movement and physics take bigger steps, and a replay would be out of sync at
  once. Cutscenes are scripted, so it doesn't matter there.
- **The quickload key was wrong** (see above).
- **A recording that couldn't be read back:** one frame right after a pause had over a thousand
  mouse-wheel events (11,593 characters on one line), probably a scroll-wheel jump bind used
  during the pause. The reader cut lines at 8,192 characters. It now reads lines of any length.
- **Shift + Delete didn't step.** Hotkeys needed their modifiers to match exactly, so with Shift
  held (sprint), Delete wasn't the Step key any more. Now extra modifiers are ignored, unless
  another binding on the same key names them (End vs Ctrl+End).
- **The panel can't be clicked while paused in fixed-step mode.** That's not because of the
  hooks. Pause holds the game thread at the start of a frame, so the rendering thread gets nothing
  to draw, and nothing calls `Present`. The overlay is drawn and reads the mouse inside `Present`,
  so it stands still too. Each frame step draws one frame, so a click held during a step gets
  through. (Outside fixed-step mode, pause just stops the clock, the game keeps drawing, and the
  panel works.)

**Second test: rewind works end to end.**
- The `GBA_QuickLoad` event starts the load 0.16 s after the key.
- Rewind from a replay (frame 2002 back to 1502) fast-forwarded at 388 frames per second and
  paused on 1502. Taking over there released D and S and pressed W.
- Rewind from that branch while recording (2945 back to 2630) went the same way at 419 frames
  per second. Every replay stayed in sync.
- One rewind took 6.5 s before the loading screen appeared: the speed was at 25%, so the game's
  fade-out before a quickload ran in slow motion too. Now a rewind fast-forwards from the
  quickload until the loading screen appears (at most 10 s, in case no load comes).

## 11. A tidier panel, and settings you can change in the game

The panel had grown one section per milestone into one long column. It's now a status line
(version, fps, map, speed, REC/REPLAY) and three tabs: **Practice**, **TAS** and **Settings**. Most
people who practice never need the TAS tools, so those sit in their own tab, and the engine
timing switches (which recording turns on by itself anyway) are under a closed header there.
Things that only matter while working on the tool (overlay ms, rand() counts, traces) moved to
Settings → Developer. Lines that said nothing useful most of the time ("Regen idle", "Blink idle")
are gone; they only appear while something is happening.

The code followed the same split: `overlay.cpp` keeps the frame plumbing (ImGui setup, mouse,
world drawing, watermark, the tab bar), and each tab has its own file (`panel_practice.cpp`,
`panel_tas.cpp`, `panel_settings.cpp`). The functions were moved, not rewritten.

**Settings while the game runs.** Until now settings.ini was read once at startup. Now each
module has setters that apply a value at once and write it to the file
(`WritePrivateProfileStringW`). Two things to know:
- The panel gets the mouse but no keyboard, so you can't type a number. Number settings are
  sliders, and they only hand the value over when you let go. Otherwise dragging would rewrite
  settings.ini on every frame.
- Writing a line replaces it whole, so a `; comment` after the value disappears.

**Rebinding hotkeys safely across threads.** Three threads look at the bindings: the hotkey thread
(every 5 ms), the render thread (to show "[F7]" in the panel) and the game thread (to keep our keys
out of recordings). That was safe only because bindings never changed. A key plus its modifiers now
fits in one 32-bit number (key code in the low byte, a bit each for Ctrl, Shift and Alt), stored in
a `std::atomic<uint32_t>`. Any thread can read it whole, and a change is one write, so no lock is
needed. The text "Ctrl+End" is built from that number when it's shown. Capturing a new key happens
on the hotkey thread: the panel only says which action is waiting. Keys that were already held when
the capture started (like the click on *Set*) don't count, and after the capture every action
treats the key as already held, so the new key doesn't fire straight away. A counter goes up on
every change, which tells replay.cpp to rebuild its cache of "keys that are ours".

**Traces are off by default.** Each recording and replay reseeds the random numbers at every load,
and until now every reseed also started a trace: a file in `traces\`, plus a stack walk on every
random number the game thread drew for the next 15 s. Replays don't need any of that. They compare
the hash of the random numbers, which is kept whether or not a trace runs. The trace is for
finding what still drifts (section 9), so it's now a Developer switch, and before a public release
it should be compiled out.

**Tested (2026-11-28):** all three tabs, rebinding (including Esc to cancel, and the key surviving
a reload), the saved display switches and trail toggle, the no-blind slider, and a recording plus
replay that stayed in sync with no trace file. Overlay time went from 0.77 ms to 0.18 ms per frame,
mostly because fewer widgets are drawn.

## 12. Recordings and ghosts sorted by mission

Recordings only replay in the map (and from the save) they were made in, so a flat folder of
`rec-…` files got confusing fast. They now go to `replays\<mission>\<map>\`, ghosts to
`ghosts\<mission>\`, and the panel only offers what fits where you are.

**What the game says about missions.** A logging build wrote the mission and save fields at
every load start and end, while the owner loaded mission starts, walked through transitions and
quickloaded:
- `DishonoredGameInfo.m_CurrentMissionNum` is the index in the main menu's Missions list:
  0 in the prison (Dishonored), 1 in L_Streets1_P (Campbell), 4 in L_Boyle_Ext_P (Boyle), -1 in
  the menu.
- In the intermission the number stays at the mission just finished. In the pub after Campbell
  it says 1 (and the chapter tag says `Chapter4AInfo_OverseersDone`). It becomes 2 only when
  House of Pleasure's first map loads, and that's also when the game writes House of Pleasure's
  mission-start save.
- `DishonoredEngine.m_SavegameSlot` is the slot last loaded *or written*. A mission start loads
  slot 2 + N (3 for Campbell, 2 for Dishonored, 6 for Boyle), a quickload 13, the manual save
  "Dishonored10" 24. Map transitions write the two autosave slots (11, 12) in turn.

**Which mission an intermission belongs to.** The game files it under the mission before, but
LiveSplit's splits (and the save menu) count it toward the mission after: the split for Campbell
starts when the prison's stats screen closes. The tool follows the runners' view, so
`game::CurrentMission()` is:
- the map's own mission, for maps that are only in one mission (a small table in game.cpp);
- in a hub map (the pub at any time of day, the Outsider's dream), the game's number + 1.

The first build used the game's number directly and filed two pub recordings under Campbell; the
owner's LiveSplit remark is what caught it.

**Moving the old files.** At startup, recordings in the old flat folder are moved by their `map=`
line, and ghosts by their start map. A hub map alone can't tell the mission, so those go to
`Other`. New recordings also get `mission=` and `difficulty=` lines, and a replay warns if the
recording is from the same map in another mission (the pub, again).

**A replay from a different save.** The owner recorded from an autosave in the pub, which the
game then overwrote, and replayed the recording from a manual save made at the same spot. The
player stayed exactly in sync for all 13,460 frames, although the random numbers differed from
frame 20 (a different save holds a different world). The camera pitch was 1 unit off (1/65536
of a turn) from frame 827: probably the camera shake from section 9. The panel called that
"DESYNC (player 0.0 units off)", which hid what differed. Now the replay keeps comparing after the
first difference, and the panel tells the player (position, velocity: red, how far off now and at
most) from the camera alone (yellow, in rotation units and degrees).

## 13. Recordings that know their save

A recording only replays from the exact save it was made from. Until now that was the quicksave,
which changes all the time, so recordings stopped working after the next F5. Mission-start saves
(the main menu's Missions list) are more stable, and the same for everyone who got to the mission
the same way.

**Which save was loaded.** Section 12 showed that `m_SavegameSlot` holds the slot being loaded
when a load starts. So while a recording or replay is armed, TAShonored reads that slot's file
when the load starts. The game's own file reads never showed up in the CreateFile hook, so it
finds the folder itself: Steam's install path from the registry, then
`userdata\<account>\205100\remote`. Its own reads are marked (a `thread_local` flag) so the
attempt logic doesn't mistake them for the game's. At frame 0 one more check: a save load creates
a new player pawn, while a map transition keeps it (section 6). Only a real save load counts.

The recording's header then says `save=3 DisMission1.sav 1A2B…`: the slot, the file and a hash
of its contents (FNV-1a, 64 bits). A copy of the save goes next to the recording, named after its
hash, so recordings from the same save share one copy.

**Loading a slot from code.** Rewind already made the game quickload by sending a key event named
`GBA_QuickLoad`, a binding whose command is `Dis_Load 13`. Another slot has no binding of its own.
Instead TAShonored rewrites that binding's command string in memory, into the string's own buffer
("Dis_Load 4" is no longer than "Dis_Load 13", so nothing needs allocating), sends the event, and
puts the string back straight away. The command runs while the key event is handled, so the change
lasts one moment and is never saved anywhere. Tested: the next load started from the right slot,
and the owner's own quickload key worked as usual afterwards.

**What uses it:**
- *Record from the start of <mission>* arms a recording and loads slot 2 + mission.
- *Replay* loads the recording's slot itself, if the file there still has the recorded hash.
  If not, it only arms and says why: the save has changed, or the recording starts at a map
  transition.
- *Rewind* loads the recording's own save instead of always the quicksave.

**Tested (2026-11-28):** a recording from Campbell's mission start, a quicksave elsewhere, then
Replay: it loaded the mission start by itself and stayed in sync. Rewind from it worked the same
way.

**Does recording write to disk every frame?** (The owner asked.) No. `fprintf` fills the C
runtime's buffer in memory. Once a second `fflush` hands it to Windows, which also only puts it in
its file cache (RAM) and writes it to the drive later on its own threads. Keeping everything in
memory until the end would gain nothing measurable, and a crash would lose the whole recording
instead of the last second. Recordings are about 150 bytes per frame (2 MB for 13,000 frames).

## 14. Pickups and triggers in the world

Two highlights drawn through walls, like the trail:
- **Pickups:** a colored dot, label and distance on each mana and health potion, rune, bone charm,
  grenade, spring razor and bullet or bolt pickup.
- **Triggers:** wireframes of trigger volumes and triggers, the invisible shapes that start
  cutscenes, conversations and map changes. Optionally also blocking volumes (invisible walls),
  pain and water volumes, and level streaming volumes.

**Finding the actors.** Everything placed in a map is an actor in a level's actor list. That list
is native C++, so the reflection dump (section 3) doesn't show it. UE3's level class starts with
it, right after the object header (+0x38), and keeps the level's WorldInfo as its first entry, so
"entry 0 is the WorldInfo" checks the guess every time. A map is split into a persistent level
plus *streaming levels*: chunks the engine loads and unloads as you move, without a loading
screen. (A level streaming volume is a region that says "while the player is in here, keep these
chunks loaded".) Most actors live in those chunks, so the list covers the persistent level and
every visible streaming level. In the Overseer's office that's about 2,000 actors, 83 of them
pickups.

**What kind of actor is it?** Every object points to its class, and each class to the class it
extends (`SuperField`). Walking up that chain until a known name appears (`DisElixirMana`,
`DisStatPickup`, `TriggerVolume`...) works for subclasses too. The answer is cached per class.
- Runes and coins are the same class (`DisAbstractItemPickup`). They differ in the item they
  give, which is compared with the rune item named in the player's own settings.
- Ammo pickups carry their contents in `m_CurAmmo[8]`, one count per ammo type, so the label can
  say "Bolts 3, Sleep darts 2". Grenades and spring razors are ammo types too.
- A picked-up item is hidden, deleted, or flying into your hands (`m_pTravellingTowardPC`) and
  isn't drawn.

The list is read again after each load and every second (pickups dropped by NPCs). Each frame only
the pickups found are read: a few hundred small reads.

**Drawing a volume's real shape.** A volume's collision is a set of convex hulls (`BrushAggGeom`):
corner points plus triangles, in the volume's own coordinates. The component's `LocalToWorld`
matrix (position, rotation, scale in one 4x4 matrix) turns them into world positions. Unreal
multiplies a row vector by the matrix, so a point's world position is x times the first row, plus
y times the second, plus z times the third, plus the fourth. Drawing every triangle edge would
show a diagonal across each face, so an edge between two triangles facing the same way (normals
almost equal) is left out. As a check, the hull's bounding box must match the one the engine keeps
for the component; otherwise that box is drawn instead. In testing every hull matched, and the
triggers lined up with where their events fire. Triggers (the actor class, not the volume) are
cylinders: their `CylinderComponent` has a radius and a half height.

**A C++ trap met on the way:** `std::vector<Vec3> vertices(size_t(count));` doesn't make a
vector. C++ reads it as the declaration of a function named `vertices` that takes a `size_t`
parameter called `count` (the "most vexing parse"). `static_cast<size_t>(count)` (or braces)
makes it an expression again.

**The engine's own debug drawing** (`show VOLUMES`, `show COLLISION`) did nothing in the console.
It's most likely compiled out of the shipped game, so the tool draws everything itself.

Still to do: marking the triggers that lead to a map change. That means following each trigger's
Kismet events (`GeneratedEvents`, `OutputLinks`) to a `SeqAct_PrepareMapChange` or
`SeqAct_CommitMapChange`.

## 15. Making the trail cheaper to draw (measured)

The overlay's cost per frame is shown in Settings → Developer, now split into the trail, pickups,
triggers and the panel, so an optimization can go after what's actually slow. Measured in the
Hound Pits intermission, after a few minutes of running loops around one small area. That's the
worst case: thousands of trail points, all within the 80 m draw distance.

1. **Before:** looking at the trail cost 0.75–1 ms more than looking away, at 150 s.
2. **Chunks:** points are kept in chunks of 256 with a bounding box, so a chunk out of range is
   skipped without reading its points. That helps long attempts across a big map, but not this
   case, where everything is in range.
3. **Fewer, longer lines:** points 1/60 s apart are often 1–3 pixels apart on screen, and each
   ImGui line costs the same however short it is. A line now runs from the last point drawn to the
   first point at least 3 px away from it on screen. Lines entirely off one side of the screen are
   skipped. Total 0.9 ms, but now *cheaper* when looking at the trail than away from it, which
   pointed at the next cost.
4. **Behind the camera:** every segment behind you still went through the line-clipping routine,
   which projected both ends again only to draw nothing. Now a segment with both ends behind the
   camera, or a whole chunk whose box is behind it, is skipped. A box is behind the camera if even
   its farthest point along the view direction is: the center's distance plus each half size
   times how much that axis points forward.

**Result at 180 s, looking at the trail:** overlay 0.63 ms, of which trail 0.51, pickups 0.01,
panel 0.03. The game stayed at its 250 fps cap. What's left is drawing the lines that really are
on screen.

## 16. Which triggers change the map (Kismet)

The Triggers highlight now draws the triggers that lead to a map change in magenta, labeled with
the map (`TriggerVolume_3 -> L_PrsnSewer_P`). It also marks the things you *use* to change the map,
such as doors and boats, with a magenta ring. (`src/dll/kismet.cpp`)

**Kismet** is UE3's visual scripting. A level designer wires boxes together: an *event* ("the
player touched TriggerVolume_3") to *actions* ("play this cutscene", "load that map"). In memory
each box is an object, a `SequenceOp`, and its `OutputLinks` list the boxes it fires next. An
actor's own events are in `Actor.GeneratedEvents`. So the question "does touching this trigger
change the map?" becomes a graph search:
- start at the trigger's events and follow every output link;
- if the search reaches `SeqAct_PrepareMapChange` (it names the map, `MainLevelName`),
  `SeqAct_CommitMapChange` (switch to the prepared map), Dishonored's `DisSeqAct_NotifyMissionEnd`,
  or a console command `open <map>`, it's a map change.

Three kinds of links don't go through `OutputLinks`, so the search handles them itself:
- **Remote events:** `SeqAct_ActivateRemoteEvent` fires every `SeqEvent_RemoteEvent` with the same
  name, in any loaded level. To find those, each level's whole script is indexed once: climb
  `ParentSequence` from any event to the top, then walk `SequenceObjects` down through every
  script inside it.
- **Scripts inside scripts:** a `Sequence` box is entered through its `SeqEvent_SequenceActivated`
  inputs, and `SeqAct_FinishSequence` inside it continues at the Sequence box's own outputs.
- **Prepared elsewhere:** if a chain only commits (the map was prepared earlier, for example when
  the level started), the label takes the map its level's script prepares, if there's exactly one.

A level has thousands of boxes, and many triggers share chains. So the search keeps its answer
for each box (*memoization*): a box shared by twenty triggers is only followed once. Kismet
graphs can loop, so a box that's already on the current path counts as "leads nowhere" for that
path.

**Switched off.** Kismet can switch events on and off (`bEnabled`), and an event can be limited to
firing N times (`MaxTriggerCount`). A map change whose events are all off or used up is drawn
faint and labeled "(event off)": it shows which triggers only come alive after something else
has happened.

**Interactables.** For an actor that isn't a trigger or volume, only its "used" events count
(`SeqEvent_Used`, `DisSeqEvent_Used`, `DisSeqEvent_Interact`) and conversation choices
(`DisSeqEvent_DialogOutputs`). Otherwise an NPC whose death starts a cutscene that ends in a map
change would be marked too. An actor that has another kind of event leading to a map change gets
a log line instead, so the list can be checked.

**What the game really does** (tested 2026-11-28: Coldridge, the sewers, the Outsider's dream,
the pub, Campbell's streets and the Overseer office). The map packages aren't decompiled, so this
was unknown before:
- **No trigger volume changed the map** in any of those maps. Every map change is something you
  use: a door or hatch (`DishonoredUsableObject`), whose `DisSeqEvent_Used` leads to
  `SeqAct_PrepareMapChange` and `SeqAct_CommitMapChange`. In Campbell's streets that's eight
  doors: to the Overseer office, Galvani's, the art dealer's and the distillery.
- **Mission ends hang on a conversation**, not on the boat. When you tell Samuel you're ready,
  that's a choice in a conversation actor (`DisDialogOneShot`), whose `DisSeqEvent_DialogOutputs`
  event leads to the mission stats and the next maps (`mission end, L_Pub_Day_P,
  L_Pub_Morning_P`: which pub depends on how the mission went). The first build only counted
  "used" events, so the log said "not drawn" for it. Conversation choices count now.
- A conversation actor stands somewhere of its own, not where the person is. Its `m_MeSpeaker`
  names the speaker: an actor it's attached to, or the spawner that makes the NPC, plus the
  conversation's voice data. The first try used the spawner's list of NPCs it made
  (`m_SpawnedPawns`). The ring then sat on the floor two metres from Samuel, where his spawner
  stands. The log showed why: Samuel's conversation names his *spawner* as the actor it's
  attached to, so the lookup stopped there. Now an attached spawner doesn't count, and the
  speaker is found the other way round: each NPC lists the voice data of its own conversations
  (`m_SpawnerInfo.m_DialogOneShots`), so the speaker is the NPC whose list has this
  conversation's. The log says which way it was found. Checked in-game: the ring is on Samuel.
  The ring goes at the NPC's feet (an actor's Location is the middle of its collision cylinder,
  so half the cylinder's height lower). Its position is read every frame, since NPCs walk around.
  It's labeled with the speaker's nickname ("Samuel (talk) -> ...").
- Following a whole level's Kismet takes 0.6–2.3 ms per load (150–280 actors with events, up to
  1,900 boxes).

## 17. No world drawing while fast-forwarding

A replay fast-forwarding to its pause frame (a rewind, or "Fast-forward to frame") runs frames as
fast as they can be drawn (section 10). Our own world drawing (trail, pickups, triggers) was part
of each frame's cost, so it's now skipped while fast-forward is on, and a "FAST-FORWARD" banner
says why it's gone. Nothing is cleared, so it's all back at the pause. The trail keeps recording.

The gain is at most what the world drawing cost, about 0.5 ms per frame in the worst case
(section 15). Most of a frame is the game's own rendering, which can't be skipped: the game
would then run a different frame, and the replay would desync. To compare, the log now says how
fast each fast-forward ran: `Fast-forward off: N frames in X s (Y fps)`.

**Measured (2026-11-28):** recordings made at 250 fps fast-forwarded at 405 fps (Campbell's
streets, 10,488 frames) and 472–521 fps (Dishonored's tower, 4,000–6,400 frames), so 1.6–2.1x
real time. Before, it was 1.2–1.5x. That's not a controlled comparison (other maps, other views),
but it's clearly faster.

## 18. The input editor

A recording is plain text, and it could always be edited by hand. But one changed key press
means several lines that have to agree with each other. The input editor does that bookkeeping.
It's a window opened from the TAS tab (Edit, next to Replay) that shows the recording as a
**piano roll**, the usual TAS-tool view: one row per frame, one column per key, filled where the
key is held, plus the mouse movement per frame.

**What one key press is in a recording** (read off real recordings):
- the event: `103 K W Pressed | C 77`. The `C` is the typed character, which Windows sends after
  the key: `w`, or `W` with Shift held. Releasing is `K W Released`, with no character.
- a held mouse button also gets a `Repeat` on every frame (the engine polls the mouse), after the
  mouse movement: `4096 A MouseX -22 … | A MouseY -2 … | K RightMouseButton Repeat`.
- the game's own key reads: in the `keys` lines (GetKeyState answers, section 9) the key reads
  `FF80` (held) from that frame on. Bit 0 is the key's **toggle bit**. It flips on every press
  (`57:FF81`): for Caps Lock that's the light, but Windows keeps it for every key.

An edit changes the events, then the key reads. It changes only what the edit changes: the held
bits where the held state changed, and the toggle bit flipped from a press that was added or
removed. The file's own reads are otherwise kept as they are, because they don't always follow the
events exactly. At a take over the reads switch from the replay's answers to your keyboard's, so
the toggle bits jump. And a key the take over presses shows up in the reads one frame after its
event. Frames an edit doesn't touch keep their text exactly.

**Checkpoints.** A recording's `check` lines are the replay's sync test. After an edit the game does
something different from that frame on, so an edited file leaves out the checkpoints from its
first edited frame on, and names its source in an `edit=<file> <frame>` line.

**Mouse only.** The panel gets no keyboard (section 11), so everything is done with the mouse:
- click a key cell to hold or release the key on that frame, and drag down the column to paint
  more cells the same way;
- drag a MouseX or MouseY cell sideways to change the movement;
- click a frame number to select it, for Insert before / Delete from here and Replay to here;
- the Frame slider scrolls to a frame (the panel gets no mouse wheel either).

**Replay to here** saves the edit as a new file (`<name>-edit<n>.tasinputs`; the original is never
overwritten), then replays it from its save, fast-forwards to the selected frame and pauses.
While a fixed-step replay is paused the game thread is held and nothing is drawn, so the editor
can't be clicked then. To edit again: resume or stop the replay (interact mode, Ctrl+Insert, has
the Stop button), or take over and play on from there.

**Tested outside the game.** The file model (`src/dll/tasinputs_edit.cpp`) doesn't touch the game,
so a console tool tests it on every recording: `build/x86/bin/Release/TasInputsCheck.exe`
(source in `tools/tasinputs_check`). On all ten recordings (up to 18,550 frames):
- read and written back unedited, a file is the same bytes;
- every key's held state from the events matches its held bit in the key reads, on every frame;
  the one exception is the take-over frame in the branch recording (above);
- holding a key on a frame and letting go again, moving the mouse and back, and inserting frames
  and deleting them again all give the original bytes;
- after a real edit (a key held differently for 30 frames, 50 frames deleted or inserted), the
  key reads still agree with the events.
`TasInputsCheck --hold <file> <key> <from> <to> <0|1> <out>` makes one edit, to look at what it
does to the file.

**Tested in-game (2026-11-28, Dishonored's tower).**
- A branch recording, edited and replayed to its end with Replay to here, stayed in sync to the
  last frame.
- The real use: a jump that was pressed too late. The jump key was held a few frames longer in
  the editor, and the edit replayed to the end of the cutscene that follows. Then a take over
  carried on from the new spot.

## 19. Recordings across loading screens

Until now a recording or replay ended at the next loading screen, so "Record from the start of
<mission>" only covered the mission's first map. Now a recording goes on through loading screens:
doors into the next map, the mission end into the pub, deaths, quickloads. That's needed for a
mission-length or full-game TAS. The TAS tab's "Keep recording through loading screens"
(`[Replay] ThroughLoads`, on by default) turns it off, for practicing one stretch.

**The loading screen's frames aren't recorded.** While the loading screen is up the game still
runs frames, but how many depends on the disk and on what else the PC is doing. A replay would
never get the same number. Recording frame 0 already starts after a load, for the same reason
(section 9). So the frame numbers just go on after a load, and a line marks where:
```
load 2333 map=L_Ovrsr_P mission=1 rng=342 6BC0AEEE slot=11 key=SpaceBar
```
Frame 2333 is the first frame after that loading screen. The game is reseeded at the load's start
and end (section 8), so each map starts from known random numbers, like frame 0 does. `rng` is
how many random numbers the load drew, as a check. `slot` is the save the load read (13 =
quickload). `key` is the key that got past "press any key".

**Getting past "press any key" in a replay.** The loading screen waits for a key
(`bAlwaysAutoStart=false`, section 9), and a replay keeps your keys from the game. So when the
replay reaches a loading screen its recording has, it presses the recording's key itself: a
Pressed and a Released every 10 frames, until the loading screen is gone. It doesn't press on the
first frame, because the old map may still be on screen then. If 20 s go by, your own keys go
through too, so a replay can never get stuck there. While recording you press the key yourself,
as before; the first key you press on the loading screen is written as `key=`.

**When the replay and the game disagree:**
- The game starts loading where the recording has no loading screen: the replay is out of sync,
  and ends. That's also what an old one-map recording does at its end.
- The recording loads before the next frame, but the game doesn't: the replay waits up to 30
  frames, handing over nothing, in case the load starts a frame late. Then it ends.
- After the load the map differs from the recording's: a warning, and the checkpoints show
  whether it matters.

The replay's own recording (the `.part` file a take over keeps, section 9) writes the same
`load` lines, so a branch taken over after a map change replays across it too. A take over asked
for during a loading screen happens on the first frame after it. Rewind and "Fast-forward to
frame" fast-forward straight through the loading screens.

**Caveats.** A replay does everything the recording did, saves included. A recording that pressed
quicksave writes the quicksave again when it's replayed. A recording that quickloads only
replays the same way while that quicksave is unchanged.

**Input editor:**
- A `load` line belongs to its frame. Inserting frames there puts them before the load.
- Deleting frames refuses a range with a loading screen in it, because the frames on either side
  are different maps.
- The Sync column says "load", with the map in its tooltip.
- `TasInputsCheck` passes on a copy of a recording with `load` lines placed exactly where its tests
  insert and delete frames.

**Tested in-game (2026-11-28): Campbell from the start to the pub.** One recording, 31,508
frames, through three loading screens: the streets into the Overseer office, the office into
its back exit, and the mission end into the pub. The log shows each one ("Recording goes on
through the loading screen…", "past the loading screen in L_Ovrsr_P, on at frame 15855 (key
Enter)"). Replays pressed Enter themselves, got past the loading screen in 0.2 s and carried on
at the right frame number. A fast-forward to frame 17765 went through the first loading screen and
paused in the Overseer office, and a rewind from there started. How far the replays got varied
from run to run, and that was the random number drift, not the loading screens (section 20).

The real recording found two things the made-up test file couldn't:
- **The key that gets past a loading screen is often still held after it.** Its Pressed comes
  during the load, so it isn't recorded, and its Released comes a few frames after the load. The
  file then has a Released with no Pressed before it, and the input editor thought Enter had been
  held since frame 0: 15,872 frames where the editor and the key reads disagreed, and edits that
  couldn't be undone exactly. Now the frame after a loading screen starts its own key state, like
  frame 0: each key's first event after the load says whether it was already down (a Released or
  a mouse button's Repeat means yes), and with no events the key reads say. Down to 2 frames, both
  at the take over, which were there before.
- **The replay let go of that key too early.** It sent a Pressed and a Released, while the
  recording held the key past the load (the left mouse button at the second loading screen, which
  the game also sees as a held attack button). Now, when the recording's first event of that key
  after the load is a Released or a Repeat, the replay's last press stays down, and the
  recording's own Released lets go of it.

Still to check: "Keep recording through loading screens" off.

## 20. The random number drift, traced to the faces

**What you saw.** The Campbell recording from section 19 replayed to different places each time.
The log says why. Every replay went out of sync at the same frame, 13796, by 0.13 to 0.6 units,
and each time the camera had been 1 or 2 units of pitch off a few frames earlier (13733-13740).
The checkpoints around it show:
- frame 13718: a landing from a long fall (vertical speed -2631 to 0);
- frames 13725-13732: the camera tips down by itself, a landing camera shake;
- frame 13796: a blink.

The shake draws random numbers, and in each replay it got slightly different ones. A camera 1/65536
of a turn off aims the blink a little elsewhere. After that the replay is in a different place,
and 2,000 frames later the difference is thousands of units. It's the same chain as the one replay
that went out of sync in section 9.

**Why the random numbers differed.** A random number generator like `rand()` is a sequence: each
call takes the next number. The sequence itself is always the same after a reseed (section 8),
but *who* gets which number depends on the order of the calls. If one caller comes a frame early,
every caller after it gets a different number than in the recording. In the Campbell replays the
numbers already differed on frame 1.

The traces from section 9's sessions (`%LOCALAPPDATA%\TAShonored\traces`) list every `rand()`
call per frame with its caller, so two runs of the same input can be compared frame by frame. A
small script did that for every pair. In every pair, the *first* difference is one of 13 call
sites, and it always comes in pairs of frames: 2, 3 or 10 calls on frame N in one run and on
frame N+1 (or N+5) in the other. Everything else matches until then. Those 13 sites are in four
functions:
- 0x93CA80 and 0x93CC70: the batch of 10, the NPC face animation from section 8 (eye blinks and
  eye movement);
- 0x9532A0 (2 calls) and 0x94ED90 (3 calls): next to it in Arkane's character component code,
  wobbling the same way. What they animate isn't known; they're counted with the faces below.

All of them run from the job queue that still wobbles by a frame (section 8).

**The fix: the faces get their own random numbers.** The wobble itself isn't fixed. Instead, while
loads are reseeded (always during recordings and replays), the `rand()` hook looks at where each
call comes from. When it's one of the face sites, the hook answers with a second generator of its
own, and doesn't touch the game's sequence:
- It's the same formula as msvcr90's `rand()`: state = state × 214013 + 2531011, the number is
  bits 16-30. It's reseeded with the game's.
- So a face that blinks a frame early now only changes the face's own numbers. Everyone else (the
  camera, the AI, the physics) gets the same numbers as in the recording.
- Ten of the sites call `rand()` directly, so the call's return address is enough. The other three
  go through a small helper, `appFrand()` at 0x401090 (a random float), which has a normal stack
  frame, so one more step up the stack finds who called it.
- The rand hash in the checkpoints leaves the faces' calls out, so "random numbers differ from frame
  N" now means a drift somewhere else.

Recordings write `facerand=1` on their `fps=` line. Older recordings don't have it, and a replay of
one keeps the faces mixed in as they were recorded, so they replay exactly as before.

**Also found by the check tool on the new recording:** Caps Lock was on. With it on, Shift+A types
"a" and A alone types "A", and the input editor wrote the opposite when it re-made a press. It now
reads Caps Lock's toggle bit (key 0x14) from the key reads.

**Retest (2026-11-28), with traces: better, not there.** A new Campbell recording, then replays
of it and of two branches of it, with traces of the first 60 s (frames 0-15000) of each run.
- The face fix works: the faces' calls still wobble, but they no longer move anyone else's numbers.
  Two replays of the same file matched exactly, every random number, up to frame 11736. Before,
  runs differed from frame 1.
- Every replay still went out of sync at frame 14041 (0.07 to 0.16 units), with the camera 1 unit
  of pitch off a few frames before. The drift stayed small in the first map. In the second map it
  showed where an NPC hit you (your impression: without that hit it would probably have finished).
  NPC attacks use random numbers too.
- The traces show where the remaining drift starts, and it's the same kind of thing:
  - one call from 0x961333 (through a helper at 0x4018D0) came a frame late, or not at all, at
    frame 10925 or 11736. It's in the same part of the code as the faces;
  - one call from 0xB79064 (through appFrand) moves with the faces' batch of 10, so it wobbles
    with them, at frame 432;
  - after either one, every later number goes to a different caller. The calls per site between
    frames 11700 and 13977 show it: the calls from 0xC921E0 were 19 in one run, 10 and 12 in the
    others.

So a list of wobbly sites would always be one site short. **The general fix: every call site gets
its own sequence.** Think of it as each part of the game having its own deck of cards instead of
everyone drawing from one shared deck. If one part draws a frame late, only its own draws move;
the camera, the AI and the physics each still get their own n-th number, whenever their n-th
draw comes.
- A call site is where `rand()` returns to. Eight small helpers (appFrand and others, all with an
  ebp frame, checked in the exe) are shared by many callers, so for those the helper's caller is
  part of the site too.
- Each site's sequence uses the same formula. It starts from the seed mixed with the site's
  address, so sites don't all draw the same numbers.
- They're all reset at every reseed (load start and end), like the game's own.
- The faces' calls stay out of the rand hash, because their timing keeps wobbling.
- Recordings write `rand=persite` on the `fps=` line. Recordings with `facerand=1` (the face fix
  alone, a few hours old) and older ones without either replay the way they were recorded.

**Third test (2026-11-29): the first complete mission replay.** A new Campbell recording, a few
branches, and replays with traces. The last replay went from the boat to the pub, 33,190 frames
through three loading screens, with the player exactly in sync on every frame. The camera was 1
unit off for a while in the last map, and it came back. You took no damage from NPCs in that
one. The failed replays explained the rest:
- Two replays of the same file that were both fast-forwarded drew exactly the same random numbers
  for all 15,000 traced frames. Same-speed runs match now.
- A fast-forwarded run and a normal-speed run differ at one call site, 0xB79064 (through
  appFrand): one call a frame later when fast-forwarded. Two more follow it, at 0xB6F53D and
  0xC37E7D. Every failed replay had compared a fast-forwarded stretch against a normal-speed one:
  a branch taken over after a rewind is fast-forwarded up to the take over and normal after it,
  and replaying it at the other speed drifts. The successful replay had that mismatch only for a
  stretch in the first map, and survived it.
- Something that depends on *how fast frames come* points at another thread. The likely one is
  the rendering thread. Dishonored's `DishonoredEngine.ini` has `[SystemSettings]
  OneFrameThreadLag=True`. At the end of each frame the engine then waits only for the frame
  before to be drawn, so the rendering thread can still be drawing frame N while the game runs
  frame N+1. At normal speed (4 ms per frame) it's usually done in time; fast-forwarded it often
  isn't. Game code that asks "was this drawn lately" can then get a different answer a frame
  apart.
- The engine's second random number generator, appSRand() (0x4010F0, 69 call sites), has one
  global state for every thread. Its state differed between every pair of runs from frame 3 or 4
  on, even between the two identical ones, so other threads use it too.
- One more difference between a recording and its normal-speed replay: at frame 13512 a
  random-number call from 0xC921E0 came in the recording and not in the replay. Nothing in the
  trace differed before it except appSRand's state.

**Mode 3, now the default for new recordings:**
- *Rendering in step with the game.* The flag behind OneFrameThreadLag is GSystemSettings
  (0x13B0ED0) +0x70. It was found from the setting's name in the exe: the code that reads the ini
  builds a table of names and field addresses, and the field is read in exactly one place, the
  end-of-frame wait (0x9E026F). While the fixed step is on, TAShonored sets it to 0, so each frame
  waits until it's drawn. It's put back when the fixed step goes off or TAShonored unloads, and
  your ini isn't touched. The cost: the game and the rendering thread no longer overlap, so
  fast-forward will be slower.
- *appSRand per call site on the game thread,* like rand(). Other threads keep the shared one.
  The traces list its callers too, marked with an S.
- Files: `rand=persite srand=persite threadlag=0` on the fps= line. Tonight's mode-2 recordings
  (`rand=persite` only), including the one that replayed to the end, still replay the way they
  were recorded.

**Fourth test (2026-11-29): still mode 2, by accident.** The new runs were branches of the mode-2
recording that had replayed to the end. A branch has to keep its file's mode, because its first
part was made under it. So every replay said "an older recording", and mode 3 is still untested.
One replay went to the end again, and others didn't, at the places you'd expect from mode 2:
- After the last map change, one blink (aim held, let go at frame 24169) happened in the recording
  and not in the replays. The player was at the same spot to the last bit, so something in the
  world was different (an NPC in the way, say). Both a normal-speed and a fast-forwarded replay did
  the same thing, 75.895 units off, so it wasn't random from run to run. The recording's own run
  had gone differently.
- The fight in the Overseer office (spring razor, the rescue) drifted. That's NPCs, and they run on
  random numbers and scripts.

What the test did show:
- appSRand matters on the game thread. In the one mode-3 recording's trace, about a dozen call
  sites called it about 28,000 times each in 60 s, most in groups of three (random vectors). In
  mode 2 they shared one state with the other threads.
- The loading screen came 12 frames late in some replays. A map change waits for the next map to
  load in the background, and that takes as long as the disk takes, so it can't be made exact.
  The replay already waited for a late one (up to 30 frames). A loading screen that comes *early*
  ended the replay. Now it's accepted too, if the recording's next one is at most 30 frames
  ahead. The skipped frames' key presses and releases go in at the loading screen's first input,
  so keys are up or down after the load as recorded, and the replay's own file skips those frame
  numbers.
- The panel now says so when a replay is of an older mode, and that its branches keep that mode.

**Fifth test (2026-11-29): mode 3 works.** A fresh recording, two maps (24,923 frames), replayed
once at normal speed and once fast-forwarded, with traces of the first 15,000 frames.
- appSRand's state now matches in every run. In mode 2 it differed from frame 3.
- The normal-speed and fast-forwarded replays drew the same random numbers up to frame 14623.
  In mode 2 they differed from frame 421. At 14623 a group of calls (0x946D76, 0xC37E7D, then
  more) moved by one frame, so something still depends on how fast frames come. The likely
  suspect now is sound: a sound plays in real time, and code that waits for one to finish sees
  it end at a different frame when frames come faster.
- Both replays went to the end of the recording. They were out of sync near the end of the second
  map (from frame 23230 or 24701, a tiny amount at first, 62 units at the very end).
- Fast-forward is slower, as expected: 323 frames per second, against 420-660 before.
- **Recording and replay differ at frame 12896.** Both replays agree with each other there, so
  it's not random from run to run. Something about recording vs replaying differs. You let go of
  the blink aim at frame 12880. From frame 12896, during the blink, the call site 0xC921E0 draws
  more often in the replays than in the recording, again and again for hundreds of frames.
  Nothing in the trace differs before it.

**Sixth test (2026-11-29).** A fresh mode-3 recording, branches, replays, traces.
- **A correction.** Until now this log called 0xC921E0 (and 0xC95266) UnrealScript's random
  functions. They aren't. The function 0xC921E0 is in (0xC92040) takes five ordinary arguments,
  one of them the global object 0x13DEB4C, and is called from C++ code at 0xC954E0, not from the
  script interpreter. An attempt to name the "calling script" from its stack frame found nothing,
  and was taken out again. What 0xC92040 does is unknown; it does floating-point math right before
  the call. As an ordinary call site, mode 3 already gives it its own sequence.
- In the first map, the runs now differ only by calls moving in time: some appSRand sites by one
  frame, and three sites (0xC921E0, 0xC95266, 0xC9D283) by 12 and 125 frames between the recording
  and its replays. With a sequence per site, a shift like that doesn't change anyone else's
  numbers any more. What still matters is whatever made those calls come later.
- Some of the recordings were made at 50% speed (the trace header says so). Then everything that
  runs on real time (sound, menus, loading in the background) saw a different pace than at 100%.
- A fast-forwarded replay was in sync to the end of the mission, but the mission never ended:
  the replay stopped waiting for the pub's loading screen. It wasn't the stats screen, which never
  opened (the recording's log has "Mission stats screen opened", the replay's doesn't). It was
  Samuel's conversation: the choice that ends the mission didn't happen. The likely reason is
  sound again. A conversation waits for each voice line to finish, and sound plays in real time,
  so fast-forwarded the choices come up frames later than when you recorded, and the recorded
  click arrives before they're there.
- **Now a replay runs at normal speed during conversations** (and the stats screen, a Flash menu
  that animates in real time), and fast-forwards again after. A conversation is found from the
  player's state machine: DishonoredPlayerPawn.m_pPlayerMasterFSM (+0xA24) ->
  m_pCurrentStateID (+0x84), the current state's class, which is `StatePlayerMasterInDialog` or
  `StatePlayerMasterInScriptedChoice` then (offsets from the class dump; the log line
  "normal speed during a conversation" will confirm them).
- Fast-forward ran at 280-375 frames per second.
- **Checked in-game (2026-11-29):** a 7250-frame recording in L_Ovrsr_Back_P with Samuel's
  conversation, fast-forwarded to its last frame. It ran fast for 2231 frames, dropped to normal
  speed when the conversation started (so the offsets are right), went fast again 16 s later when
  it ended, and paused at the end with no desync, random numbers included. That recording didn't
  reach the stats screen, so the mission end itself is still to check.
- The `fps 2227 2.46` line just before it is the owner's dialog-skip bind: a few frames at about
  2 fps as the conversation starts make its options come up sooner (about 10 s saved). The
  player's state only turns to InDialog at frame 2231, right after those frames, so they still ran
  fast-forwarded (4 frames in 14 ms instead of 1.6 s). This time that didn't matter. The full
  Campbell recordings use the same bind before Samuel's last conversation; if the mission end
  still fails fast-forwarded, low-fps frames should also run at normal speed (they cost little).
- **The mission end, checked in-game (2026-11-30):** the whole 32,196-frame Campbell recording
  (rec-20261129-020123-from22021), fast-forwarded to frame 32024. It went through all three
  loading screens by itself. It ran at normal speed for each conversation and the stats screen. It
  took the mission-ending choice and paused in the pub, 122 s for the whole mission. The
  dialog-skip bind's 5 frames at 2.46 fps (25713-25717) still ran fast-forwarded: 17 ms between
  the "2 fps" and "250 fps" log lines instead of 2 s. The options came up anyway, so the trick
  works on game time (0.41 s per frame, the same at any replay speed), not on real time. The player
  stayed in sync to the last frame. The random numbers drifted from frame 12751, and the load into
  L_Ovrsr_P made 475 calls instead of 476. The two later loads matched the recording exactly.
- The Steam hooks (section 21) also showed the game reading DisQuickSave.sav by itself eight times
  during that mission, with no quicksave or quickload key in the recording. Three came 1-2 s after
  a map transition, so probably after each autosave. A save read alone doesn't mean a load.

## 21. Loading the save kept with a recording

A recording replays only from the exact save it was made from (section 13). Its copy of that save
was kept next to it, but nothing used the copy yet: after an F5 overwrote the quicksave, or for a
recording from someone else, the replay could only say "the save has changed".

**How the game reads its saves.** The plan was to copy the save into one of the slots in Steam's
save folder. Two findings changed that:
- The folder has a manifest next to it, `remotecache.vdf`, with each save's size and SHA hash.
  Steam keeps the folder in sync with the cloud and checks the files against it.
- The exe imports `SteamRemoteStorage` from `steam_api.dll` (interface version 006) and stores the
  object it returns in a global (0x13C910C). That's why section 13's CreateFile hook never saw
  the game read a save: the game asks Steam for the file, and the Steam client opens it.

The game's save reader (0x459DBC) calls three of the interface's functions. A C++ object's
functions are called through its table of function pointers (the vtable), so each call names its
place in the table: slot 6 `FileExists(name)`, slot 8 `GetFileSize(name)`, then slot 1
`FileRead(name, buffer, size)`. The save writer (0x45A30A) calls slot 0, `FileWrite`. This order
matches the Steamworks SDK of that time.

**Serving the copy instead.** TAShonored hooks those three functions. When a replay is about to
load a slot that holds another save now, and the copy next to the recording has the recorded hash,
the hooks answer the game's reads of that one file from the copy in memory. The game sees the
recording's save, while the slot's file, Steam's manifest and the cloud never change. It ends when
the load ends, or when the armed replay is cancelled. There's no slot to choose and nothing to
put back.

Each `Dis*.sav` read through Steam is now logged ("Save read through Steam"). That also answers an
open check from the roadmap: the trail's attempt logic never saw save reads, so it always fell back
to the start-position check.

A C++ method is called "thiscall" on 32-bit Windows: the object comes in register ecx, the
arguments on the stack. MinHook needs a plain function with the same calling convention. A
`__fastcall` function takes its first two arguments in ecx and edx, so `__fastcall (self, unused
edx, ...)` lines up with a thiscall method.

**First test (2026-11-30): it didn't load the right save, for an older reason.** The hooks saw
every read: a quickload reads `DisQuickSave.sav` 0.15 s before the loading screen, and opening the
Load menu reads all 40 saves at once (for the list). But the test recordings said `save=none`,
"started at a map transition", so the replay had no save to load or serve. So did all 33
recordings made so far. Section 13 told a save load from a map transition by a new player object
after the load. That never worked: the new pawn probably lands at the old one's address, since
the old one is freed just before. The trail's attempt logic, which compares the pawn across the
whole loading screen, does see the change.

Now a load counts as a save load if that slot's file is the last save the game read through Steam,
during the load or up to 10 s before it. Only the last read counts, because of the Load menu's
list. Older recordings keep `save=none`, so they still can't load their save by themselves.

**Second test: the recording got `save=13` and its copy, but the replay didn't load anything.**
The owner had clicked Replay with the Esc menu open (the panel is clickable there). The menu takes
every key event, so the injected GBA_QuickLoad never reached the key bindings: the game didn't even
read the save. Now the load waits until the menu is closed, and is dropped if the replay is
cancelled first. The log says when it's really sent.

**Third test: it works (2026-11-30).** The owner quicksaved, recorded from a quickload,
quicksaved somewhere else, and replayed it from the Esc menu. The load waited for the menu to
close, the game read 167,444 bytes served from `DisQuickSave-4D8998ED3E0B36AF.sav`, the serving
ended with the load, and the replay was in sync to its last frame (2035). The quickload after
that read the owner's own new quicksave (167,691 bytes): the file had never changed.

The log also showed that the trail's attempt logic took TAShonored's own read of the copy for
the game loading a save ("Load of DisQuickSave-….sav: older than this attempt"), and writing the
copy for the game saving. Both now go through `savefiles::ReadOwnFile` / `WriteOwnFile`, which the
CreateFile hooks skip, like ReadSlot.

**Still to check:** a slot the account doesn't have at all (someone else's manual save).
FileExists answers yes for the served file, but the game might check its list of saves first.

**The trail gets the save events (2026-11-30).** The trail's attempt logic was built
for save events: a load of a save written in this attempt up to 8 s earlier is a trick (quicksave,
quickload), and anything else starts a new attempt. It never got any, because they came from the
CreateFile hooks. So it always used its fallback ("did the load put you back at the attempt's
start?"). Loading Campbell's mission start from the tower in the first mission isn't the attempt's
start, so that attempt ran on through Campbell. At the mission end it was saved as a best run
under the first mission ("920 s, NEW BEST"). Two more best-run ghosts had the same cause and were
deleted.

Now the Steam hooks also catch `FileWrite` (slot 0), and both reads and writes go to the trail.
One more change: a read counted only if it came at most 20 s before the trail decided. The
decision comes after the loading screen, which waits for a key as long as you like, so a slow key
press made the read too old. Now the 20 s count until the loading screen appears.

**Checked in-game (2026-11-30):**
- Quickloading a quicksave from before the attempt started a new attempt each time.
- A quicksave (`Save written through Steam: DisQuickSave.sav`, followed by the read of every save)
  and a quickload 3.2 s later kept the attempt ("part of the run -> attempt continues").
- Loading Campbell's mission start started a new attempt ("Load of DisMission1.sav: older than
  this attempt").

## 22. Cleanup: the research tools come out

Once replays matched, several tools that were only there to find out *why* they didn't match had
done their job. They cost code to read and, some of them, time in every frame. Removed:

- **The determinism trace** (`[Research] WriteTraces`, `TraceSeconds`, the `traces\` folder). It
  walked the call stack on every game-thread `rand()` call and wrote one line per frame. Replays
  only need the rand hash, which stays. The stack walk itself stays too, but only for the 8 shared
  helpers (appFrand and co.), where mode 3 needs the helper's caller.
- **The input probe** (`[Replay] InputLog`). It logged the order of input events in a frame and
  kept per-caller counts. It also needed two extra hooks, `DispatchMessageW` and `PeekMessageW`,
  that every window message of the game went through. They did nothing else, so they're gone.
- **Research log lines**: each blink's distance from `m_OriginalActorLocation`, the game's `srand()`
  calls, the fast-forward's frames per second, the per-load trigger and Kismet summaries.
- **Unused fields and functions**: `PlayerSnapshot.blinkOrigin` / `blinkSteps`,
  `GhostInfo.imported`, `hotkeys::CancelCapture`, the msvcr90 `_getptd` lookup (it only read
  `rand()`'s state for the trace).
- **Toasts that repeated what's on screen**: "Recording" and "Replaying" (the watermark says REC /
  REPLAY), the hotkey capture messages (the Settings tab shows the new key), the panel button's
  "New attempt" (the attempt time resets in the panel).

Small optimizations on the way:

- **`std::function` vs a template.** `replay.cpp`'s `SetStatus(change)` took a
  `std::function`, a wrapper that can hold any callable. It hides the callable's type, so each call
  goes through an extra indirection and may allocate memory. As a template, the compiler sees the
  lambda itself and can inline it. It runs every replayed frame.
- **Build a table once.** `keynames::VirtualKeyOf` rebuilt 254 key name strings on every call, and
  `world::GroundCircle` worked out 24 sines and cosines for every ring it drew. Both are now
  `static` tables, built the first time they're needed (C++ makes that thread-safe).
- **Skip work for what can't be seen.** Pickups now check whether a pickup is in front of the
  camera before reading its label data from game memory.
- **Fewer string copies.** The triggers' class check cached by `std::string` key, so every check
  built a string; it's keyed by the class name's text address now. The Kismet cache keeps just the
  op, not a copy of its name.

**Second round.** Nobody else has run the tool yet, so nobody has files from older builds, and the
code that read them could go too:

- **The random-number modes for older recordings.** Recordings made before the per-site sequences
  said `facerand=1`, `rand=persite`, or nothing, and a replay switched the generator to match.
  Every recording now uses the same scheme, so there's one: while loads are reseeded, each call
  site gets its own sequence. The header line stays, as a note of how the file was made.
- **Recordings without a `save=` line** used to fall back to the quicksave. Now Replay and Rewind
  say the line is missing and only arm.
- **Ghost files v1** (one map, no map index) and point lines without the camera columns.
- **`MoveOldFiles`**, which moved files from before the mission folders into them once.
- **The CreateFile hooks** in `savefiles.cpp`. They watched every file the game opened for
  `Dis*.sav`, but the game never opens its saves itself: Steam does (section 21). The Steam hooks
  give the trail the same events.
- The `[Hotkeys]` key is now `Reseed` (it was `ReseedTrace`).

New: **Settings > Practice > Blink aim indicator** turns off the ring and line drawn at the
blink target while you aim ([Panel] ShowBlinkAim). The Practice tab's aim line stays.

**`replay.cpp` split in four.** At 2,100 lines it held four jobs. Now:

| File | Job |
| --- | --- |
| `replay.cpp` | the mode, requests from the panel and hotkeys, loading a save, rewind, the hooks' entry points |
| `replay_file.cpp` | reading `.tasinputs` files, the recordings list |
| `replay_recorder.cpp` | writing them: your recording, or a replay's own shadow file |
| `replay_player.cpp` | playing back: handing over input, sync checks, loading screens, take over |

They share `replay_internal.h`. Its names are in the namespace `tas::replay::detail`, a C++
convention for "implementation details": the rest of TAShonored still only includes `replay.h`.
A variable used by more than one file is declared there with `extern` ("defined in another
file"), and defined once in the file that owns it. Where one file only needed to *do* something
to another's state, it got a small function instead: the player calls `OpenShadow()` and
`BranchShadow()` rather than writing the recorder's file variables itself.

The code was moved by a script, cut at marker lines, not retyped. A sorted comparison of every
line before and after showed only the intended changes at the joins.

**The small open checks.**
- A recording or replay forces the fixed step, the lockstep clock and reseeding on. Before, they
  stayed on after it ended. Now `SetForcedForInputs(true)` remembers how they were, and `false`
  puts that back.
- The armed-replay line said "load the save … was recorded from" even when the replay loads it by
  itself. Now it says "loading DisQuickSave.sav" (or "go through the map transition" for one that
  starts at a transition).
- The trail is white where a blink moved you. The speed color comes from the game's velocity, and
  that stays near zero while a blink carries you, so those stretches were drawn blue ("slow"). A
  trail point sampled while the blink moves you is marked, and so is the first one after it: the
  line to it is the blink's last stretch. Ghost files get a 15th column for it; files without it
  still read.
- A click on the panel no longer reaches the game. The overlay reads the mouse itself, so the game
  got every click as well. Now, while the cursor is over the panel (ImGui's `WantCaptureMouse`,
  handed to the game thread as an atomic), the click button's press is kept from the game's input.
  The press decides for the whole click: its repeats and its release follow it. Otherwise the game
  could get a release without a press, or worse, a press without its release, and think the
  button is still held. Checked in-game with ClickButton=Left: clicking the panel in the Esc menu
  no longer clicks the menu item under it. So the menu (a Scaleform movie) gets its clicks through
  the same viewport client input as the game.

## 23. Invisible walls that aren't volumes

In the intro (L_Tower_P), with blocking volumes shown, the owner stood on top of an invisible wall
that had no wireframe, while other blocking volumes nearby had one.

**What the trigger overlay draws.** Each actor's class is walked up to a known name (section 14).
Only actors that are a `BlockingVolume` (or extend it) count as invisible walls. Anything else is
skipped unless its Kismet changes the map.

**What the wall really is.** A new probe, `tools/probe/standing_on.py`, reads the actor the
player stands on: every actor has a `Base` field (+0x110), set to what it's standing on. Here it
was a `StaticMeshCollectionActor`, not a volume. When a level is cooked, its separate static mesh
actors are merged into a few of these, each holding many meshes as *components* (this one: 46, in
`Actor.AllComponents` +0x44). The one under the feet:
- mesh `Env_Blockout.collisions.Collision_model`, a 1 m cube (0..100 units in its own coordinates);
- `HiddenGame` on (never drawn), `CollideActors` and `BlockActors` on: an invisible wall.

The loaded levels of L_Tower_P have 2,645 static mesh components. 70 are hidden and block: 62
`Collision_model`, 5 `metal_platforms_01.platform_small_01`, 3 `Env_Blockout.staticmeshes.Cube_100`.
65 of them collide now; the other 5 have `CollideActors` off. None is hidden, colliding and
non-blocking, so "hidden + BlockActors" is the right filter.

**Its shape.** A static mesh's simple collision is in `StaticMesh.BodySetup` → `AggGeom`, the same
structure as a volume's brush (section 14), here with one box (`KBoxElem`: a matrix `TM` placing the
box in the mesh, and its full sizes X, Y, Z). The mesh's `UseSimpleBoxCollision` says the player
collides with these boxes rather than with the mesh's triangles.

The box is in the mesh's own coordinates. The component's `LocalToWorld` matrix moves it into
the world. Its rows are where the mesh's x, y and z axes point, and how long they are, and the
last row is the position. For the wall under the feet:

| Row | Value | Means |
| --- | --- | --- |
| x axis | 0.8, 0, 0 | the cube's x is stretched to 0.8 m |
| y axis | 0, 9.85, 0 | its y to 9.85 m |
| z axis | 0, 0, 40 | its z to 40 m |
| position | 12640, 21823, 2500 | where the mesh's corner (0,0,0) lands |

So the 1 m cube becomes a wall 0.8 m thick, 9.85 m long and 40 m tall, from z 2500 to 6500. The
feet were at z 6504, so the player was standing on its top. A turned wall shows up as rows that
mix axes (another `Collision_model` has 0.71, 0.71, 0 in its x row: turned 45°).

**Drawn now:** Settings > Hidden collision meshes (invisible walls), off by default ([Triggers]
HiddenMeshes), pale cyan, labeled with the mesh name up close. `triggers.cpp` goes through the
components of every `StaticMeshActorBase` actor at each scan and keeps the hidden ones that
block. A mesh with no box collision is drawn as its own bounding box (`StaticMesh.Bounds` +0x8C,
native, measured: the cube's is 50,50,50 ± 50), turned with the mesh. A mesh whose collision is
off (its own `CollideActors` or its actor's `bCollideActors`) is drawn faint. One that a script
shows (`HiddenGame` cleared) disappears from the overlay, since it's a visible mesh then.

One oddity left: this wall's `BlockNonZeroExtent` reads false, which in UE3 should let a player's
collision cylinder through, yet the player stands on it. Not filtered on.

## 24. Invisible walls as solid blocks

Blocking volumes and hidden collision meshes (section 23) are now drawn as see-through solid
blocks instead of wireframes. Triggers and the other volumes stay wireframes.

**No depth test.** The game draws its 3D scene with a depth buffer: for each pixel it remembers
how far away the nearest surface is, so a wall hides what's behind it. The overlay is drawn by
ImGui afterwards, flat on top of the finished picture, without that information. So a block can't
hide behind a building: it's drawn over everything. That's why the faces are see-through (alpha
90 of 255, less when the wall's collision is off), like the wireframes were visible through walls.

**From edges to faces.** A volume's hull is stored as triangles. Triangles in the same plane (same
normal, same distance from the origin) are merged into one face, and its corners are sorted by
their angle around the face's middle, so they go around it in order. A box's 6 faces come from
its 8 corners directly. Each face's *normal* (the direction it faces) is turned to point away from
the middle of its piece: outward.

**Only the faces facing you (back-face culling).** Drawing all 6 faces of a see-through box would
cover its middle twice (front and back face) and make it look patchy. A face faces the camera when
its outward normal points toward the camera: the dot product of the normal and the direction to
the camera is positive. For a convex shape, those front faces cover its outline exactly once. When
the camera is inside a piece, no face points toward it, and then all its faces are drawn, since
they surround you.

**Shading.** With one flat color, a block's faces would blend into one shape with no depth. Each
face's color is scaled by how much it faces a light coming from above (the dot product of its
normal and the light direction): tops are brightest, sides darker, undersides darkest (55%).

**Cutting a polygon at the camera.** A point behind the camera can't be projected. Lines were
already cut where they pass behind it (the near plane, 5 units in front). For a filled face,
`world::Polygon` walks its edges: it keeps each corner in front of the plane, and where an edge
crosses the plane it adds a corner at the crossing (Sutherland-Hodgman clipping, with one plane).
What's left is still a convex polygon, which ImGui fills. ImGui's smooth (anti-aliased) fill wants
the corners clockwise on screen. The sign of the polygon's area (the shoelace formula) says which
way they go, and they're reversed if needed.
