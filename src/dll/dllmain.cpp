#include <windows.h>

#include <MinHook.h>

#include "determinism.h"
#include "game.h"
#include "hotkeys.h"
#include "input_hook.h"
#include "log.h"
#include "noblind.h"
#include "overlay.h"
#include "pickups.h"
#include "render_hook.h"
#include "replay.h"
#include "savefiles.h"
#include "settings.h"
#include "time_control.h"
#include "trail.h"
#include "triggers.h"

// ENTRY POINT
// When TAShonoredLoader injects this DLL, Windows calls DllMain inside
// Dishonored.exe. DllMain runs while Windows holds an internal lock (the
// "loader lock"), so it must do almost nothing. We just start our own thread
// and do the real setup there.

namespace {
HMODULE g_self = nullptr;

DWORD WINAPI MainThread(LPVOID) {
    tas::log::Init();
    LOG("TAShonored %s loaded", TASHONORED_VERSION);
    tas::settings::Init();
    tas::hotkeys::LoadSettings();
    tas::trail::LoadSettings();
    tas::pickups::LoadSettings();
    tas::triggers::LoadSettings();
    tas::game::Init();
    tas::replay::MoveOldFiles();  // files from before the mission folders
    tas::trail::MoveOldFiles();

    if (MH_Initialize() != MH_OK) {
        LOG("MH_Initialize failed, unloading");
        tas::log::Shutdown();
        FreeLibraryAndExitThread(g_self, 1);
    }
    if (!tas::render::Install()) {
        LOG("Installing D3D9 hooks failed, unloading");
        MH_Uninitialize();
        tas::log::Shutdown();
        FreeLibraryAndExitThread(g_self, 1);
    }

    tas::timectl::Install();  // optional: the overlay still works if this fails
    tas::noblind::Install();  // optional, 1.2 only
    tas::savefiles::Install();  // optional: lets the trail tell resets from save/load tricks
    tas::determinism::Install();  // optional, 1.2 only: fixed time step and RNG research
    tas::input::Install();        // optional, 1.2 only: the viewport client's input (probe for now)

    // This thread handles hotkeys from here on. It's independent of the game's
    // frames, so hotkeys keep working while the game is paused.
    while (!tas::overlay::UnloadRequested()) {
        tas::hotkeys::Poll();
        tas::timectl::Tick();
        tas::replay::Tick();  // reads a recording that's about to be replayed
        Sleep(5);
    }

    // Clean unload, in this order:
    // 1. back to normal speed and unpause, so the game draws frames again,
    // 2. tear down ImGui on the render thread (D3D9 isn't thread-safe),
    // 3. remove our hooks so the game stops calling into this DLL,
    // 4. wait for any call still running inside our code to return,
    // 5. unload the DLL. After this you can rebuild and inject again
    //    without restarting the game.
    tas::timectl::Shutdown();
    tas::determinism::Shutdown();
    tas::replay::Shutdown();
    if (!tas::overlay::ShutdownOnRenderThread(2000)) {
        LOG("Render thread didn't respond (game minimized?), skipping overlay teardown");
    }
    MH_DisableHook(MH_ALL_HOOKS);
    tas::render::WaitIdle();
    tas::determinism::WaitIdle();  // also puts the engine back on its normal time step
    tas::input::WaitIdle();
    tas::replay::FinishAfterUnhook();  // closes a recording that's still open
    MH_Uninitialize();
    LOG("Unloaded cleanly");
    tas::log::Shutdown();
    FreeLibraryAndExitThread(g_self, 0);
}
}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = module;
        DisableThreadLibraryCalls(module);
        HANDLE thread = CreateThread(nullptr, 0, MainThread, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    return TRUE;
}
