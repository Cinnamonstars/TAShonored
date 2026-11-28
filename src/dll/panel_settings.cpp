// The panel's Settings tab: hotkeys, what the panel shows, and the other settings. Every change
// applies at once and is saved to settings.ini.
#include <imgui.h>

#include <climits>
#include <string>

#include "determinism.h"
#include "hotkeys.h"
#include "noblind.h"
#include "overlay.h"
#include "panel.h"
#include "pickups.h"
#include "replay.h"
#include "settings.h"
#include "trail.h"
#include "triggers.h"

namespace tas::panel {
namespace {

Options g_options;

// Sliders edit a copy and hand the new value over when the slider is let go, because each
// change writes settings.ini. `copy` lives across frames (static at the call site).
template <class T>
struct SliderCopy {
    T value{};
    bool editing = false;
};
// Returns true on the frame the slider is let go after a change; the new value is in copy.value.
bool Slider(const char* label, SliderCopy<float>& copy, float current, float min, float max, const char* format) {
    if (!copy.editing) copy.value = current;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.0f);
    ImGui::SliderFloat(label, &copy.value, min, max, format);
    copy.editing = ImGui::IsItemActive();
    return ImGui::IsItemDeactivatedAfterEdit();
}
bool Drag(const char* label, SliderCopy<int>& copy, int current, int min, int max) {
    if (!copy.editing) copy.value = current;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.0f);
    ImGui::DragInt(label, &copy.value, 1.0f, min, max);
    copy.editing = ImGui::IsItemActive();
    return ImGui::IsItemDeactivatedAfterEdit();
}

void DrawHotkeys() {
    using hotkeys::Action;
    int capturing = hotkeys::Capturing();
    if (capturing >= 0) {
        ImGui::TextColored(kWarn, "Press the new key for \"%s\" (Esc: cancel)", hotkeys::Description(Action(capturing)));
    } else {
        ImGui::TextDisabled("Set, then press the key. Hold Ctrl, Shift or Alt with it to include them.");
    }
    if (!ImGui::BeginTable("##hotkeys", 3, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) return;
    for (int i = 0; i < int(Action::Count); ++i) {
        auto action = Action(i);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(hotkeys::Description(action));
        ImGui::TableNextColumn();
        std::string key = hotkeys::Label(action);
        if (capturing == i) {
            ImGui::TextColored(kWarn, "press a key...");
        } else if (key.empty()) {
            ImGui::TextDisabled("none");
        } else if (hotkeys::Conflicts(action)) {
            ImGui::TextColored(kBad, "%s (also used by another)", key.c_str());
        } else {
            ImGui::TextUnformatted(key.c_str());
        }
        ImGui::TableNextColumn();
        ImGui::PushID(i);
        if (ImGui::SmallButton("Set")) hotkeys::StartCapture(action);
        ImGui::SameLine();
        if (ImGui::SmallButton("Clear")) hotkeys::Clear(action);
        ImGui::PopID();
    }
    ImGui::EndTable();
}

void DrawPanelOptions(bool interactive) {
    int click = overlay::ClickButtonIndex();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);
    if (ImGui::BeginCombo("Mouse button that clicks the panel", overlay::ClickButtonName(click))) {
        if (!interactive) ImGui::CloseCurrentPopup();
        for (int i = 0; i < overlay::ClickButtonCount(); ++i) {
            if (ImGui::Selectable(overlay::ClickButtonName(i), i == click)) overlay::SetClickButton(i);
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("The game sees the click too: with Left, the Esc menu item under the panel gets clicked");
    }
    if (ImGui::Checkbox("Position and velocity numbers", &g_options.positionNumbers)) {
        settings::SetBool(L"Panel", L"ShowPositionNumbers", g_options.positionNumbers);
    }
    if (ImGui::Checkbox("Mana graph (last 12 s)", &g_options.manaGraph)) {
        settings::SetBool(L"Panel", L"ShowManaGraph", g_options.manaGraph);
    }
    if (ImGui::Checkbox("Trail color legend", &g_options.trailLegend)) {
        settings::SetBool(L"Panel", L"ShowTrailLegend", g_options.trailLegend);
    }
}

void DrawPracticeOptions() {
    static SliderCopy<float> darkness;
    if (Slider("No-blind: darkest a fade gets", darkness, noblind::MaxDarkness() * 100.0f, 0.0f, 100.0f, "%.0f%%")) {
        noblind::SetMaxDarkness(darkness.value / 100.0f);
    }
    bool pause = trail::PauseWithMenu();
    if (ImGui::Checkbox("Attempt time stops while the Esc menu is open", &pause)) trail::SetPauseWithMenu(pause);

    ImGui::SeparatorText("Pickups shown");
    // Two columns; the table makes each column as wide as its longest label.
    if (ImGui::BeginTable("##pickupkinds", 2, ImGuiTableFlags_SizingFixedFit)) {
        for (int i = 0; i < int(pickups::Category::Count); ++i) {
            auto category = pickups::Category(i);
            bool on = pickups::CategoryOn(category);
            ImGui::TableNextColumn();
            if (ImGui::Checkbox(pickups::CategoryName(category), &on)) pickups::SetCategory(category, on);
        }
        ImGui::EndTable();
    }
    static SliderCopy<float> distance;
    if (Slider("Up to this far away##pickups", distance, pickups::Distance(), 5.0f, 200.0f, "%.0f m")) {
        pickups::SetDistance(distance.value);
    }

    ImGui::SeparatorText("Triggers and volumes shown");
    for (int i = 0; i < int(triggers::Category::Count); ++i) {
        auto category = triggers::Category(i);
        bool on = triggers::CategoryOn(category);
        if (ImGui::Checkbox(triggers::CategoryName(category), &on)) triggers::SetCategory(category, on);
    }
    static SliderCopy<float> triggerDistance;
    if (Slider("Up to this far away##triggers", triggerDistance, triggers::Distance(), 5.0f, 200.0f, "%.0f m")) {
        triggers::SetDistance(triggerDistance.value);
    }
}

void DrawTasOptions() {
    static SliderCopy<float> rewind;
    if (Slider("Rewind goes back", rewind, replay::RewindSeconds(), 0.5f, 30.0f, "%.1f s")) {
        replay::SetRewindSeconds(rewind.value);
    }
    bool atEnd = replay::TakeOverAtEnd();
    if (ImGui::Checkbox("Take over when a replay reaches its end", &atEnd)) replay::ToggleTakeOverAtEnd();
}

// Numbers for working on TAShonored itself, and the determinism research switches.
void DrawDeveloper(const FrameStats& stats) {
    ImGui::Text("%.0f fps game / %.0f fps real   overlay %.2f ms per frame", stats.gameFps, stats.realFps,
                stats.overlayMs);
    ImGui::Text("  trail %.2f   pickups %.2f   triggers %.2f   panel %.2f ms", stats.trailMs, stats.pickupsMs,
                stats.triggersMs, stats.panelMs);
    if (!determinism::Available()) return;
    ImGui::Text("Engine frame %.3f ms (game time)", determinism::LastDeltaMs());
    determinism::RngInfo rng = determinism::Rng();
    ImGui::Text("rand()  %u per frame on the game thread, %u on others", rng.gameCallsPerFrame,
                rng.otherCallsPerFrame);
    std::string lastSeed = rng.srandCalls ? " (last seed " + std::to_string(rng.lastSrandSeed) + ")" : "";
    ImGui::Text("srand() %u call%s seen%s   -FIXEDSEED %s", rng.srandCalls, rng.srandCalls == 1 ? "" : "s",
                lastSeed.c_str(), rng.launchedWithFixedSeed ? "yes" : "no");

    bool traces = determinism::WriteTraces();
    if (ImGui::Checkbox("Write a trace after each reseed (research)", &traces)) determinism::SetWriteTraces(traces);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Per-frame random-number trace with callers, in the traces folder.\n"
                          "Replays don't need it; it's for finding what still drifts.");
    }
    static SliderCopy<float> length;
    if (Slider("Trace length", length, determinism::TraceLength(), 1.0f, 120.0f, "%.0f s")) {
        determinism::SetTraceLength(length.value);
    }
    ImGui::BeginDisabled(determinism::ControlsLocked());
    static SliderCopy<int> seed;
    if (Drag("Seed for reseeding", seed, int(determinism::Seed()), 0, INT_MAX)) {
        determinism::SetSeed(uint32_t(seed.value));
    }
    ImGui::EndDisabled();
    if (determinism::Tracing()) {
        ImGui::TextColored(kGood, "Tracing %.1f / %.0f s (seed %u): hands off", determinism::TraceSeconds(),
                           determinism::TraceLength(), rng.seed);
    } else if (std::string last = determinism::LastTraceFile(); !last.empty()) {
        ImGui::TextDisabled("Last trace: traces\\%s", last.c_str());
    }
}

}  // namespace

const Options& Opts() { return g_options; }

void LoadOptions() {
    g_options.positionNumbers = settings::GetBool(L"Panel", L"ShowPositionNumbers", false);
    g_options.manaGraph = settings::GetBool(L"Panel", L"ShowManaGraph", false);
    g_options.trailLegend = settings::GetBool(L"Panel", L"ShowTrailLegend", false);
    g_options.tab = settings::GetInt(L"Panel", L"Tab", 0);
}

void SetTab(int tab) {
    g_options.tab = tab;
    settings::SetInt(L"Panel", L"Tab", tab);
}

void DrawSettingsTab(bool interactive, const FrameStats& stats) {
    if (ImGui::CollapsingHeader("Hotkeys")) DrawHotkeys();
    if (ImGui::CollapsingHeader("Panel")) DrawPanelOptions(interactive);
    if (ImGui::CollapsingHeader("Practice")) DrawPracticeOptions();
    if (determinism::Available() && ImGui::CollapsingHeader("TAS")) DrawTasOptions();
    if (ImGui::CollapsingHeader("Developer")) DrawDeveloper(stats);
}

}  // namespace tas::panel
