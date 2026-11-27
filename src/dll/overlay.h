#pragma once

#include <windows.h>

struct IDirect3DDevice9;

// The in-game overlay (Dear ImGui). OnPresent/OnBeforeReset/OnAfterReset are called
// from the game's render thread via the D3D9 hooks; the rest from any thread.
namespace tas::overlay {
void OnPresent(IDirect3DDevice9* device);  // once per frame, right before the frame is shown
void OnBeforeReset();
void OnAfterReset(bool succeeded);

HWND GameWindow();                 // null until the overlay has initialized
void TogglePanel();
void ToggleLayoutMode();           // drag the panel with the middle mouse button; position is saved
void RequestUnload();
bool UnloadRequested();
bool ShutdownOnRenderThread(int timeoutMs);  // ask the render thread to tear down ImGui; wait for it
}  // namespace tas::overlay
