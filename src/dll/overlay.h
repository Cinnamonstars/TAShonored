#pragma once

struct IDirect3DDevice9;

// The in-game overlay (Dear ImGui). All functions except the Request/Is
// functions are called from the game's render thread via the D3D9 hooks.
namespace tas::overlay {
void OnPresent(IDirect3DDevice9* device);  // once per frame, right before the frame is shown
void OnBeforeReset();
void OnAfterReset(bool succeeded);

bool UnloadRequested();             // user pressed the unload hotkey
bool ShutdownOnRenderThread(int timeoutMs);  // ask the render thread to tear down ImGui; wait for it
}  // namespace tas::overlay
