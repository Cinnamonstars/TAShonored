// The input editor window: a "piano roll" of a recording (devlog section 18). Each row is a frame,
// each key column shows where that key is held. The panel only gets the mouse, so everything is
// done with it:
// - click a key cell to hold or release the key on that frame; keep the button down and move
//   over more cells in the same column to paint them the same way;
// - drag a MouseX / MouseY cell sideways to change how far the mouse moved on that frame;
// - click a frame number to select it, for Insert / Delete and "Replay to here".
// The file model (what an edit does to the events and the key reads) is tasinputs_edit.cpp.
// Render thread only. Edits never touch the original file: Save writes "<name>-edit<n>".
#include <imgui.h>

#include <windows.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "panel.h"
#include "replay.h"
#include "tasinputs_edit.h"

namespace tas::panel {
namespace {

// Keys the "Add key column" list offers (columns for the keys the file uses are there already).
constexpr const char* kAddableKeys[] = {
    "W", "A", "S", "D", "SpaceBar", "LeftShift", "LeftControl", "C", "E", "Q", "R", "F", "Tab",
    "LeftMouseButton", "RightMouseButton", "MiddleMouseButton", "ThumbMouseButton", "ThumbMouseButton2",
    "One", "Two", "Three", "Four", "Five", "Six", "Seven", "Eight", "Nine", "Zero",
};

struct Editor {
    bool open = false;
    tasedit::Doc doc;
    bool dirty = false;           // edits since the last save
    int selected = 0;             // the selected frame
    int scrollTo = -1;            // scroll this frame into view on the next draw
    int count = 1;                // how many frames Insert / Delete take
    int paintColumn = -1;         // painting: the column the press started in
    bool paintValue = false;      // ...and what it sets the cells to
    bool closeAsked = false;      // Close clicked once with unsaved edits
    std::string message;          // the last action's result
    bool messageBad = false;
};
Editor g_editor;

std::string NameOf(const std::wstring& path) {
    std::string name;
    for (size_t i = path.find_last_of(L'\\') + 1; i < path.size(); ++i) name.push_back(char(path[i]));
    return name;
}

void Say(const std::string& text, bool bad = false) {
    g_editor.message = text;
    g_editor.messageBad = bad;
}

// Short column titles; the full key name is in the header's tooltip.
std::string ShortName(const std::string& key) {
    if (key == "LeftMouseButton") return "LMB";
    if (key == "RightMouseButton") return "RMB";
    if (key == "MiddleMouseButton") return "MMB";
    if (key == "ThumbMouseButton") return "M4";
    if (key == "ThumbMouseButton2") return "M5";
    if (key == "SpaceBar") return "Space";
    if (key == "LeftShift") return "LShift";
    if (key == "RightShift") return "RShift";
    if (key == "LeftControl") return "LCtrl";
    if (key == "RightControl") return "RCtrl";
    return key;
}

bool Load(const std::wstring& path) {
    std::string error;
    tasedit::Doc doc;
    if (!tasedit::Load(path, doc, error)) {
        Say("Can't open: " + error, true);
        return false;
    }
    g_editor.doc = std::move(doc);
    g_editor.dirty = false;
    g_editor.closeAsked = false;
    g_editor.selected = std::min(g_editor.selected, int(g_editor.doc.frames.size()) - 1);
    return true;
}

// Writes the edits next to the original as "<name>-edit<n>.tasinputs" (the first n not taken;
// an edit of an edit counts on from the same name), then edits that file from there.
bool SaveAsNew(std::wstring& saved) {
    const std::wstring& path = g_editor.doc.path;
    std::wstring folder = path.substr(0, path.find_last_of(L'\\') + 1);
    std::wstring stem = path.substr(folder.size());
    if (stem.size() > 10 && stem.substr(stem.size() - 10) == L".tasinputs") stem.resize(stem.size() - 10);
    if (size_t edit = stem.rfind(L"-edit"); edit != std::wstring::npos && edit + 5 < stem.size() &&
                                            stem.find_first_not_of(L"0123456789", edit + 5) == std::wstring::npos) {
        stem.resize(edit);
    }
    for (int n = 1; n < 1000; ++n) {
        std::wstring candidate = folder + stem + L"-edit" + std::to_wstring(n) + L".tasinputs";
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
        std::string error;
        if (!tasedit::Save(candidate, g_editor.doc, error)) {
            Say("Can't save: " + error, true);
            return false;
        }
        saved = candidate;
        // Carry on with the saved file: its checkpoints after the edit are gone, so later
        // edits only drop their own.
        Load(candidate);
        Say("Saved as " + NameOf(candidate));
        return true;
    }
    Say("Can't save: too many edits of this recording", true);
    return false;
}

// Save, then replay the new file from its save up to the selected frame and pause there: the
// TAS tab's Replay with "Fast-forward to frame".
void ReplayToHere() {
    if (replay::GetMode() != replay::Mode::Idle) {
        Say("Stop the recording or replay first", true);
        return;
    }
    int frame = g_editor.selected;
    std::wstring saved;
    if (!SaveAsNew(saved)) return;
    std::string name = NameOf(saved);
    std::vector<std::string> files = replay::Recordings(true);
    auto found = std::find(files.begin(), files.end(), name);
    if (found == files.end() || _wcsicmp(replay::RecordingsFolder().c_str(), saved.substr(0, saved.find_last_of(L'\\')).c_str()) != 0) {
        Say("Saved as " + name + ". It's for another map: go there to replay it", true);
        return;
    }
    replay::SelectRecording(int(found - files.begin()));
    replay::SetPauseAtOn(true);
    replay::SetPauseAtFrame(frame);
    replay::ToggleReplay();
    Say("Replaying " + name + " up to frame " + std::to_string(frame));
}

void Edited() {
    g_editor.dirty = true;
    g_editor.closeAsked = false;
}

// One key cell: filled where the key is held, brighter where it's pressed. Pressing on it
// toggles it and starts painting; moving over other cells of the column with the button down
// paints them too.
void KeyCell(int column, int frame, float width, float height) {
    tasedit::Doc& doc = g_editor.doc;
    bool held = doc.held[size_t(column)][size_t(frame)] != 0;
    bool before = tasedit::HeldBefore(doc, size_t(column), doc.held[size_t(column)], uint32_t(frame));
    ImVec2 min = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##cell", ImVec2(width, height));
    if (ImGui::IsItemActivated()) {
        g_editor.paintColumn = column;
        g_editor.paintValue = !held;
        tasedit::SetHeld(doc, column, uint32_t(frame), uint32_t(frame), g_editor.paintValue);
        Edited();
    } else if (g_editor.paintColumn == column && ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
               ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && held != g_editor.paintValue) {
        tasedit::SetHeld(doc, column, uint32_t(frame), uint32_t(frame), g_editor.paintValue);
        Edited();
    }
    held = doc.held[size_t(column)][size_t(frame)] != 0;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    ImVec2 max(min.x + width, min.y + height);
    if (held) {
        ImU32 color = !before ? IM_COL32(120, 220, 255, 255) : IM_COL32(60, 140, 200, 230);  // press / held
        draw->AddRectFilled(ImVec2(min.x + 1.0f, min.y), ImVec2(max.x - 1.0f, max.y), color);
    } else if (ImGui::IsItemHovered()) {
        draw->AddRectFilled(min, max, IM_COL32(255, 255, 255, 30));
    }
}

// A MouseX / MouseY cell: dragged sideways to change the value (whole mouse counts).
void AxisCell(int frame, const char* axis) {
    tasedit::Doc& doc = g_editor.doc;
    float value = tasedit::MouseAxis(doc, uint32_t(frame), axis);
    float edited = value;
    if (value == 0.0f) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::SetNextItemWidth(-FLT_MIN);
    bool changed = ImGui::DragFloat("##axis", &edited, 0.25f, -100000.0f, 100000.0f, "%.0f",
                                    ImGuiSliderFlags_NoInput);  // no typing: the panel gets no keyboard
    if (value == 0.0f) ImGui::PopStyleColor();
    edited = std::round(edited);
    if (changed && edited != value) {
        tasedit::SetMouseAxis(doc, uint32_t(frame), axis, edited);
        Edited();
    }
}

void DrawToolbar() {
    tasedit::Doc& doc = g_editor.doc;
    int frames = int(doc.frames.size());
    ImGui::Text("%s   %d frames, %.1f s", NameOf(doc.path).c_str(), frames,
                frames > 0 ? doc.timeAt.back() + 1.0 / std::max(1.0f, doc.fpsAt.back()) : 0.0);
    if (g_editor.dirty) {
        ImGui::SameLine();
        ImGui::TextColored(kWarn, "  unsaved");
    }
    if (doc.firstEdited >= 0) {
        ImGui::TextDisabled("Edited from frame %d: its checkpoints from there on are left out (they'd no longer match)",
                            doc.firstEdited);
    }
    bool idle = replay::GetMode() == replay::Mode::Idle;
    if (ImGui::Button("Save as new")) {
        std::wstring saved;
        SaveAsNew(saved);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!idle);
    if (ImGui::Button(("Replay to here (frame " + std::to_string(g_editor.selected) + ")").c_str())) ReplayToHere();
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Revert")) {
        if (Load(doc.path)) Say("Back to the file as saved");
    }
    ImGui::SameLine();
    if (ImGui::Button(g_editor.closeAsked ? "Close (drop the edits)" : "Close")) {
        if (g_editor.dirty && !g_editor.closeAsked) {
            g_editor.closeAsked = true;
            Say("Unsaved edits: click Close again to drop them", true);
        } else {
            g_editor.open = false;
        }
    }
    if (!g_editor.message.empty()) ImGui::TextColored(g_editor.messageBad ? kWarn : kGood, "%s", g_editor.message.c_str());

    // Go to a frame: the panel gets no mouse wheel, so long files are scrolled with this.
    ImGui::AlignTextToFramePadding();
    ImGui::Text("Frame");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16.0f);
    int frame = g_editor.selected;
    if (ImGui::SliderInt("##goto", &frame, 0, std::max(0, frames - 1), "%d", ImGuiSliderFlags_NoInput)) g_editor.scrollTo = frame;
    for (int step : {-10, -1, 1, 10}) {
        ImGui::SameLine();
        ImGui::PushID(step);
        if (ImGui::SmallButton(step > 0 ? ("+" + std::to_string(step)).c_str() : std::to_string(step).c_str())) {
            frame = std::clamp(frame + step, 0, std::max(0, frames - 1));
            g_editor.scrollTo = frame;
        }
        ImGui::PopID();
    }
    g_editor.selected = frame;

    // Insert / Delete at the selected frame.
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);
    ImGui::SliderInt("##count", &g_editor.count, 1, 100, "%d frames", ImGuiSliderFlags_NoInput);
    ImGui::SameLine();
    if (ImGui::Button("Insert before")) {
        tasedit::InsertFrames(doc, uint32_t(g_editor.selected), uint32_t(g_editor.count));
        Edited();
        Say("Inserted " + std::to_string(g_editor.count) + " frames before frame " + std::to_string(g_editor.selected) +
            " (keys stay as they were)");
    }
    ImGui::SameLine();
    if (ImGui::Button("Delete from here")) {
        int before = int(doc.frames.size());
        if (tasedit::DeleteFrames(doc, uint32_t(g_editor.selected), uint32_t(g_editor.count))) {
            Edited();
            Say("Deleted " + std::to_string(before - int(doc.frames.size())) + " frames from frame " +
                std::to_string(g_editor.selected));
        } else {
            Say("Can't delete those frames: a loading screen is among them (the frames before and after it are "
                "different maps), or that's every frame",
                true);
        }
        g_editor.selected = std::min(g_editor.selected, int(doc.frames.size()) - 1);
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
    if (ImGui::BeginCombo("##addkey", "Add key column")) {
        for (const char* key : kAddableKeys) {
            if (std::find(doc.columns.begin(), doc.columns.end(), key) != doc.columns.end()) continue;
            if (ImGui::Selectable(key)) tasedit::AddColumn(doc, key);
        }
        ImGui::EndCombo();
    }
}

void DrawRoll() {
    tasedit::Doc& doc = g_editor.doc;
    int columns = int(doc.columns.size());
    ImGuiTableFlags flags = ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
                            ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingFixedFit;
    if (!ImGui::BeginTable("##roll", 6 + columns, flags, ImVec2(0.0f, 0.0f))) return;
    float font = ImGui::GetFontSize();
    ImGui::TableSetupScrollFreeze(2, 1);  // the frame number, time and header row stay put
    ImGui::TableSetupColumn("Frame", ImGuiTableColumnFlags_WidthFixed, font * 3.5f);
    ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, font * 3.5f);
    for (const std::string& key : doc.columns) {
        ImGui::TableSetupColumn(ShortName(key).c_str(), ImGuiTableColumnFlags_WidthFixed, font * 2.8f);
    }
    ImGui::TableSetupColumn("MouseX", ImGuiTableColumnFlags_WidthFixed, font * 4.0f);
    ImGui::TableSetupColumn("MouseY", ImGuiTableColumnFlags_WidthFixed, font * 4.0f);
    ImGui::TableSetupColumn("Other", ImGuiTableColumnFlags_WidthFixed, font * 3.0f);
    ImGui::TableSetupColumn("Sync", ImGuiTableColumnFlags_WidthFixed, font * 4.4f);
    // The header row, by hand so a key column's header can show the key's full name on hover.
    ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
    for (int i = 0; i < 6 + columns; ++i) {
        ImGui::TableSetColumnIndex(i);
        ImGui::TableHeader(ImGui::TableGetColumnName(i));
        if (i >= 2 && i < 2 + columns) ImGui::SetItemTooltip("%s", doc.columns[size_t(i - 2)].c_str());
    }

    float rowHeight = ImGui::GetFrameHeight();
    ImGuiListClipper clipper;  // only the rows on screen are drawn: files have tens of thousands
    clipper.Begin(int(doc.frames.size()), rowHeight);
    int scrollTo = g_editor.scrollTo;
    if (scrollTo >= 0 && scrollTo < int(doc.frames.size())) clipper.IncludeItemByIndex(scrollTo);
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            ImGui::TableNextRow(ImGuiTableRowFlags_None, rowHeight);
            ImGui::PushID(row);
            ImGui::TableSetColumnIndex(0);
            char label[16];
            snprintf(label, sizeof(label), "%d", row);
            if (ImGui::Selectable(label, row == g_editor.selected, ImGuiSelectableFlags_None, ImVec2(0.0f, rowHeight))) {
                g_editor.selected = row;
            }
            if (row == scrollTo) {
                ImGui::SetScrollHereY(0.3f);
                g_editor.scrollTo = -1;
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%.3f", doc.timeAt[size_t(row)]);
            for (int c = 0; c < columns; ++c) {
                ImGui::TableSetColumnIndex(2 + c);
                ImGui::PushID(c);
                KeyCell(c, row, ImGui::GetColumnWidth(), rowHeight);
                ImGui::PopID();
            }
            ImGui::TableSetColumnIndex(2 + columns);
            ImGui::PushID("x");
            AxisCell(row, "MouseX");
            ImGui::PopID();
            ImGui::TableSetColumnIndex(3 + columns);
            ImGui::PushID("y");
            AxisCell(row, "MouseY");
            ImGui::PopID();
            ImGui::TableSetColumnIndex(4 + columns);
            std::string other;
            if (int count = tasedit::OtherEvents(doc, uint32_t(row), &other)) {
                ImGui::AlignTextToFramePadding();
                ImGui::Text("%d", count);
                ImGui::SetItemTooltip("%s", other.c_str());
            }
            // A checkpoint the replay compares against (the ones after an edit are dropped).
            ImGui::TableSetColumnIndex(5 + columns);
            const tasedit::Frame& frame = doc.frames[size_t(row)];
            if (frame.load) {  // a loading screen came before this frame: a new map starts here
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(kWarn, "load");
                ImGui::SetItemTooltip("A loading screen before this frame, into %s",
                                      tasedit::LoadsInto(doc, uint32_t(row)).c_str());
                ImGui::SameLine();
            }
            if (frame.check && (doc.firstEdited < 0 || row < doc.firstEdited)) {
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(kGood, "check");
            }
            ImGui::PopID();
        }
    }
    ImGui::EndTable();
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) g_editor.paintColumn = -1;  // painting ends with the press
}

}  // namespace

void OpenEditor(const std::wstring& path) {
    if (g_editor.open && g_editor.dirty && path != g_editor.doc.path) {
        Say("Save or close the edits of " + NameOf(g_editor.doc.path) + " first", true);
        return;
    }
    g_editor.selected = 0;
    g_editor.message.clear();
    if (Load(path)) g_editor.open = true;
}

bool EditorOpen() { return g_editor.open; }

void DrawEditor(bool interactive) {
    if (!g_editor.open) return;
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    if (!interactive) flags |= ImGuiWindowFlags_NoInputs;
    float font = ImGui::GetFontSize();
    ImGui::SetNextWindowPos(ImVec2(font * 30.0f, font * 8.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(font * 48.0f, font * 32.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowBgAlpha(0.85f);
    if (ImGui::Begin("Input editor###tasedit", nullptr, flags)) {
        DrawToolbar();
        if (g_editor.open && !g_editor.doc.frames.empty()) DrawRoll();
    }
    ImGui::End();
}

}  // namespace tas::panel
