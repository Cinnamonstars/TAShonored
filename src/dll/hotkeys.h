#pragma once
#include <cstdint>
#include <string>
#include <vector>

// All hotkeys. They're polled from the DLL's own thread every few milliseconds, which
// doesn't depend on the game drawing frames, so they keep working while the game is paused.
//
// Keys are configurable in the panel's Settings tab (saved at once) or in
// %LOCALAPPDATA%\TAShonored\settings.ini, section [Hotkeys] (read when TAShonored is loaded).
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
    // No key by default (they're panel buttons), but they can be bound:
    ToggleTrail,
    ToggleNoBlind,
    TogglePickups,
    ToggleTriggers,
    ExportGhost,
    ImportGhost,    // next ghost choice
    RestartAttempt,
    ToggleFixedStep,  // research: the engine's fixed time step
    ReseedTrace,      // research: reseed the random numbers now (and trace, if traces are on)
    RecordInputs,     // arm a recording (starts at the next load) / cancel / stop
    RecordMissionStart,  // arm a recording and load the current mission's start save
    ReplayInputs,     // arm a replay of the selected recording (starts at the next load) / cancel / stop
    StopInputs,       // stop recording
    TakeOver,         // during a replay: stop replaying and keep recording your own input from the next frame
    Rewind,           // replay the recording up to a few seconds before now (quickloads for you), then pause
    Unload,        // Ctrl+End
    Count
};

void LoadSettings();               // call once at startup
void Poll();                       // hotkey thread, every few ms
std::string Label(Action action);  // the key, e.g. "Ctrl+End"; "" if none (any thread)
const char* Description(Action action);  // what it does, for the Settings tab
std::vector<int> BoundVirtualKeys();  // every key TAShonored uses (without modifiers; any thread)
uint32_t Generation();             // changes whenever a key is rebound (for caches of the above)

// Rebinding (Settings tab). The hotkey thread takes the next key pressed, with the Ctrl/Shift/Alt
// held at that moment, as the action's new key and saves it. Esc cancels. No hotkeys fire meanwhile.
void StartCapture(Action action);
void CancelCapture();
int Capturing();                   // the action waiting for a key, or -1
void Clear(Action action);         // no key (saved)
bool Conflicts(Action action);     // another action has exactly the same key and modifiers

}  // namespace tas::hotkeys
