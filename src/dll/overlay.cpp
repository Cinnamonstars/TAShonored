#include "overlay.h"

#include <windows.h>
#include <d3d9.h>

#include <imgui.h>
#include <imgui_impl_dx9.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "determinism.h"
#include "game.h"
#include "hotkeys.h"
#include "log.h"
#include "noblind.h"
#include "paths.h"
#include "practice.h"
#include "replay.h"
#include "settings.h"
#include "time_control.h"
#include "trail.h"
#include "world_draw.h"

namespace tas::overlay {
namespace {

bool g_initialized = false;
bool g_initFailed = false;
IDirect3DDevice9* g_device = nullptr;

// Shared between the render thread and the hotkey thread, hence atomic.
std::atomic<HWND> g_window{nullptr};
std::atomic<bool> g_panelVisible{true};
std::atomic<bool> g_layoutMode{false};  // panel can be dragged with the mouse
std::atomic<bool> g_unloadRequested{false};
std::string g_layoutIniPath;  // ImGui keeps a pointer to this, so it must outlive the context
std::atomic<bool> g_shutdownRequested{false};
std::atomic<bool> g_shutdownDone{false};

// Two frame timers: "game" time is the (possibly slowed) clock the engine sees,
// "real" time is the wall clock. At 25% speed: 250 fps game, ~62 fps real.
LARGE_INTEGER g_qpcFrequency{};
LARGE_INTEGER g_lastFrameGame{};
double g_lastFrameReal = 0.0;
double g_gameFrameMs = 0.0;
double g_realFrameMs = 0.0;
double g_overlayMs = 0.0;  // time our overlay takes per frame
float g_imguiDeltaTime = 1.0f / 60.0f;

// The mouse button that clicks the panel (settings.ini [Panel] ClickButton). ImGui sees it as
// its left button. The game sees the click too, which is why the default isn't the left
// button: in the Esc menu that would also click whatever game menu item is under the panel.
struct ClickButton {
    const wchar_t* name;  // as written in settings.ini
    int vk;               // Windows virtual key code
    const char* hint;     // shown in the panel
};
constexpr ClickButton kClickButtons[] = {
    {L"Right", VK_RBUTTON, "right-click"},  {L"Left", VK_LBUTTON, "left-click"},
    {L"Middle", VK_MBUTTON, "middle-click"}, {L"Mouse4", VK_XBUTTON1, "click Mouse4"},
    {L"Mouse5", VK_XBUTTON2, "click Mouse5"},
};
ClickButton g_click = kClickButtons[0];

void LoadClickButton() {
    std::wstring name = settings::GetString(L"Panel", L"ClickButton", kClickButtons[0].name);
    for (const ClickButton& b : kClickButtons) {
        if (_wcsicmp(name.c_str(), b.name) == 0) {
            g_click = b;
            return;
        }
    }
    LOG("settings.ini: unknown [Panel] ClickButton '%ls', using Right", name.c_str());
}

// Short messages ("Position saved") shown for a moment; set from any thread.
std::mutex g_toastLock;
std::string g_toastText;
double g_toastUntil = 0.0;  // real seconds

bool Init(IDirect3DDevice9* device) {
    D3DDEVICE_CREATION_PARAMETERS creation{};
    device->GetCreationParameters(&creation);
    HWND window = creation.hFocusWindow;
    if (!window) {
        IDirect3DSwapChain9* swapChain = nullptr;
        if (SUCCEEDED(device->GetSwapChain(0, &swapChain))) {
            D3DPRESENT_PARAMETERS pp{};
            swapChain->GetPresentParameters(&pp);
            window = pp.hDeviceWindow;
            swapChain->Release();
        }
    }

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    // ImGui saves window positions in this file and restores them next time.
    g_layoutIniPath = paths::DataFileUtf8(L"layout.ini");
    io.IniFilename = g_layoutIniPath.c_str();
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;  // never touch the game's cursor
    ImGui::StyleColorsDark();

    if (!ImGui_ImplWin32_Init(window) || !ImGui_ImplDX9_Init(device)) {
        LOG("ImGui backend init failed");
        ImGui::DestroyContext();
        return false;
    }
    g_device = device;
    g_window = window;
    LoadClickButton();
    QueryPerformanceFrequency(&g_qpcFrequency);
    QueryPerformanceCounter(&g_lastFrameGame);
    g_lastFrameReal = timectl::RealSeconds();
    LOG("Overlay initialized (device %p, window %p)", static_cast<void*>(device), static_cast<void*>(window));
    return true;
}

void Shutdown() {
    ImGui_ImplDX9_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    g_initialized = false;
    g_device = nullptr;
    LOG("Overlay shut down");
}

// Exponential moving average so numbers are readable instead of flickering.
double Smooth(double average, double sample) { return average == 0.0 ? sample : average * 0.95 + sample * 0.05; }

void UpdateFrameTime() {
    LARGE_INTEGER nowGame;
    QueryPerformanceCounter(&nowGame);  // goes through our clock hook: game time
    double gameMs = double(nowGame.QuadPart - g_lastFrameGame.QuadPart) * 1000.0 / double(g_qpcFrequency.QuadPart);
    g_lastFrameGame = nowGame;
    double nowReal = timectl::RealSeconds();
    double realMs = (nowReal - g_lastFrameReal) * 1000.0;
    g_lastFrameReal = nowReal;

    if (gameMs > 0.0) g_gameFrameMs = Smooth(g_gameFrameMs, gameMs);  // 0 while paused: keep the last value
    g_realFrameMs = Smooth(g_realFrameMs, realMs);
    // ImGui's own clock would read game time too, and stop while paused; give it real time.
    g_imguiDeltaTime = float(std::max(realMs / 1000.0, 0.0001));
}

// Big, centered status text while time is slowed or paused (shown even with the panel hidden).
void DrawTimeBanner() {
    char text[96];
    if (timectl::IsPaused()) {
        snprintf(text, sizeof(text), "PAUSED   [%s] step   [%s] resume", hotkeys::Label(hotkeys::Action::Step),
                 hotkeys::Label(hotkeys::Action::Pause));
    } else if (timectl::Speed() < 1.0) {
        snprintf(text, sizeof(text), "SLOW MOTION %.0f%%", timectl::Speed() * 100.0);
    } else {
        return;
    }
    ImFont* font = ImGui::GetFont();
    float size = ImGui::GetFontSize() * 1.6f;
    ImVec2 textSize = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    ImVec2 display = ImGui::GetIO().DisplaySize;
    ImVec2 pos((display.x - textSize.x) * 0.5f, display.y * 0.08f);
    float pad = size * 0.3f;
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    draw->AddRectFilled(ImVec2(pos.x - pad, pos.y - pad), ImVec2(pos.x + textSize.x + pad, pos.y + textSize.y + pad),
                        IM_COL32(0, 0, 0, 170), 4.0f);
    draw->AddText(font, size, pos, IM_COL32(255, 220, 120, 255), text);
}

double NowSeconds() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return double(now.QuadPart) / double(g_qpcFrequency.QuadPart);
}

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

void RecordHistory(const game::PlayerSnapshot& p) {
    if (!p.valid) {
        g_lastSampleTime = 0.0;  // resume cleanly after a loading screen
        return;
    }
    double now = NowSeconds();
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

constexpr ImU32 kManaColor = IM_COL32(70, 150, 255, 255);
constexpr ImU32 kRegenColor = IM_COL32(120, 170, 255, 110);
constexpr ImU32 kTickColor = IM_COL32(0, 0, 0, 200);
constexpr ImU32 kFrameColor = IM_COL32(255, 255, 255, 90);
constexpr ImU32 kBackgroundColor = IM_COL32(15, 15, 25, 220);

// Our own mana bar: exact value, queued regen in a lighter color, a tick every 20 (one blink).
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

    char label[32];
    snprintf(label, sizeof(label), "%d / %d", p.mana, p.manaMax);
    ImVec2 textSize = ImGui::CalcTextSize(label);
    draw->AddText(ImVec2(pos.x + (width - textSize.x) * 0.5f, pos.y + (height - textSize.y) * 0.5f),
                  IM_COL32_WHITE, label);
}

// Mana (solid) and regen target (faint) over the last 12 seconds, newest on the right.
void DrawManaGraph(float maxMana, float width) {
    float height = ImGui::GetFontSize() * 4.0f;
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, height));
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

void DrawManaSection(const game::PlayerSnapshot& p) {
    float width = ImGui::GetFontSize() * 26.0f;
    DrawManaBar(p, width);
    ImGui::Text("Blinks available: %d", p.mana / game::kBlinkManaCost);
    // When regen will reach the next blink's worth of mana (e.g. 60 = three blinks).
    int nextBlinkMana = (p.mana / game::kBlinkManaCost + 1) * game::kBlinkManaCost;
    if (p.regenRemaining > 0 && nextBlinkMana <= p.RegenTarget()) {
        float seconds = std::max(0.0f, p.regenCountdown) + float(nextBlinkMana - p.mana - 1) * game::kRegenStepTime;
        ImGui::Text("%d blinks (%d mana) in %.2f s", nextBlinkMana / game::kBlinkManaCost, nextBlinkMana, seconds);
    }
    if (p.regenRemaining > 0) {
        if (p.regenInProgress) {
            ImGui::Text("Regen  +%d -> %d, done in %.2f s", p.regenRemaining, p.RegenTarget(),
                        p.SecondsToRegenTarget());
        } else {
            ImGui::Text("Regen  starts in %.2f s  (+%d -> %d, done in %.2f s)", std::max(0.0f, p.regenCountdown),
                        p.regenRemaining, p.RegenTarget(), p.SecondsToRegenTarget());
        }
    } else {
        ImGui::TextDisabled("Regen  idle");
    }
    if (!p.hasBlink) {
        ImGui::TextDisabled("Blink  not unlocked");
    } else {
        if (p.blinkActive) {
            ImGui::Text("Blink  active %.2f s   (range %.0f)", p.blinkTimer, p.blinkRange);
        } else {
            ImGui::TextDisabled("Blink  idle   (range %.0f)", p.blinkRange);
        }
        if (p.blinkAiming) {
            float dx = p.blinkTarget.x - p.position.x, dy = p.blinkTarget.y - p.position.y;
            ImGui::Text("Aim    %.0f away horizontally, height %+.0f", std::sqrt(dx * dx + dy * dy),
                        p.blinkTarget.z - p.position.z);
        }
    }
    DrawManaGraph(p.manaMax > 0 ? float(p.manaMax) : 100.0f, width);
    ImGui::TextDisabled("mana over the last 12 s (faint = regen target)");
}

// Things drawn into the 3D world: trail, ghost, blink target.
void DrawWorld(const game::PlayerSnapshot& p, const std::string& level) {
    if (!p.valid) return;
    world::Camera cam = world::MakeCamera(p.view, ImGui::GetIO().DisplaySize);
    ImDrawList* draw = ImGui::GetBackgroundDrawList();  // behind our panel
    trail::Draw(draw, cam, p.view.location, level);

    if (p.blinkAiming) {
        // A ring on the ground below the destination, a line up to the destination,
        // and the horizontal distance / height difference next to it.
        const ImU32 color = IM_COL32(120, 230, 255, 220);
        world::GroundCircle(draw, cam, p.blinkGround, 40.0f, color, 2.0f);
        world::Line(draw, cam, p.blinkGround, p.blinkTarget, color, 1.5f);
        ImVec2 screen;
        if (world::Project(cam, p.blinkTarget, screen)) {
            float dx = p.blinkTarget.x - p.position.x, dy = p.blinkTarget.y - p.position.y;
            char label[48];
            snprintf(label, sizeof(label), "%.0f  %+.0f", std::sqrt(dx * dx + dy * dy),
                     p.blinkTarget.z - p.position.z);
            draw->AddCircleFilled(screen, 4.0f, color);
            draw->AddText(ImVec2(screen.x + 10.0f, screen.y - 6.0f), color, label);
        }
    }
}

void DrawToast() {
    std::string text;
    {
        std::lock_guard lock(g_toastLock);
        if (timectl::RealSeconds() > g_toastUntil) return;
        text = g_toastText;
    }
    ImVec2 size = ImGui::CalcTextSize(text.c_str());
    ImVec2 display = ImGui::GetIO().DisplaySize;
    ImVec2 pos((display.x - size.x) * 0.5f, display.y * 0.72f);
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    draw->AddRectFilled(ImVec2(pos.x - 8.0f, pos.y - 5.0f), ImVec2(pos.x + size.x + 8.0f, pos.y + size.y + 5.0f),
                        IM_COL32(0, 0, 0, 170), 4.0f);
    draw->AddText(pos, IM_COL32(255, 255, 255, 255), text.c_str());
}

// " [F4]" for an action that has a key, "" for one that doesn't.
std::string KeyHint(hotkeys::Action action) {
    const char* key = hotkeys::Label(action);
    return *key ? std::string(" [") + key + "]" : std::string();
}

// `interactive`: the panel takes the mouse this frame, so its buttons can be clicked.
void DrawPracticeSection(bool interactive) {
    using hotkeys::Action;
    using hotkeys::Label;
    ImGui::SeparatorText("Practice");
    std::string saved = practice::SavedLevel();
    if (practice::HasSaved()) {
        ImGui::Text("Position [%s] save [%s] load   saved in %s", Label(Action::SavePosition),
                    Label(Action::LoadPosition), saved.c_str());
    } else {
        ImGui::Text("Position [%s] save [%s] load   nothing saved", Label(Action::SavePosition),
                    Label(Action::LoadPosition));
    }
    trail::AttemptInfo attempt = trail::Attempt();
    ImGui::Text("Attempt  %.1f s, %d blink%s%s", attempt.seconds, attempt.blinks, attempt.blinks == 1 ? "" : "s",
                game::IsPauseMenuOpen() ? "  (paused: game menu open)" : "");
    if (attempt.complete) {
        ImGui::TextColored(ImVec4(0.5f, 1.0f, 0.5f, 1.0f), "         mission complete (attempt ends at the next load)");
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
    if (ImGui::Button(("New attempt" + KeyHint(Action::RestartAttempt) + "##new").c_str())) {
        trail::NewAttempt();
        Toast("New attempt");
    }
    ImGui::SameLine();
    if (ImGui::Button(("Export last attempt" + KeyHint(Action::ExportGhost) + "##export").c_str())) {
        trail::ExportGhost();
    }
    if (noblind::Enabled()) {
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "No-blind ON: fades get at most %.0f%% dark",
                           noblind::MaxDarkness() * 100.0f);
    }
    trail::DrawLegend();
    if (interactive) {
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "Buttons: %s", g_click.hint);
    } else {
        ImGui::TextDisabled("Buttons: open the Esc menu (or [%s]), then %s", Label(Action::MovePanel), g_click.hint);
    }
}

// Research tools for exact replays: the engine's fixed time step and the random numbers.
void DrawDeterminismSection(bool interactive) {
    using hotkeys::Action;
    if (!determinism::Available()) return;
    ImGui::SeparatorText("Determinism (research)");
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
    ImGui::Text("Engine frame %.3f ms   fixed step uses %.0f fps%s", determinism::LastDeltaMs(),
                determinism::EffectiveFps(),
                determinism::FollowCap() && determinism::EffectiveFps() != determinism::FixedStepFps()
                    ? " (your fps cap)"
                    : "");
    bool lockstep = determinism::LockstepClock();
    if (ImGui::Checkbox("Lockstep clock (game thread)", &lockstep)) determinism::ToggleLockstepClock();
    ImGui::SameLine();
    ImGui::TextDisabled(timectl::LockstepActive() ? "active" : "(works with the fixed step)");
    if (determinism::LaunchedWithBenchmark()) {
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "-BENCHMARK on the command line: always fixed");
    }

    determinism::RngInfo rng = determinism::Rng();
    ImGui::Text("rand()  %u per frame on the game thread, %u on others", rng.gameCallsPerFrame,
                rng.otherCallsPerFrame);
    std::string lastSeed = rng.srandCalls ? " (last seed " + std::to_string(rng.lastSrandSeed) + ")" : "";
    ImGui::Text("srand() %u call%s seen%s   -FIXEDSEED %s", rng.srandCalls, rng.srandCalls == 1 ? "" : "s",
                lastSeed.c_str(), rng.launchedWithFixedSeed ? "yes" : "no");

    bool onLoad = determinism::ReseedOnLoad();
    if (ImGui::Checkbox("Reseed each load (start + end), trace after", &onLoad)) determinism::ToggleReseedOnLoad();
    ImGui::SameLine();
    if (ImGui::Button(("Now" + KeyHint(Action::ReseedTrace) + "##reseed").c_str())) determinism::ReseedAndTrace();
    ImGui::EndDisabled();
    if (determinism::Tracing()) {
        ImGui::TextColored(ImVec4(0.5f, 1.0f, 0.5f, 1.0f), "Tracing %.1f / %.0f s (seed %u): hands off",
                           determinism::TraceSeconds(), determinism::TraceLength(), rng.seed);
    } else if (std::string last = determinism::LastTraceFile(); !last.empty()) {
        ImGui::TextDisabled("Last trace: traces\\%s", last.c_str());
    }
}

// The last replay's result, in colour: green in sync, yellow random numbers drifting, red desync.
void DrawReplayResult(const replay::ReplayStatus& s) {
    if (s.desyncFrame >= 0) {
        ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "DESYNC from frame %d (player %.1f units off)",
                           s.desyncFrame, s.desyncDistance);
    } else if (s.rngDriftFrame >= 0) {
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                           "Player in sync; random numbers differ from frame %d", s.rngDriftFrame);
    } else {
        ImGui::TextColored(ImVec4(0.5f, 1.0f, 0.5f, 1.0f), "In sync");
    }
    if (!s.warning.empty()) ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "Note: %s", s.warning.c_str());
}

// The "take over at the end" checkbox: a replay that reaches its last frame keeps recording your
// own input from there ([Replay] TakeOverAtEnd sets how it starts).
void DrawTakeOverAtEnd() {
    bool atEnd = replay::TakeOverAtEnd();
    if (ImGui::Checkbox("Take over at the end##takeoverend", &atEnd)) replay::ToggleTakeOverAtEnd();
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

// Input recording and replay (milestone 5): arm, load a save, play (or watch), stop. The files
// are plain text in %LOCALAPPDATA%\TAShonored\replays and can be edited in any text editor.
void DrawInputSection(bool interactive) {
    using hotkeys::Action;
    if (!determinism::Available()) return;
    ImGui::SeparatorText("Input recording");
    std::string last = replay::LastFile();
    switch (replay::GetMode()) {
        case replay::Mode::Idle: {
            if (ImGui::Button(("Record from the next load" + KeyHint(Action::RecordInputs) + "##rec").c_str())) {
                replay::ToggleRecord();
            }
            // The recording to replay: newest first; the folder is read again when the list opens.
            std::vector<std::string> files = replay::Recordings(false);
            int selected = replay::SelectedRecording();
            const char* preview = selected < int(files.size()) ? files[selected].c_str() : "no recordings yet";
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
            if (ImGui::Button(("Replay from the next load" + KeyHint(Action::ReplayInputs) + "##play").c_str())) {
                replay::ToggleReplay();
            }
            DrawPauseAt(selected < int(files.size()) ? files[selected] : std::string());
            DrawTakeOverAtEnd();
            if (!last.empty()) DrawRewindButton("the last recording ");
            replay::ReplayStatus s = replay::Status();
            if (s.finished) {
                ImGui::TextDisabled("Last replay: %s, %u of %u frames", s.file.c_str(), s.frame + 1, s.frames);
                DrawReplayResult(s);
            } else if (!last.empty()) {
                ImGui::TextDisabled("Last recording: replays\\%s (%u frames)", last.c_str(), replay::RecordedFrames());
                if (s.takeOverFrame >= 0) {
                    ImGui::TextDisabled("  a branch of %s, your own input from frame %d", s.file.c_str(),
                                        s.takeOverFrame);
                }
            }
            break;
        }
        case replay::Mode::ArmedReplay: {
            replay::ReplayStatus s = replay::Status();
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "Replay armed: load the save %s was recorded from",
                               s.file.c_str());
            ImGui::SameLine();
            if (ImGui::Button("Cancel##play")) replay::ToggleReplay();
            if (s.pauseAt >= 0) ImGui::TextDisabled("It fast-forwards to frame %d and pauses there", s.pauseAt);
            DrawTakeOverAtEnd();
            break;
        }
        case replay::Mode::Replaying: {
            replay::ReplayStatus s = replay::Status();
            ImGui::TextColored(ImVec4(0.6f, 0.8f, 1.0f, 1.0f), "REPLAYING frame %u of %u", s.frame, s.frames);
            ImGui::SameLine();
            if (ImGui::Button(("Stop" + KeyHint(Action::StopInputs) + "##playstop").c_str())) replay::Stop();
            ImGui::SameLine();
            if (replay::TakeOverPending()) {
                ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "taking over at the next frame");
            } else if (ImGui::Button(("Take over" + KeyHint(Action::TakeOver) + "##takeover").c_str())) {
                replay::TakeOver();
            }
            if (s.pauseAt >= 0) {
                ImGui::TextColored(ImVec4(0.6f, 0.8f, 1.0f, 1.0f), "FAST-FORWARD to frame %d, then pause", s.pauseAt);
            }
            DrawReplayResult(s);
            DrawTakeOverAtEnd();
            DrawRewindButton("");
            ImGui::TextDisabled("Your keyboard and mouse don't reach the game while it plays");
            ImGui::TextDisabled("Take over: hold the keys you want, then take over (paused: it starts when you step)");
            break;
        }
        case replay::Mode::ArmedRecord:
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "Armed: load a save, recording starts when it's loaded");
            ImGui::SameLine();
            if (ImGui::Button("Cancel##rec")) replay::ToggleRecord();
            break;
        case replay::Mode::Recording: {
            uint32_t frames = replay::RecordedFrames();
            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "RECORDING frame %u (%.1f s)", frames,
                               frames / std::max(1.0f, determinism::EffectiveFps()));
            ImGui::SameLine();
            if (ImGui::Button(("Stop" + KeyHint(Action::StopInputs) + "##recstop").c_str())) replay::Stop();
            ImGui::SameLine();
            DrawRewindButton("");
            ImGui::TextDisabled("replays\\%s, ends by itself at the next loading screen", last.c_str());
            if (replay::ReplayStatus s = replay::Status(); s.takeOverFrame >= 0) {
                ImGui::TextDisabled("Branch of %s: replayed up to frame %d, your own input from there",
                                    s.file.c_str(), s.takeOverFrame);
            }
            break;
        }
    }
}

// Always visible, even with the panel hidden, so footage recorded with the tool
// loaded can never be mistaken for a legitimate run.
void DrawWatermark() {
    // While recording (or armed) the watermark says so, even with the panel hidden.
    replay::Mode mode = replay::GetMode();
    const char* text = mode == replay::Mode::Recording     ? "TAShonored " TASHONORED_VERSION " - PRACTICE TOOL - REC"
                       : mode == replay::Mode::ArmedRecord ? "TAShonored " TASHONORED_VERSION " - PRACTICE TOOL - REC ARMED"
                       : mode == replay::Mode::Replaying   ? "TAShonored " TASHONORED_VERSION " - PRACTICE TOOL - REPLAY"
                       : mode == replay::Mode::ArmedReplay ? "TAShonored " TASHONORED_VERSION " - PRACTICE TOOL - REPLAY ARMED"
                                                           : "TAShonored " TASHONORED_VERSION " - PRACTICE TOOL";
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    ImVec2 size = ImGui::CalcTextSize(text);
    ImVec2 display = ImGui::GetIO().DisplaySize;
    float pad = 4.0f * ImGui::GetStyle().FontScaleMain;
    ImVec2 pos(display.x - size.x - pad * 3.0f, pad * 2.0f);
    draw->AddRectFilled(ImVec2(pos.x - pad, pos.y - pad), ImVec2(pos.x + size.x + pad, pos.y + size.y + pad),
                        IM_COL32(0, 0, 0, 160), 3.0f);
    draw->AddText(pos, IM_COL32(255, 196, 64, 255), text);
}

// While the panel is interactive (interact mode, or the game's Esc menu is open) we give
// ImGui the mouse: the cursor position, and the click button (right by default) acting as
// ImGui's left button. Otherwise ImGui gets no mouse.
void FeedMouse(const D3DSURFACE_DESC& backBuffer, bool interactive) {
    ImGuiIO& io = ImGui::GetIO();
    // ImGui draws its own cursor, since the game hides the Windows one: always in interact mode,
    // and in the Esc menu (which has the game's cursor) only over our panel. WantCaptureMouse
    // is from the last frame: "the mouse is over an ImGui window".
    io.MouseDrawCursor = g_layoutMode || (interactive && io.WantCaptureMouse);
    POINT cursor{};
    RECT client{};
    HWND window = g_window;
    if (!interactive || !GetCursorPos(&cursor) || !ScreenToClient(window, &cursor) || !GetClientRect(window, &client) ||
        client.right <= 0 || client.bottom <= 0) {
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);  // "no mouse"
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        return;
    }
    // Window pixels -> back buffer pixels (they differ when the game renders at another resolution).
    float x = float(cursor.x) * float(backBuffer.Width) / float(client.right);
    float y = float(cursor.y) * float(backBuffer.Height) / float(client.bottom);
    io.AddMousePosEvent(x, y);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, (GetAsyncKeyState(g_click.vk) & 0x8000) != 0);
}

void DrawPanel(const game::PlayerSnapshot& p, bool interactive) {
    bool layout = g_layoutMode;
    ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing |
                             ImGuiWindowFlags_NoNav;
    if (!interactive) flags |= ImGuiWindowFlags_NoInputs;
    ImGui::SetNextWindowPos(ImVec2(16.0f, 160.0f), ImGuiCond_FirstUseEver);  // later: saved position
    ImGui::SetNextWindowBgAlpha(0.65f);
    if (ImGui::Begin("TAShonored", nullptr, flags)) {
        if (layout) {
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "INTERACT MODE: %s the buttons, drag the panel",
                               g_click.hint);
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "(easiest in the game's Esc menu)  [%s] done",
                               hotkeys::Label(hotkeys::Action::MovePanel));
            ImGui::Separator();
        }
        double gameFps = g_gameFrameMs > 0.0 ? 1000.0 / g_gameFrameMs : 0.0;
        double realFps = g_realFrameMs > 0.0 ? 1000.0 / g_realFrameMs : 0.0;
        ImGui::Text("Game %s   %.0f fps game / %.0f fps real   (overlay %.2f ms)", game::VersionName(), gameFps,
                    realFps, g_overlayMs);
        if (std::string level = game::LevelName(); !level.empty()) ImGui::Text("Map    %s", level.c_str());
        if (timectl::IsPaused()) {
            ImGui::Text("Time   PAUSED (speed %.0f%% on resume)", timectl::Speed() * 100.0);
        } else {
            ImGui::Text("Time   speed %.0f%%", timectl::Speed() * 100.0);
        }

        if (game::GetVersion() == game::Version::Unknown) {
            ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "Unsupported Dishonored.exe (image size 0x%08X)",
                               game::ImageSize());
            ImGui::TextUnformatted("Readouts need patch 1.2. The overlay itself works.");
        } else {
            if (!p.valid) {
                ImGui::TextDisabled("No player (menu / loading)");
            } else {
                // Unreal Engine is Z-up, so "horizontal" speed is the X/Y part of velocity.
                float horizontal = std::sqrt(p.velocity.x * p.velocity.x + p.velocity.y * p.velocity.y);
                float total = std::sqrt(horizontal * horizontal + p.velocity.z * p.velocity.z);

                ImGui::SeparatorText("Movement");
                ImGui::Text("Pos   %10.2f %10.2f %10.2f", p.position.x, p.position.y, p.position.z);
                ImGui::Text("Vel   %10.2f %10.2f %10.2f", p.velocity.x, p.velocity.y, p.velocity.z);
                ImGui::Text("Speed %10.1f   horizontal %8.1f", total, horizontal);

                ImGui::Text("Health %d", p.health);

                ImGui::SeparatorText("Mana");
                DrawManaSection(p);
            }
            DrawPracticeSection(interactive);
            DrawDeterminismSection(interactive);
            DrawInputSection(interactive);
        }
        ImGui::Separator();
        using hotkeys::Action;
        using hotkeys::Label;
        ImGui::TextDisabled("[%s/%s] speed  [%s] 100%%  [%s] pause  [%s] step", Label(Action::Faster),
                            Label(Action::Slower), Label(Action::ResetSpeed), Label(Action::Pause),
                            Label(Action::Step));
        ImGui::TextDisabled("[%s] hide  [%s] interact  [%s] unload", Label(Action::TogglePanel),
                            Label(Action::MovePanel), Label(Action::Unload));
    }
    ImGui::End();
}

void RenderFrame(IDirect3DDevice9* device) {
    IDirect3DSurface9* backBuffer = nullptr;
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer))) return;
    D3DSURFACE_DESC desc{};
    backBuffer->GetDesc(&desc);

    ImGui_ImplDX9_NewFrame();
    ImGui_ImplWin32_NewFrame();
    // Size the UI to the real back buffer (can differ from the window in fullscreen),
    // and scale text up on screens taller than 1080p.
    ImGui::GetIO().DisplaySize = ImVec2(float(desc.Width), float(desc.Height));
    ImGui::GetIO().DeltaTime = g_imguiDeltaTime;
    // The panel takes the mouse in interact mode, and by itself while the Esc menu is open
    // (the game is paused and the cursor is free then).
    bool pauseMenu = game::IsPauseMenuOpen();
    bool interactive = g_panelVisible && (g_layoutMode || pauseMenu);
    FeedMouse(desc, interactive);
    ImGui::GetStyle().FontScaleMain = std::max(1.0f, float(desc.Height) / 1080.0f);
    // Read the player once per frame; the history keeps recording while the panel is hidden.
    game::PlayerSnapshot player;
    if (game::GetVersion() != game::Version::Unknown) player = game::ReadPlayer();
    RecordHistory(player);
    std::string level = game::LevelName();
    trail::Update(player, level,
                  {.loading = game::IsLoading(), .pauseMenu = pauseMenu, .missionStats = game::IsMissionStatsOpen()},
                  NowSeconds());

    ImGui::NewFrame();
    DrawWorld(player, level);
    DrawWatermark();
    DrawTimeBanner();
    DrawToast();
    if (g_panelVisible) DrawPanel(player, interactive);
    ImGui::EndFrame();
    ImGui::Render();

    // The game may have left a different render target bound; draw onto the
    // back buffer, then put everything back the way the game had it.
    IDirect3DSurface9* oldTarget = nullptr;
    device->GetRenderTarget(0, &oldTarget);
    D3DVIEWPORT9 oldViewport{};
    device->GetViewport(&oldViewport);

    device->SetRenderTarget(0, backBuffer);
    if (SUCCEEDED(device->BeginScene())) {
        ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
        device->EndScene();
    }

    if (oldTarget) {
        device->SetRenderTarget(0, oldTarget);
        oldTarget->Release();
    }
    device->SetViewport(&oldViewport);
    backBuffer->Release();
}

}  // namespace

void OnPresent(IDirect3DDevice9* device) {
    if (g_shutdownRequested) {
        if (g_initialized) Shutdown();
        g_shutdownDone = true;
        return;
    }
    if (g_initFailed) return;
    if (!g_initialized) {
        g_initialized = Init(device);
        g_initFailed = !g_initialized;
        if (!g_initialized) return;
    }
    if (device != g_device) {
        // The game created a new device; move our renderer over to it.
        LOG("Device changed %p -> %p, re-initializing renderer", static_cast<void*>(g_device),
            static_cast<void*>(device));
        ImGui_ImplDX9_Shutdown();
        ImGui_ImplDX9_Init(device);
        g_device = device;
    }

    double start = timectl::RealSeconds();
    UpdateFrameTime();
    RenderFrame(device);
    // How long our overlay took this frame (CPU side), shown in the panel.
    g_overlayMs = Smooth(g_overlayMs, (timectl::RealSeconds() - start) * 1000.0);
}

void OnBeforeReset() {
    if (g_initialized) ImGui_ImplDX9_InvalidateDeviceObjects();
}

void OnAfterReset(bool succeeded) {
    if (g_initialized && succeeded) ImGui_ImplDX9_CreateDeviceObjects();
}

HWND GameWindow() { return g_window; }

void TogglePanel() { g_panelVisible = !g_panelVisible; }

bool InteractModeOn() { return g_layoutMode; }
int ClickButtonVk() { return g_click.vk; }

void ToggleLayoutMode() {
    g_layoutMode = !g_layoutMode;
    if (g_layoutMode) g_panelVisible = true;  // can't move a hidden panel
}

void RequestUnload() {
    LOG("Unload hotkey pressed");
    g_unloadRequested = true;
}

bool UnloadRequested() { return g_unloadRequested; }

void Toast(const char* text) {
    std::lock_guard lock(g_toastLock);
    g_toastText = text;
    g_toastUntil = timectl::RealSeconds() + 2.0;
}

bool ShutdownOnRenderThread(int timeoutMs) {
    g_shutdownRequested = true;
    for (int waited = 0; !g_shutdownDone && waited < timeoutMs; waited += 10) Sleep(10);
    return g_shutdownDone;
}

}  // namespace tas::overlay
