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
void ToggleLayoutMode();           // interact mode: click the panel's buttons, drag it; position is saved
bool InteractModeOn();
bool MouseOverPanel();             // the panel takes the mouse and the cursor is over it (any thread)
int ClickButtonVk();               // the mouse button that clicks the panel ([Panel] ClickButton)
const char* ClickButtonHint();     // "right-click"
// Choosing the click button (Settings tab, render thread). SetClickButton saves it.
int ClickButtonCount();
const char* ClickButtonName(int index);
int ClickButtonIndex();
void SetClickButton(int index);
void RequestUnload();
bool UnloadRequested();
void Toast(const char* text);      // short message in the middle of the screen for 2 s (any thread)
bool ShutdownOnRenderThread(int timeoutMs);  // ask the render thread to tear down ImGui; wait for it
}  // namespace tas::overlay
