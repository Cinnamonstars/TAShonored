#include <windows.h>

#include <MinHook.h>

#include "game.h"
#include "log.h"
#include "overlay.h"
#include "render_hook.h"

// ENTRY POINT
// When TAShonoredLoader injects this DLL, Windows calls DllMain inside
// Dishonored.exe. DllMain runs while Windows holds an internal lock (the
// "loader lock"), so it must do almost nothing. We just start our own thread
// and do the real setup there.

namespace {
HMODULE g_self = nullptr;

DWORD WINAPI MainThread(LPVOID) {
    tas::log::Init(g_self);
    LOG("TAShonored %s loaded", TASHONORED_VERSION);
    tas::game::Init();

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

    while (!tas::overlay::UnloadRequested()) Sleep(50);

    // Clean unload, in this order:
    // 1. tear down ImGui on the render thread (D3D9 isn't thread-safe),
    // 2. remove our hooks so the game stops calling into this DLL,
    // 3. wait for any call still running inside our code to return,
    // 4. unload the DLL. After this you can rebuild and inject again
    //    without restarting the game.
    if (!tas::overlay::ShutdownOnRenderThread(2000)) {
        LOG("Render thread didn't respond (game minimized?), skipping overlay teardown");
    }
    MH_DisableHook(MH_ALL_HOOKS);
    tas::render::WaitIdle();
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
