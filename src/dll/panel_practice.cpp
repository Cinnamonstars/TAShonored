// The panel's Practice tab: movement and mana readouts, position save/load, the attempt and
// its ghost, and the trail toggles.
#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "game.h"
#include "noblind.h"
#include "overlay.h"
#include "panel.h"
#include "pickups.h"
#include "practice.h"
#include "trail.h"
#include "triggers.h"

namespace tas::panel {
namespace {

// --- Mana history for the graph: one sample every 20 ms, last 12 seconds ---
struct ManaSample {
    float mana;
    float target;  // where regen will take mana
};
constexpr int kHistorySamples = 600;
constexpr double kHistoryInterval = 0.02;
std::array<ManaSample, kHistorySamples> g_history{};
int g_historyHead = 0;  // next slot to write
int g_historyCount = 0;
double g_lastSampleTime = 0.0;

constexpr ImU32 kManaColor = IM_COL32(70, 150, 255, 255);
constexpr ImU32 kRegenColor = IM_COL32(120, 170, 255, 110);
constexpr ImU32 kTickColor = IM_COL32(0, 0, 0, 200);
constexpr ImU32 kFrameColor = IM_COL32(255, 255, 255, 90);
constexpr ImU32 kBackgroundColor = IM_COL32(15, 15, 25, 220);

// Our own mana bar: exact value and blinks, queued regen in a lighter color, a tick every 20
// (one blink).
void DrawManaBar(const game::PlayerSnapshot& p, float width) {
    float height = ImGui::GetFontSize() * 1.4f;
    float maxMana = p.manaMax > 0 ? float(p.manaMax) : 100.0f;
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, height));  // reserve the space in the window layout
    auto x = [&](float m) { return pos.x + width * std::clamp(m / maxMana, 0.0f, 1.0f); };

    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height), kBackgroundColor);
    if (p.regenRemaining > 0) {
        draw->AddRectFilled(ImVec2(x(float(p.mana)), pos.y), ImVec2(x(float(p.RegenTarget())), pos.y + height),
                            kRegenColor);
    }
    draw->AddRectFilled(pos, ImVec2(x(float(p.mana)), pos.y + height), kManaColor);
    for (int m = game::kBlinkManaCost; m < int(maxMana); m += game::kBlinkManaCost) {
        draw->AddLine(ImVec2(x(float(m)), pos.y), ImVec2(x(float(m)), pos.y + height), kTickColor, 2.0f);
    }
    draw->AddRect(pos, ImVec2(pos.x + width, pos.y + height), kFrameColor);

    char label[48];
    int blinks = p.mana / game::kBlinkManaCost;
    snprintf(label, sizeof(label), "%d / %d   %d blink%s", p.mana, p.manaMax, blinks, blinks == 1 ? "" : "s");
    ImVec2 textSize = ImGui::CalcTextSize(label);
    draw->AddText(ImVec2(pos.x + (width - textSize.x) * 0.5f, pos.y + (height - textSize.y) * 0.5f),
                  IM_COL32_WHITE, label);
}

// Mana (solid) and regen target (faint) over the last 12 seconds, newest on the right.
void DrawManaGraph(float maxMana, float width) {
    float height = ImGui::GetFontSize() * 4.0f;
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, height));
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Mana over the last 12 s (faint = regen target)");
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height), kBackgroundColor);
    for (int m = game::kBlinkManaCost; m < int(maxMana); m += game::kBlinkManaCost) {
        float y = pos.y + height - height * float(m) / maxMana;
        draw->AddLine(ImVec2(pos.x, y), ImVec2(pos.x + width, y), IM_COL32(255, 255, 255, 25));
    }
    draw->AddRect(pos, ImVec2(pos.x + width, pos.y + height), kFrameColor);
    if (g_historyCount < 2) return;

    static std::array<ImVec2, kHistorySamples> manaLine, targetLine;
    int first = kHistorySamples - g_historyCount;  // empty space on the left until the buffer fills
    for (int i = 0; i < g_historyCount; ++i) {
        const ManaSample& s = g_history[(g_historyHead - g_historyCount + i + kHistorySamples) % kHistorySamples];
        float px = pos.x + width * float(first + i) / float(kHistorySamples - 1);
        manaLine[i] = ImVec2(px, pos.y + height - height * std::clamp(s.mana / maxMana, 0.0f, 1.0f));
        targetLine[i] = ImVec2(px, pos.y + height - height * std::clamp(s.target / maxMana, 0.0f, 1.0f));
    }
    draw->AddPolyline(targetLine.data(), g_historyCount, kRegenColor, ImDrawFlags_None, 1.5f);
    draw->AddPolyline(manaLine.data(), g_historyCount, kManaColor, ImDrawFlags_None, 2.0f);
}

// Speed and health on one line; the raw numbers only if the Settings tab asks for them.
void DrawMovement(const game::PlayerSnapshot& p) {
    // Unreal Engine is Z-up, so "horizontal" speed is the X/Y part of velocity.
    float horizontal = std::sqrt(p.velocity.x * p.velocity.x + p.velocity.y * p.velocity.y);
    float total = std::sqrt(horizontal * horizontal + p.velocity.z * p.velocity.z);
    ImGui::Text("Speed %6.1f   horizontal %6.1f   health %d", total, horizontal, p.health);
    if (Opts().positionNumbers) {
        ImGui::Text("Pos   %10.2f %10.2f %10.2f", p.position.x, p.position.y, p.position.z);
        ImGui::Text("Vel   %10.2f %10.2f %10.2f", p.velocity.x, p.velocity.y, p.velocity.z);
    }
}

// The bar, plus lines that only show while something is happening: regen queued, blink aimed.
void DrawMana(const game::PlayerSnapshot& p) {
    float width = ImGui::GetFontSize() * 26.0f;
    DrawManaBar(p, width);
    if (p.regenRemaining > 0) {
        // When regen will reach the next blink's worth of mana (e.g. 60 = three blinks).
        int nextBlinkMana = (p.mana / game::kBlinkManaCost + 1) * game::kBlinkManaCost;
        if (nextBlinkMana <= p.RegenTarget()) {
            float seconds = std::max(0.0f, p.regenCountdown) + float(nextBlinkMana - p.mana - 1) * game::kRegenStepTime;
            ImGui::Text("%d blinks (%d mana) in %.2f s", nextBlinkMana / game::kBlinkManaCost, nextBlinkMana, seconds);
        }
        if (p.regenInProgress) {
            ImGui::Text("Regen  +%d -> %d, done in %.2f s", p.regenRemaining, p.RegenTarget(),
                        p.SecondsToRegenTarget());
        } else {
            ImGui::Text("Regen  starts in %.2f s  (+%d -> %d, done in %.2f s)", std::max(0.0f, p.regenCountdown),
                        p.regenRemaining, p.RegenTarget(), p.SecondsToRegenTarget());
        }
    }
    if (p.hasBlink && p.blinkAiming) {
        float dx = p.blinkTarget.x - p.position.x, dy = p.blinkTarget.y - p.position.y;
        ImGui::Text("Aim    %.0f away horizontally, height %+.0f   (range %.0f)", std::sqrt(dx * dx + dy * dy),
                    p.blinkTarget.z - p.position.z, p.blinkRange);
    }
    if (Opts().manaGraph) DrawManaGraph(p.manaMax > 0 ? float(p.manaMax) : 100.0f, width);
}

void DrawPracticeTools(bool interactive) {
    using hotkeys::Action;
    std::string save = hotkeys::Label(Action::SavePosition), load = hotkeys::Label(Action::LoadPosition);
    if (practice::HasSaved()) {
        ImGui::Text("Position [%s] save [%s] load   saved in %s", save.c_str(), load.c_str(),
                    practice::SavedLevel().c_str());
    } else {
        ImGui::Text("Position [%s] save [%s] load   nothing saved", save.c_str(), load.c_str());
    }
    trail::AttemptInfo attempt = trail::Attempt();
    ImGui::Text("Attempt  %.1f s, %d blink%s%s", attempt.seconds, attempt.blinks, attempt.blinks == 1 ? "" : "s",
                game::IsPauseMenuOpen() && trail::PauseWithMenu() ? "  (paused: game menu open)" : "");
    if (attempt.complete) {
        ImGui::TextColored(kGood, "         mission complete (attempt ends at the next load)");
    }
    if (std::string split = trail::LastSplit(); !split.empty()) ImGui::Text("Split    %s", split.c_str());

    // The ghost you're racing; the list picks another (best run, last attempt, ghost files).
    trail::GhostInfo ghost = trail::Ghost();
    char preview[200];
    if (ghost.present) {
        snprintf(preview, sizeof(preview), "%s (%.1f s%s)", ghost.label.c_str(), ghost.seconds,
                 ghost.complete ? ", complete" : "");
    } else {
        snprintf(preview, sizeof(preview), "none yet for this map");
    }
    ImGui::AlignTextToFramePadding();  // line the label up with the list box next to it
    ImGui::Text("Ghost   ");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 24.0f);
    if (ImGui::BeginCombo("##ghost", preview)) {
        if (!interactive) ImGui::CloseCurrentPopup();  // e.g. the Esc menu closed while it was open
        // Inside BeginCombo the "window" is the drop-down: it appears on the frame it opens,
        // which is when the ghosts folder is scanned again.
        std::vector<std::string> choices = trail::GhostChoices(ImGui::IsWindowAppearing());
        int selected = trail::SelectedGhostChoice();
        for (int i = 0; i < int(choices.size()); ++i) {
            ImGui::PushID(i);
            if (ImGui::Selectable(choices[i].c_str(), i == selected)) trail::SelectGhostChoice(i);
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    if (ghost.present && ghost.finished) {
        ImGui::TextDisabled("%s", ghost.complete ? "         ghost has completed the mission"
                                                 : "         ghost has finished its run");
    } else if (ghost.present && !ghost.mapNow.empty() && ghost.mapNow != game::LevelName()) {
        ImGui::TextDisabled("         ghost is in %s now", ghost.mapNow.c_str());
    }

    // Toggles and actions. Checkbox flips the bool it's given and returns true when clicked;
    // we then flip the real setting.
    bool trailShown = trail::Visible();
    if (ImGui::Checkbox(("Trail" + KeyHint(Action::ToggleTrail) + "##trail").c_str(), &trailShown)) trail::Toggle();
    if (ImGui::IsItemHovered()) {  // the colors, explained
        ImGui::BeginTooltip();
        trail::DrawLegend();
        ImGui::EndTooltip();
    }
    ImGui::SameLine();
    bool blinks = trail::BlinksVisible();
    if (ImGui::Checkbox("Blink markers", &blinks)) trail::ToggleBlinks();
    ImGui::SameLine();
    if (noblind::Available()) {
        bool noBlind = noblind::Enabled();
        if (ImGui::Checkbox(("No-blind" + KeyHint(Action::ToggleNoBlind) + "##noblind").c_str(), &noBlind)) {
            noblind::Toggle();
        }
    } else {
        ImGui::TextDisabled("No-blind unavailable (see log)");
    }
    bool pickupsShown = pickups::Visible();
    if (ImGui::Checkbox(("Pickups" + KeyHint(Action::TogglePickups) + "##pickups").c_str(), &pickupsShown)) {
        pickups::Toggle();
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Which pickups and how far: Settings > Practice");
    ImGui::SameLine();
    bool triggersShown = triggers::Visible();
    if (ImGui::Checkbox(("Triggers" + KeyHint(Action::ToggleTriggers) + "##triggers").c_str(), &triggersShown)) {
        triggers::Toggle();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Trigger volumes (yellow) and triggers (orange); faint = switched off.\n"
                          "Invisible walls, pain/water and streaming volumes: Settings > Practice");
    }
    if (ImGui::Button(("New attempt" + KeyHint(Action::RestartAttempt) + "##new").c_str())) {
        trail::NewAttempt();
        overlay::Toast("New attempt");
    }
    ImGui::SameLine();
    if (ImGui::Button(("Export last attempt" + KeyHint(Action::ExportGhost) + "##export").c_str())) {
        trail::ExportGhost();
    }
    if (noblind::Enabled()) {
        ImGui::TextColored(kWarn, "No-blind ON: fades get at most %.0f%% dark", noblind::MaxDarkness() * 100.0f);
    }
    if (Opts().trailLegend) trail::DrawLegend();
}

}  // namespace

std::string KeyHint(hotkeys::Action action) {
    std::string key = hotkeys::Label(action);
    return key.empty() ? key : " [" + key + "]";
}

void RecordManaHistory(const game::PlayerSnapshot& p, double now) {
    if (!p.valid) {
        g_lastSampleTime = 0.0;  // resume cleanly after a loading screen
        return;
    }
    if (g_lastSampleTime == 0.0) g_lastSampleTime = now - kHistoryInterval;
    // Push one sample per elapsed interval, so the time axis stays correct even at 2.5 fps.
    int pushed = 0;
    while (now - g_lastSampleTime >= kHistoryInterval && pushed < kHistorySamples) {
        g_history[g_historyHead] = {float(p.mana), float(p.RegenTarget())};
        g_historyHead = (g_historyHead + 1) % kHistorySamples;
        g_historyCount = std::min(g_historyCount + 1, kHistorySamples);
        g_lastSampleTime += kHistoryInterval;
        ++pushed;
    }
    if (pushed == kHistorySamples) g_lastSampleTime = now;
}

void DrawPracticeTab(const game::PlayerSnapshot& p, bool interactive) {
    if (!p.valid) {
        ImGui::TextDisabled("No player (menu / loading)");
    } else {
        DrawMovement(p);
        DrawMana(p);
    }
    ImGui::Separator();
    DrawPracticeTools(interactive);
}

}  // namespace tas::panel
