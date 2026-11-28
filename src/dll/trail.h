#pragma once

#include <imgui.h>

#include <string>
#include <vector>

#include "game.h"
#include "world_draw.h"

// Path trail and ghost.
//
// An *attempt* is one run through a mission. It continues across map transitions
// (e.g. Tower yard -> tower interior -> yard), and every recorded point remembers its
// map. A new attempt starts when you load a saved position (F8) or load a save
// (quickload/menu). Measured in-game: loading a save creates a new player object,
// while a map transition keeps the same one.
//
// Mission end: when the mission stats screen opens (the moment LiveSplit.Dishonored
// splits), the attempt's time stops. It's closed once the next mission starts loading,
// and the next mission gets a new attempt.
//
// Blinks are recorded too: where each one started and where it put you. They're drawn
// as an arrow from a takeoff ring to a landing ring (different colors), for your attempt
// and the ghost's. The ghost's trail fades from pale (early) to pink (late), so a route
// that crosses itself stays readable.
//
// Which ghost you race (the "ghost choice"):
//   - Auto (default): your best completed run from the same starting point (same map,
//     within 2 m), else your last attempt from the same map. Best runs are saved to
//     ghosts\best\ as soon as the stats screen opens, so they survive restarts.
//   - Last attempt: always your last attempt from the same map.
//   - A ghost file from %LOCALAPPDATA%\TAShonored\ghosts\ (exported by you or shared by
//     someone else) that passes through this map. It stays chosen until you pick another.
// In each map you see every part of the ghost that happened there, plus a dot where the
// ghost was at the same *run time*. Run time is game time (slow motion doesn't stretch
// it) and stops during loading screens, like load-removed timing. Entering a map shows a
// split: your time vs the ghost's time when it entered the same map (the 2nd entry is
// compared with the ghost's 2nd entry, and so on).
namespace tas::trail {

// What's showing this frame besides the game world.
struct Screens {
    bool loading = false;       // loading screen
    bool pauseMenu = false;     // Esc menu (the game is paused)
    bool missionStats = false;  // mission complete stats screen
};

void LoadSettings();  // once at startup: [Trail] Show, ShowBlinks, PauseWithMenu
void MoveOldFiles();  // once at startup: ghosts from before the mission folders go into them

// Render thread, every frame. Run time pauses with the Esc menu unless PauseWithMenu is off
// (real runs keep timing while paused).
void Update(const game::PlayerSnapshot& player, const std::string& map, const Screens& screens,
            double gameSeconds);
void Draw(ImDrawList* draw, const world::Camera& cam, const game::Vec3& viewer, const std::string& map);

// Any thread: these are requests, carried out on the next Update.
void NewAttempt();   // finish the current attempt, start recording a new one
void StartFresh();   // drop the current attempt and your attempts through this map (best runs stay)
void ExportGhost();  // write your last attempt to a file (see Export() in trail.cpp for which one)
void NextGhost();    // switch to the next ghost choice (hotkey)
void Toggle();       // show/hide the path lines and the ghost dot (recording continues); saved
void ToggleBlinks(); // show/hide the blink markers (separate from Toggle); saved
bool PauseWithMenu();
void SetPauseWithMenu(bool on);  // saved

// Render thread (panel).
bool Visible();
bool BlinksVisible();
// The ghost choices for this map: [0] auto, [1] last attempt, then the ghost files that pass
// through this map. `rescan` re-reads the ghosts folder (do it when the list is opened).
std::vector<std::string> GhostChoices(bool rescan);
int SelectedGhostChoice();  // index into GhostChoices
void SelectGhostChoice(int index);
void DrawLegend();          // one line explaining the trail colors (ImGui text)
struct AttemptInfo {
    float seconds = 0.f;   // run time so far (stops at mission end)
    int blinks = 0;
    bool complete = false; // reached the mission stats screen; closed at the next load
};
AttemptInfo Attempt();
struct GhostInfo {
    bool present = false;  // a ghost that passes through the current map
    bool imported = false;
    bool complete = false; // the ghost reached the mission stats screen
    std::string label;     // "best run", "last attempt" or the file name
    float seconds = 0.f;   // ghost's total run time (its mission time if complete)
    std::string mapNow;    // map the ghost is in at the current run time ("" if it has finished)
    bool finished = false; // the ghost's run ended before the current run time
};
GhostInfo Ghost();
std::string LastSplit();  // e.g. "L_TowerRtrn_Int_P  -0.84 s" (empty if none yet)

}  // namespace tas::trail
