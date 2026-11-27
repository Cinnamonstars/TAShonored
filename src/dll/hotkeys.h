#pragma once

// All hotkeys. They're polled from the DLL's own thread every few milliseconds, which
// doesn't depend on the game drawing frames, so they keep working while the game is paused.
//
// Keys are configurable in %LOCALAPPDATA%\TAShonored\settings.ini (created with the
// defaults on first load; changes apply the next time TAShonored is loaded).
namespace tas::hotkeys {

enum class Action {
    TogglePanel,  // Insert
    MovePanel,    // Ctrl+Insert
    Faster,       // PageUp
    Slower,       // PageDown
    ResetSpeed,   // Home
    Pause,        // End
    Step,         // Delete (hold to repeat)
    Unload,       // Ctrl+End
    Count
};

void LoadSettings();             // call once at startup
void Poll();
const char* Label(Action action);  // the key as written in settings.ini, e.g. "Ctrl+End"

}  // namespace tas::hotkeys
