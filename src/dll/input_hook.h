#pragma once

#include "replay.h"

// The engine's input choke point (Dishonored 1.2): every key press, mouse movement and gamepad
// value reaches the game through three functions of the game's viewport client, as key names
// ("SpaceBar", "MouseX") with an event or an axis value. They all arrive on the game thread,
// inside UWindowsClient::Tick (docs/devlog.md, section 9).
//
// The hooks hand each event to replay.cpp (which records it, or keeps it from the game), and
// also watch the game's direct keyboard and cursor reads (GetKeyState / GetAsyncKeyState /
// GetCursorPos), which a recording stores too. [Replay] InputLog=1 turns on the step 0 probe's
// detailed logging.
namespace tas::input {

bool Install();   // after MH_Initialize; false if this exe isn't supported
void WaitIdle();  // on unload, after the hooks are disabled

// Hands one recorded event to the game, as if the engine had delivered it. Game thread only,
// from replay::OnClientTick (the spot in the frame where the engine delivers real input).
bool Inject(const replay::Event& event);

// Is this key really held down right now (the keyboard and mouse, not a replay's answer)?
// Any thread; it doesn't show up in recordings.
bool PhysicallyDown(int virtualKey);

}  // namespace tas::input
