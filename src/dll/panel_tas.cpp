// The panel's TAS tab: input recording and replay (milestone 5), plus the engine timing
// controls they rely on (fixed time step, lockstep clock, reseeding; arming forces them on).
#include <imgui.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "determinism.h"
#include "game.h"
#include "hotkeys.h"
#include "panel.h"
#include "replay.h"
#include "time_control.h"

namespace tas::panel {
namespace {

// The last replay's result, in colour: green in sync, yellow only the camera or the random numbers
// differ, red the player is somewhere else.
void DrawReplayResult(const replay::ReplayStatus& s) {
    if (s.desyncFrame >= 0) {
        ImGui::TextColored(kBad, "DESYNC from frame %d: player %.1f units off now, %.1f at most", s.desyncFrame,
                           s.desyncDistance, s.maxDistance);
    } else if (s.viewFrame >= 0) {
        // 65536 rotation units = 360 degrees.
        ImGui::TextColored(kWarn, "Player in sync; camera off from frame %d (at most %d units = %.3f degrees)",
                           s.viewFrame, s.maxViewDiff, s.maxViewDiff * 360.0f / 65536.0f);
    } else if (s.rngDriftFrame >= 0) {
        ImGui::TextColored(kWarn, "Player in sync; random numbers differ from frame %d", s.rngDriftFrame);
    } else {
        ImGui::TextColored(kGood, "In sync");
    }
    if (!s.warning.empty()) ImGui::TextColored(kWarn, "Note: %s", s.warning.c_str());
}

// The "take over at the end" checkbox: a replay that reaches its last frame keeps recording your
// own input from there.
void DrawTakeOverAtEnd() {
    bool atEnd = replay::TakeOverAtEnd();
    if (ImGui::Checkbox("Take over at the end##takeoverend", &atEnd)) replay::ToggleTakeOverAtEnd();
}

// The "through loading screens" checkbox: a recording goes on across map changes, deaths and
// quickloads, or ends where the next load begins (for practicing one stretch).
void DrawThroughLoads() {
    bool on = replay::ThroughLoads();
    if (ImGui::Checkbox("Keep recording through loading screens##throughloads", &on)) replay::ToggleThroughLoads();
}

// The Rewind button: replays the recording from its save up to a few seconds back and pauses.
void DrawRewindButton(const char* what) {
    char label[96];
    snprintf(label, sizeof(label), "Rewind %s%.1f s", what, replay::RewindSeconds());
    if (ImGui::Button((label + KeyHint(hotkeys::Action::Rewind) + "##rewind").c_str())) replay::Rewind();
}

// "Pause at frame": the next replay fast-forwards to that frame and pauses there. The panel only
// gets the mouse, so the frame is set with a slider over the recording's length plus +-1/10 buttons.
void DrawPauseAt(const std::string& file) {
    bool on = replay::PauseAtOn();
    if (ImGui::Checkbox("Fast-forward to frame##pauseat", &on)) replay::SetPauseAtOn(on);
    if (!on) return;
    int frames = file.empty() ? 0 : int(replay::FramesIn(file));
    int frame = replay::PauseAtFrame();
    if (frames > 0) frame = std::min(frame, frames - 1);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.0f);
    if (frames > 0) {
        ImGui::SliderInt("##pauseatframe", &frame, 0, frames - 1);
    } else {
        ImGui::DragInt("##pauseatframe", &frame, 1.0f, 0, 2000000);  // length unknown
    }
    for (int step : {-10, -1, 1, 10}) {
        ImGui::SameLine();
        ImGui::PushID(step);
        if (ImGui::SmallButton(step > 0 ? ("+" + std::to_string(step)).c_str() : std::to_string(step).c_str())) {
            frame += step;
        }
        ImGui::PopID();
    }
    if (frames > 0) frame = std::min(frame, frames - 1);
    replay::SetPauseAtFrame(frame);
    ImGui::SameLine();
    ImGui::TextDisabled("then pause");
}

// Arm, load a save, play (or watch), stop. The files are plain text in
// %LOCALAPPDATA%\TAShonored\replays and can be edited in any text editor.
void DrawInputs(bool interactive) {
    using hotkeys::Action;
    std::string last = replay::LastFile();
    switch (replay::GetMode()) {
        case replay::Mode::Idle: {
            if (ImGui::Button(("Record from the next load" + KeyHint(Action::RecordInputs) + "##rec").c_str())) {
                replay::ToggleRecord();
            }
            // The mission's start save is the same for everyone who has it, unlike a quicksave.
            if (const char* mission = game::MissionName(game::CurrentMission())) {
                ImGui::SameLine();
                std::string label = std::string("Record from the start of ") + mission +
                                    KeyHint(Action::RecordMissionStart) + "##recstart";
                if (ImGui::Button(label.c_str())) replay::RecordFromMissionStart();
            }
            // The recording to replay, from this mission and map's folder, newest first. The folder
            // is read again whenever the list opens.
            std::vector<std::string> files = replay::Recordings(false);
            int selected = replay::SelectedRecording();
            const char* preview = selected < int(files.size()) ? files[selected].c_str() : "none for this map yet";
            ImGui::AlignTextToFramePadding();
            ImGui::Text("Replay ");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 18.0f);
            if (ImGui::BeginCombo("##recordings", preview)) {
                if (!interactive) ImGui::CloseCurrentPopup();
                if (ImGui::IsWindowAppearing()) files = replay::Recordings(true);
                for (int i = 0; i < int(files.size()); ++i) {
                    ImGui::PushID(i);
                    if (ImGui::Selectable(files[i].c_str(), i == selected)) replay::SelectRecording(i);
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            if (ImGui::Button(("Replay" + KeyHint(Action::ReplayInputs) + "##play").c_str())) replay::ToggleReplay();
            if (selected < int(files.size())) {  // the input editor (panel_editor.cpp), in its own window
                ImGui::SameLine();
                if (ImGui::Button("Edit##edit")) {
                    std::wstring name(files[selected].begin(), files[selected].end());  // our file names are ASCII
                    OpenEditor(replay::RecordingsFolder() + L"\\" + name);
                }
            }
            // Where the selected recording starts, and whether Replay loads that for you.
            if (selected < int(files.size())) {
                std::string start = replay::StartSaveOf(files[selected]);
                if (start == "none") {
                    ImGui::TextDisabled("Starts at a map transition: arm it, then go through that transition");
                } else if (!start.empty()) {
                    ImGui::TextDisabled("Starts from %s: Replay loads it for you", start.c_str());
                }
            }
            DrawPauseAt(selected < int(files.size()) ? files[selected] : std::string());
            DrawTakeOverAtEnd();
            ImGui::SameLine();
            DrawThroughLoads();
            if (!last.empty()) DrawRewindButton("the last recording ");
            replay::ReplayStatus s = replay::Status();
            if (s.finished) {
                ImGui::TextDisabled("Last replay: %s, %u of %u frames", s.file.c_str(), s.frame + 1, s.frames);
                DrawReplayResult(s);
            } else if (!last.empty()) {
                ImGui::TextDisabled("Last recording: %s (%u frames)", last.c_str(), replay::RecordedFrames());
                if (s.takeOverFrame >= 0) {
                    ImGui::TextDisabled("  a branch of %s, your own input from frame %d", s.file.c_str(),
                                        s.takeOverFrame);
                }
            }
            break;
        }
        case replay::Mode::ArmedReplay: {
            replay::ReplayStatus s = replay::Status();
            if (!s.loadingSave.empty()) {
                ImGui::TextColored(kWarn, "Replay armed: loading %s", s.loadingSave.c_str());
            } else if (s.fromTransition) {
                ImGui::TextColored(kWarn, "Replay armed: go through the map transition %s starts at", s.file.c_str());
            } else {
                ImGui::TextColored(kWarn, "Replay armed: load the save %s was recorded from", s.file.c_str());
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel##play")) replay::ToggleReplay();
            if (s.pauseAt >= 0) ImGui::TextDisabled("It fast-forwards to frame %d and pauses there", s.pauseAt);
            DrawTakeOverAtEnd();
            break;
        }
        case replay::Mode::Replaying: {
            replay::ReplayStatus s = replay::Status();
            if (s.loading) {
                ImGui::TextColored(kInfo, "REPLAYING: loading screen to %s (the replay presses the key itself)",
                                   s.loadingMap.c_str());
            } else {
                ImGui::TextColored(kInfo, "REPLAYING frame %u of %u", s.frame, s.frames);
            }
            ImGui::SameLine();
            if (ImGui::Button(("Stop" + KeyHint(Action::StopInputs) + "##playstop").c_str())) replay::Stop();
            ImGui::SameLine();
            if (replay::TakeOverPending()) {
                ImGui::TextColored(kWarn, "taking over at the next frame");
            } else if (ImGui::Button(("Take over" + KeyHint(Action::TakeOver) + "##takeover").c_str())) {
                replay::TakeOver();
            }
            if (s.pauseAt >= 0) ImGui::TextColored(kInfo, "FAST-FORWARD to frame %d, then pause", s.pauseAt);
            DrawReplayResult(s);
            DrawTakeOverAtEnd();
            DrawRewindButton("");
            ImGui::TextDisabled("Your keyboard and mouse don't reach the game while it plays");
            ImGui::TextDisabled("Take over: hold the keys you want, then take over (paused: it starts when you step)");
            break;
        }
        case replay::Mode::ArmedRecord:
            ImGui::TextColored(kWarn, "Armed: load a save, recording starts when it's loaded");
            ImGui::SameLine();
            if (ImGui::Button("Cancel##rec")) replay::ToggleRecord();
            break;
        case replay::Mode::Recording: {
            uint32_t frames = replay::RecordedFrames();
            ImGui::TextColored(kBad, "RECORDING frame %u (%.1f s)", frames,
                               frames / std::max(1.0f, determinism::EffectiveFps()));
            ImGui::SameLine();
            if (ImGui::Button(("Stop" + KeyHint(Action::StopInputs) + "##recstop").c_str())) replay::Stop();
            ImGui::SameLine();
            DrawRewindButton("");
            ImGui::TextDisabled(replay::ThroughLoads() ? "%s, goes on through loading screens until you stop it"
                                                       : "%s, ends by itself at the next loading screen",
                                last.c_str());
            if (replay::ReplayStatus s = replay::Status(); s.takeOverFrame >= 0) {
                ImGui::TextDisabled("Branch of %s: replayed up to frame %d, your own input from there",
                                    s.file.c_str(), s.takeOverFrame);
            }
            break;
        }
    }
}

// The engine's fixed time step and the random numbers (devlog section 8). Recording and replay
// switch these on by themselves, so most people never need to open this.
void DrawEngineTiming(bool interactive) {
    using hotkeys::Action;
    if (!ImGui::CollapsingHeader("Engine timing")) return;
    // While inputs are recorded, these controls are locked (greyed out): changing how the game
    // runs halfway through would make the recording useless.
    bool locked = determinism::ControlsLocked();
    if (locked) ImGui::TextDisabled("Locked while recording: fixed step, lockstep and reseed stay on");
    ImGui::BeginDisabled(locked);

    bool fixed = determinism::FixedStepOn();
    if (ImGui::Checkbox(("Fixed time step" + KeyHint(Action::ToggleFixedStep) + "##fixed").c_str(), &fixed)) {
        determinism::ToggleFixedStep();
    }
    ImGui::SameLine();
    // Frame rates a fixed step can be set to (frames per game second).
    static constexpr float kFpsChoices[] = {30.0f, 60.0f, 100.0f, 120.0f, 144.0f, 200.0f, 250.0f};
    char current[16];
    snprintf(current, sizeof(current), "%.0f fps", determinism::FixedStepFps());
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6.0f);
    if (ImGui::BeginCombo("##fixedfps", current)) {
        if (!interactive) ImGui::CloseCurrentPopup();
        for (float fps : kFpsChoices) {
            char label[16];
            snprintf(label, sizeof(label), "%.0f fps", fps);
            if (ImGui::Selectable(label, fps == determinism::FixedStepFps())) determinism::SetFixedStepFps(fps);
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    bool followCap = determinism::FollowCap();
    if (ImGui::Checkbox("Follow fps cap", &followCap)) determinism::ToggleFollowCap();
    if (determinism::FollowCap() && determinism::EffectiveFps() != determinism::FixedStepFps()) {
        ImGui::TextDisabled("The fixed step uses %.0f fps (your fps cap)", determinism::EffectiveFps());
    }
    bool lockstep = determinism::LockstepClock();
    if (ImGui::Checkbox("Lockstep clock (game thread)", &lockstep)) determinism::ToggleLockstepClock();
    ImGui::SameLine();
    ImGui::TextDisabled(timectl::LockstepActive() ? "active" : "(works with the fixed step)");
    if (determinism::LaunchedWithBenchmark()) {
        ImGui::TextColored(kWarn, "-BENCHMARK on the command line: always fixed");
    }
    bool onLoad = determinism::ReseedOnLoad();
    if (ImGui::Checkbox("Reseed each load (start + end)", &onLoad)) determinism::ToggleReseedOnLoad();
    ImGui::SameLine();
    if (ImGui::Button(("Reseed now" + KeyHint(Action::Reseed) + "##reseed").c_str())) determinism::ReseedNow();
    ImGui::EndDisabled();
}

}  // namespace

void DrawTasTab(bool interactive) {
    if (!determinism::Available()) {
        ImGui::TextDisabled("The TAS tools need Dishonored patch 1.2");
        return;
    }
    DrawInputs(interactive);
    ImGui::Spacing();
    DrawEngineTiming(interactive);
}

}  // namespace tas::panel
