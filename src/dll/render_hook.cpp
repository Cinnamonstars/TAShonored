#include "render_hook.h"

#include <windows.h>
#include <d3d9.h>

#include <MinHook.h>

#include <atomic>

#include "log.h"
#include "overlay.h"
#include "time_control.h"

// HOW THIS WORKS
// Every frame the game calls IDirect3DDevice9::Present() to show the finished
// image. If we redirect ("hook") Present to our own function, we get a chance to
// draw the overlay right before the frame goes to the screen.
//
// D3D9 objects are COM objects: the first 4 bytes of the object point to a table
// of function pointers (the "vtable"). The functions themselves live in d3d9.dll
// and are shared by every device, so we create a throwaway device of our own,
// read Present's address from its vtable, and hook that address with MinHook.
// That catches the game's device too, no matter when it was created.

namespace tas::render {
namespace {

// Positions in the IDirect3DDevice9 vtable (order of methods in d3d9.h).
constexpr int kVtableReset = 16;
constexpr int kVtablePresent = 17;

using PresentFn = HRESULT(__stdcall*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using ResetFn = HRESULT(__stdcall*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);

PresentFn g_origPresent = nullptr;  // MinHook "trampoline": calls the original function
ResetFn g_origReset = nullptr;
std::atomic<int> g_threadsInHooks{0};

HRESULT __stdcall HookedPresent(IDirect3DDevice9* device, const RECT* src, const RECT* dst, HWND wnd,
                                const RGNDATA* dirty) {
    ++g_threadsInHooks;
    overlay::OnPresent(device);
    HRESULT hr = g_origPresent(device, src, dst, wnd, dirty);
    timectl::OnPresent();  // the frame is on screen now: a pending pause / frame step takes effect here
    --g_threadsInHooks;
    return hr;
}

// Reset() happens on resolution change, alt-tab in fullscreen, F11 windowed toggle.
// D3D9 requires all "default pool" resources (ours included) to be released
// before Reset and recreated after, otherwise Reset fails and the game breaks.
HRESULT __stdcall HookedReset(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS* params) {
    ++g_threadsInHooks;
    overlay::OnBeforeReset();
    HRESULT hr = g_origReset(device, params);
    overlay::OnAfterReset(SUCCEEDED(hr));
    --g_threadsInHooks;
    return hr;
}

bool GetDeviceVtable(void** outPresent, void** outReset) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TAShonoredDummy";
    RegisterClassExW(&wc);
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr,
                                  nullptr, wc.hInstance, nullptr);

    bool ok = false;
    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (d3d && window) {
        D3DPRESENT_PARAMETERS pp{};
        pp.Windowed = TRUE;
        pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
        pp.hDeviceWindow = window;
        pp.BackBufferFormat = D3DFMT_UNKNOWN;
        IDirect3DDevice9* device = nullptr;
        HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
                                       D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_DISABLE_DRIVER_MANAGEMENT,
                                       &pp, &device);
        if (SUCCEEDED(hr) && device) {
            void** vtable = *reinterpret_cast<void***>(device);
            *outPresent = vtable[kVtablePresent];
            *outReset = vtable[kVtableReset];
            device->Release();
            ok = true;
        } else {
            LOG("Dummy CreateDevice failed: 0x%08X", static_cast<unsigned>(hr));
        }
    }
    if (d3d) d3d->Release();
    if (window) DestroyWindow(window);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return ok;
}

}  // namespace

bool Install() {
    void* present = nullptr;
    void* reset = nullptr;
    if (!GetDeviceVtable(&present, &reset)) return false;
    LOG("IDirect3DDevice9::Present at %p, Reset at %p", present, reset);

    if (MH_CreateHook(present, reinterpret_cast<void*>(&HookedPresent), reinterpret_cast<void**>(&g_origPresent)) != MH_OK ||
        MH_CreateHook(reset, reinterpret_cast<void*>(&HookedReset), reinterpret_cast<void**>(&g_origReset)) != MH_OK) {
        LOG("MH_CreateHook failed");
        return false;
    }
    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        LOG("MH_EnableHook failed");
        return false;
    }
    LOG("D3D9 hooks installed");
    return true;
}

void WaitIdle() {
    while (g_threadsInHooks.load() > 0) Sleep(10);
    Sleep(100);  // let the last caller finish the few instructions after the counter
}

}  // namespace tas::render
