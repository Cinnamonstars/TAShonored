#include "overlay.h"

#include <windows.h>
#include <d3d9.h>

#include <imgui.h>
#include <imgui_impl_dx9.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>

#include "game.h"
#include "hotkeys.h"
#include "log.h"
#include "panel.h"
#include "paths.h"
#include "pickups.h"
#include "replay.h"
#include "settings.h"
#include "time_control.h"
#include "trail.h"
#include "triggers.h"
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
std::atomic<bool> g_mouseOverPanel{false};  // the panel takes the mouse and the cursor is over it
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
// The same split by part (Settings > Developer), to see what an optimization should go after.
double g_trailMs = 0.0, g_pickupsMs = 0.0, g_triggersMs = 0.0, g_panelMs = 0.0;
float g_imguiDeltaTime = 1.0f / 60.0f;

// The mouse button that clicks the panel (settings.ini [Panel] ClickButton). ImGui sees it as
// its left button. The overlay only reads the mouse, so the game's input gets the click too;
// replay.cpp's KeepClickFromGame takes it back out while the cursor is over the panel. The
// default isn't the left button because, in the Esc menu, a click the game gets also clicks
// whatever menu item is under the panel.
struct ClickButton {
    const wchar_t* name;  // as written in settings.ini
    const char* label;    // shown in the Settings tab
    int vk;               // Windows virtual key code
    const char* hint;     // shown in the panel
};
constexpr ClickButton kClickButtons[] = {
    {L"Right", "Right", VK_RBUTTON, "right-click"},   {L"Left", "Left", VK_LBUTTON, "left-click"},
    {L"Middle", "Middle", VK_MBUTTON, "middle-click"}, {L"Mouse4", "Mouse4", VK_XBUTTON1, "click Mouse4"},
    {L"Mouse5", "Mouse5", VK_XBUTTON2, "click Mouse5"},
};
constexpr int kClickButtonCount = int(sizeof(kClickButtons) / sizeof(kClickButtons[0]));
// Index into kClickButtons. Atomic: the game thread reads it too (replay.cpp keeps the click
// from the game while recording in interact mode), and the Settings tab can change it.
std::atomic<int> g_click{0};

void LoadClickButton() {
    std::wstring name = settings::GetString(L"Panel", L"ClickButton", kClickButtons[0].name);
    for (int i = 0; i < kClickButtonCount; ++i) {
        if (_wcsicmp(name.c_str(), kClickButtons[i].name) == 0) {
            g_click = i;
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
    panel::LoadOptions();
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
    if (timectl::FastForward()) {  // the trail and highlights are hidden meanwhile (DrawWorld)
        int32_t target = replay::Status().pauseAt;
        if (target >= 0) {
            snprintf(text, sizeof(text), "FAST-FORWARD to frame %d", target);
        } else {
            snprintf(text, sizeof(text), "FAST-FORWARD");
        }
    } else if (timectl::IsPaused()) {
        snprintf(text, sizeof(text), "PAUSED   [%s] step   [%s] resume",
                 hotkeys::Label(hotkeys::Action::Step).c_str(), hotkeys::Label(hotkeys::Action::Pause).c_str());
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

// Things drawn into the 3D world: trail, ghost, blink target.
void DrawWorld(const game::PlayerSnapshot& p, const std::string& level) {
    if (!p.valid || game::IsLoading()) {
        pickups::Clear();
        triggers::Clear();
        return;
    }
    // Fast-forward (a replay on its way to its pause frame) runs as fast as frames can be drawn,
    // so our world drawing is skipped then. Nothing is cleared: it's all back at the pause.
    if (timectl::FastForward()) {
        g_triggersMs = Smooth(g_triggersMs, 0.0);
        g_pickupsMs = Smooth(g_pickupsMs, 0.0);
        g_trailMs = Smooth(g_trailMs, 0.0);
        return;
    }
    world::Camera cam = world::MakeCamera(p.view, ImGui::GetIO().DisplaySize);
    ImDrawList* draw = ImGui::GetBackgroundDrawList();  // behind our panel
    // Each part is timed (real time, smoothed like the overlay total).
    double t0 = timectl::RealSeconds();
    triggers::Draw(draw, cam, p.view.location);  // first: pickups and the trail go on top
    double t1 = timectl::RealSeconds();
    pickups::Draw(draw, cam, p.view.location);
    double t2 = timectl::RealSeconds();
    trail::Draw(draw, cam, p.view.location, level);
    double t3 = timectl::RealSeconds();
    g_triggersMs = Smooth(g_triggersMs, (t1 - t0) * 1000.0);
    g_pickupsMs = Smooth(g_pickupsMs, (t2 - t1) * 1000.0);
    g_trailMs = Smooth(g_trailMs, (t3 - t2) * 1000.0);

    if (p.blinkAiming && panel::Opts().blinkAim) {
        // A ring on the ground below the destination, a line up to the destination,
        // and the horizontal distance / height difference next to it (Settings > Practice).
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
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, (GetAsyncKeyState(ClickButtonVk()) & 0x8000) != 0);
}

// The line at the top of the panel: game version, frame rate, map, speed, recording state.
void DrawStatusLine() {
    double gameFps = g_gameFrameMs > 0.0 ? 1000.0 / g_gameFrameMs : 0.0;
    double realFps = g_realFrameMs > 0.0 ? 1000.0 / g_realFrameMs : 0.0;
    char fps[48];
    if (std::fabs(gameFps - realFps) > 2.0) {  // slow motion: the game sees more frames than you do
        snprintf(fps, sizeof(fps), "%.0f fps (real %.0f)", gameFps, realFps);
    } else {
        snprintf(fps, sizeof(fps), "%.0f fps", realFps);
    }
    char speed[48];
    if (timectl::IsPaused()) {
        snprintf(speed, sizeof(speed), "PAUSED (%.0f%% on resume)", timectl::Speed() * 100.0);
    } else {
        snprintf(speed, sizeof(speed), "%.0f%%", timectl::Speed() * 100.0);
    }
    std::string level = game::LevelName();
    ImGui::Text("%s   %s   %s   %s", game::VersionName(), fps, level.empty() ? "no map" : level.c_str(), speed);
    const char* mode = nullptr;
    ImVec4 color = panel::kWarn;
    switch (replay::GetMode()) {
        case replay::Mode::Recording: mode = "REC", color = panel::kBad; break;
        case replay::Mode::ArmedRecord: mode = "REC ARMED"; break;
        case replay::Mode::Replaying: mode = "REPLAY", color = panel::kInfo; break;
        case replay::Mode::ArmedReplay: mode = "REPLAY ARMED"; break;
        default: break;
    }
    if (mode) {
        ImGui::SameLine();
        ImGui::TextColored(color, "  %s", mode);
    }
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
            ImGui::TextColored(panel::kWarn, "INTERACT MODE: %s the buttons, drag the panel   [%s] done",
                               ClickButtonHint(), hotkeys::Label(hotkeys::Action::MovePanel).c_str());
        }
        DrawStatusLine();
        if (game::GetVersion() == game::Version::Unknown) {
            ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "Unsupported Dishonored.exe (image size 0x%08X)",
                               game::ImageSize());
            ImGui::TextUnformatted("Readouts need patch 1.2. The overlay itself works.");
        } else if (ImGui::BeginTabBar("##tabs")) {
            // ImGui doesn't remember the selected tab between sessions, so we do ([Panel] Tab):
            // on the first frame the saved tab is selected, after that every change is saved.
            static bool first = true;
            static constexpr const char* kTabs[] = {"Practice", "TAS", "Settings"};
            for (int i = 0; i < 3; ++i) {
                ImGuiTabItemFlags tabFlags = first && i == panel::Opts().tab ? ImGuiTabItemFlags_SetSelected : 0;
                if (!ImGui::BeginTabItem(kTabs[i], nullptr, tabFlags)) continue;
                if (!first && i != panel::Opts().tab) panel::SetTab(i);
                if (i == 0) {
                    panel::DrawPracticeTab(p, interactive);
                } else if (i == 1) {
                    panel::DrawTasTab(interactive);
                } else {
                    double gameFps = g_gameFrameMs > 0.0 ? 1000.0 / g_gameFrameMs : 0.0;
                    double realFps = g_realFrameMs > 0.0 ? 1000.0 / g_realFrameMs : 0.0;
                    panel::DrawSettingsTab(interactive, {gameFps, realFps, g_overlayMs, g_trailMs, g_pickupsMs,
                                                         g_triggersMs, g_panelMs});
                }
                ImGui::EndTabItem();
            }
            first = false;
            ImGui::EndTabBar();
        }
        if (!interactive) {
            ImGui::TextDisabled("To click: open the Esc menu (or [%s]), then %s",
                                hotkeys::Label(hotkeys::Action::MovePanel).c_str(), ClickButtonHint());
        }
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
    panel::RecordManaHistory(player, NowSeconds());
    std::string level = game::LevelName();
    trail::Update(player, level,
                  {.loading = game::IsLoading(), .pauseMenu = pauseMenu, .missionStats = game::IsMissionStatsOpen()},
                  NowSeconds());

    ImGui::NewFrame();
    // NewFrame worked out whether the cursor is over one of our windows; the game thread asks
    // (MouseOverPanel) so a click there doesn't reach the game.
    g_mouseOverPanel = interactive && ImGui::GetIO().WantCaptureMouse;
    DrawWorld(player, level);
    DrawWatermark();
    DrawTimeBanner();
    DrawToast();
    if (g_panelVisible) {
        double start = timectl::RealSeconds();
        DrawPanel(player, interactive);
        panel::DrawEditor(interactive);  // the input editor's window, while it's open
        g_panelMs = Smooth(g_panelMs, (timectl::RealSeconds() - start) * 1000.0);
    }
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
bool MouseOverPanel() { return g_mouseOverPanel; }
int ClickButtonVk() { return kClickButtons[g_click.load()].vk; }
const char* ClickButtonHint() { return kClickButtons[g_click.load()].hint; }
int ClickButtonCount() { return kClickButtonCount; }
const char* ClickButtonName(int index) { return kClickButtons[index].label; }
int ClickButtonIndex() { return g_click; }
void SetClickButton(int index) {
    if (index < 0 || index >= kClickButtonCount) return;
    g_click = index;
    settings::SetString(L"Panel", L"ClickButton", kClickButtons[index].name);
}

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
