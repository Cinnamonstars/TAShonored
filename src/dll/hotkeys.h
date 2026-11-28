#pragma once
#include <vector>

// All hotkeys. They're polled from the DLL's own thread every few milliseconds, which
// doesn't depend on the game drawing frames, so they keep working while the game is paused.
//
// Keys are configurable in %LOCALAPPDATA%\TAShonored\settings.ini, section [Hotkeys]
// (changes apply the next time TAShonored is loaded).
namespace tas::hotkeys {

enum class Action {
    TogglePanel,    // Insert
    MovePanel,      // Ctrl+Insert
    Faster,         // PageUp
    Slower,         // PageDown
    ResetSpeed,     // Home
    Pause,          // End
    Step,           // Delete (hold to repeat)
    SavePosition,   // F7
    LoadPosition,   // F8
    // No key by default (they're panel buttons), but they can be bound in settings.ini:
    ToggleTrail,
    ToggleNoBlind,
    ExportGhost,
    ImportGhost,    // next ghost choice
    RestartAttempt,
    ToggleFixedStep,  // research: the engine's fixed time step
    ReseedTrace,      // research: reseed the random numbers and start a trace
    RecordInputs,     // arm a recording (starts at the next load) / cancel / stop
    ReplayInputs,     // arm a replay of the selected recording (starts at the next load) / cancel / stop
    StopInputs,       // stop recording
    TakeOver,         // during a replay: stop replaying and keep recording your own input from the next frame
    Rewind,           // replay the recording up to a few seconds before now (quickloads for you), then pause
    Unload,        // Ctrl+End
    Count
};

void LoadSettings();               // call once at startup
void Poll();
const char* Label(Action action);  // the key as written in settings.ini, e.g. "Ctrl+End"; "" if none
std::vector<int> BoundVirtualKeys();  // every key TAShonored uses (without modifiers)

}  // namespace tas::hotkeys
