#include "overlay.h"

#include <windows.h>
#include <d3d9.h>

#include <imgui.h>
#include <imgui_impl_dx9.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <atomic>
#include <cmath>

#include "game.h"
#include "log.h"

namespace tas::overlay {
namespace {

bool g_initialized = false;
bool g_initFailed = false;
IDirect3DDevice9* g_device = nullptr;
HWND g_window = nullptr;
bool g_panelVisible = true;

// Written by the loader thread (dllmain.cpp), read by the render thread, hence atomic.
std::atomic<bool> g_unloadRequested{false};
std::atomic<bool> g_shutdownRequested{false};
std::atomic<bool> g_shutdownDone{false};

LARGE_INTEGER g_qpcFrequency{};
LARGE_INTEGER g_lastFrame{};
double g_frameMsSmoothed = 0.0;

// Turns "key is held" into "key was just pressed" so one press = one toggle.
struct KeyEdge {
    bool wasDown = false;
    bool Pressed(bool down) {
        bool pressed = down && !wasDown;
        wasDown = down;
        return pressed;
    }
};
KeyEdge g_toggleKey;
KeyEdge g_unloadKey;

bool IsKeyDown(int virtualKey) { return (GetAsyncKeyState(virtualKey) & 0x8000) != 0; }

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
    io.IniFilename = nullptr;  // don't write imgui.ini into the game folder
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
    QueryPerformanceFrequency(&g_qpcFrequency);
    QueryPerformanceCounter(&g_lastFrame);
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

void HandleHotkeys() {
    // Only react while the game window is focused, so typing elsewhere is safe.
    bool focused = GetForegroundWindow() == g_window;
    if (g_toggleKey.Pressed(focused && IsKeyDown(VK_INSERT))) g_panelVisible = !g_panelVisible;
    if (g_unloadKey.Pressed(focused && IsKeyDown(VK_CONTROL) && IsKeyDown(VK_END))) {
        LOG("Unload hotkey pressed");
        g_unloadRequested = true;
    }
}

void UpdateFrameTime() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double ms = double(now.QuadPart - g_lastFrame.QuadPart) * 1000.0 / double(g_qpcFrequency.QuadPart);
    g_lastFrame = now;
    // Exponential moving average so the number is readable instead of flickering.
    g_frameMsSmoothed = g_frameMsSmoothed == 0.0 ? ms : g_frameMsSmoothed * 0.95 + ms * 0.05;
}

// Always visible, even with the panel hidden, so footage recorded with the tool
// loaded can never be mistaken for a legitimate run.
void DrawWatermark() {
    const char* text = "TAShonored " TASHONORED_VERSION " - PRACTICE TOOL";
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    ImVec2 size = ImGui::CalcTextSize(text);
    ImVec2 display = ImGui::GetIO().DisplaySize;
    float pad = 4.0f * ImGui::GetStyle().FontScaleMain;
    ImVec2 pos(display.x - size.x - pad * 3.0f, pad * 2.0f);
    draw->AddRectFilled(ImVec2(pos.x - pad, pos.y - pad), ImVec2(pos.x + size.x + pad, pos.y + size.y + pad),
                        IM_COL32(0, 0, 0, 160), 3.0f);
    draw->AddText(pos, IM_COL32(255, 196, 64, 255), text);
}

void DrawPanel() {
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoNav;
    ImGui::SetNextWindowPos(ImVec2(16.0f, 160.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.65f);
    if (ImGui::Begin("TAShonored", nullptr, flags)) {
        double fps = g_frameMsSmoothed > 0.0 ? 1000.0 / g_frameMsSmoothed : 0.0;
        ImGui::Text("Game %s   %.0f fps (%.2f ms)", game::VersionName(), fps, g_frameMsSmoothed);

        if (game::GetVersion() == game::Version::Unknown) {
            ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "Unsupported Dishonored.exe (image size 0x%08X)",
                               game::ImageSize());
            ImGui::TextUnformatted("Readouts need patch 1.2. The overlay itself works.");
        } else {
            game::PlayerSnapshot p = game::ReadPlayer();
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

                ImGui::SeparatorText("Health / Mana");
                ImGui::Text("Health %4d", p.health);
                ImGui::Text("Mana   %4d   (%d blinks)", p.mana, p.mana / 20);
                ImGui::TextDisabled("pawn 0x%08X", static_cast<unsigned>(p.pawn));
            }
        }
        ImGui::Separator();
        ImGui::TextDisabled("[Insert] hide panel   [Ctrl+End] unload");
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
    ImGui::GetStyle().FontScaleMain = std::max(1.0f, float(desc.Height) / 1080.0f);
    ImGui::NewFrame();
    DrawWatermark();
    if (g_panelVisible) DrawPanel();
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

    HandleHotkeys();
    UpdateFrameTime();
    RenderFrame(device);
}

void OnBeforeReset() {
    if (g_initialized) ImGui_ImplDX9_InvalidateDeviceObjects();
}

void OnAfterReset(bool succeeded) {
    if (g_initialized && succeeded) ImGui_ImplDX9_CreateDeviceObjects();
}

bool UnloadRequested() { return g_unloadRequested; }

bool ShutdownOnRenderThread(int timeoutMs) {
    g_shutdownRequested = true;
    for (int waited = 0; !g_shutdownDone && waited < timeoutMs; waited += 10) Sleep(10);
    return g_shutdownDone;
}

}  // namespace tas::overlay
