#pragma once

#include <imgui.h>

#include <string>

#include "game.h"
#include "hotkeys.h"

// The panel's three tabs, drawn by overlay.cpp inside its window:
//   Practice  readouts, mana, position save/load, attempt and ghost, trail toggles
//   TAS       input recording and replay, plus the engine timing controls they use
//   Settings  hotkeys and every other setting, saved to settings.ini as they change
// Everything here runs on the render thread.
namespace tas::panel {

// Colors for status text.
inline constexpr ImVec4 kWarn{1.0f, 0.8f, 0.3f, 1.0f};
inline constexpr ImVec4 kGood{0.5f, 1.0f, 0.5f, 1.0f};
inline constexpr ImVec4 kBad{1.0f, 0.4f, 0.4f, 1.0f};
inline constexpr ImVec4 kInfo{0.6f, 0.8f, 1.0f, 1.0f};

// " [F7]" for an action that has a key, "" for one that doesn't.
std::string KeyHint(hotkeys::Action action);

// What the panel shows ([Panel] in settings.ini), changed in the Settings tab.
struct Options {
    bool positionNumbers = false;  // Pos / Vel x y z lines
    bool manaGraph = false;        // the 12-second mana history
    bool trailLegend = false;      // the trail color legend as a line (it's always a tooltip)
    bool blinkAim = true;          // the blink aim indicator in the world (ring, line, distances)
    int tab = 0;                   // the tab shown last
};
const Options& Opts();
void LoadOptions();     // once, when the overlay starts
void SetTab(int tab);   // saved

// Mana graph history. Every frame, also while the panel is hidden. `gameSeconds` is the
// game's clock (it stands still while paused).
void RecordManaHistory(const game::PlayerSnapshot& p, double gameSeconds);

// Numbers from overlay.cpp for the Settings tab's developer section.
struct FrameStats {
    double gameFps = 0.0, realFps = 0.0;
    double overlayMs = 0.0;  // time the overlay takes per frame
    double trailMs = 0.0, pickupsMs = 0.0, triggersMs = 0.0, panelMs = 0.0;  // parts of it
};

// `interactive`: the panel takes the mouse this frame, so its buttons can be clicked.
void DrawPracticeTab(const game::PlayerSnapshot& p, bool interactive);
void DrawTasTab(bool interactive);
void DrawSettingsTab(bool interactive, const FrameStats& stats);

// The input editor (panel_editor.cpp, devlog section 18): its own window, opened from the TAS tab
// with a recording. A piano roll of the recording's frames: click or drag cells to hold keys,
// drag the mouse columns to change the movement, insert or delete frames, then save the result as
// a new file, or save and replay it up to the selected frame.
void OpenEditor(const std::wstring& path);
bool EditorOpen();
void DrawEditor(bool interactive);

}  // namespace tas::panel
