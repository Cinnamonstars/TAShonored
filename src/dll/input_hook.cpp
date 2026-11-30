#include "input_hook.h"

#include <windows.h>

#include <MinHook.h>

#include <atomic>
#include <cstdint>
#include <cstring>

#include "determinism.h"
#include "game.h"
#include "log.h"
#include "replay.h"

namespace tas::input {
namespace {

// --- The viewport client's input functions (Dishonored 1.2) ---
// GEngine.GameViewport is a GameViewportClient. Besides being an UnrealScript object, it
// implements the C++ interface FViewportClient: a second vtable pointer at +0x38. Slots 6, 8 and
// 10 of that vtable are InputKey, InputAxis and InputChar. They were told apart by how many bytes
// of arguments each one removes from the stack when it returns (`ret 1Ch` = 28 bytes = 7
// arguments, `ret 0Ch` = 3), and the base GameViewportClient's vtable has the same three.
// They're C++ member functions ("thiscall": `this` in ecx, arguments on the stack). MSVC can't
// declare a thiscall free function, so the hooks are __fastcall, which takes its first two
// arguments in ecx and edx: ecx is `this`, and edx is an unused placeholder.
constexpr uint32_t kViewportClientInterface = 0x38;
constexpr uint32_t kGameViewportClientViewport = 0x40;  // GameViewportClient.Viewport (FViewport*)
constexpr uintptr_t kInputKeyFn = 0x6BA1F0;
constexpr uintptr_t kInputAxisFn = 0x6BA440;
constexpr uintptr_t kInputCharFn = 0x6C18A0;
constexpr uint8_t kInputKeyBytes[] = {0x55, 0x8B, 0xEC, 0x51, 0x53, 0x8B, 0xD9, 0x8B, 0x0D};
constexpr uint8_t kInputAxisBytes[] = {0x55, 0x8B, 0xEC, 0x51, 0x57, 0x8B, 0xF9, 0x8B, 0x0D};
constexpr uint8_t kInputCharBytes[] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF, 0x68, 0x78, 0x86, 0xEE};

// An FName is two ints: the index of its text in the name table, plus a number suffix (_2).
struct FNameRaw {
    int32_t index;
    int32_t number;
};
using InputKeyFn = BOOL(__fastcall*)(void* self, void* edx, void* viewport, int32_t controllerId, FNameRaw key,
                                     int32_t event, float amount, BOOL gamepad);
using InputAxisFn = BOOL(__fastcall*)(void* self, void* edx, void* viewport, int32_t controllerId, FNameRaw key,
                                      float delta, float deltaTime, BOOL gamepad);
using InputCharFn = BOOL(__fastcall*)(void* self, void* edx, void* viewport, int32_t controllerId, wchar_t ch);
InputKeyFn g_origInputKey = nullptr;
InputAxisFn g_origInputAxis = nullptr;
InputCharFn g_origInputChar = nullptr;

// Windows functions that read input without going through the viewport client.
using GetKeyStateFn = SHORT(WINAPI*)(int);
using GetCursorPosFn = BOOL(WINAPI*)(POINT*);
GetKeyStateFn g_origGetKeyState = nullptr;
GetKeyStateFn g_origGetAsyncKeyState = nullptr;
GetCursorPosFn g_origGetCursorPos = nullptr;

bool g_installed = false;
std::atomic<int> g_threadsInHooks{0};

bool OnGameThread() {
    DWORD game = determinism::GameThreadId();
    return game != 0 && GetCurrentThreadId() == game;
}

struct HookScope {  // counts threads inside our hooks, for a safe unload
    HookScope() { ++g_threadsInHooks; }
    ~HookScope() { --g_threadsInHooks; }
};

// --- Viewport client hooks ---
// Each hook (on the game thread) lets replay.cpp see the event. g_depth makes sure only the
// outermost call counts, in case the engine forwards an event to itself. A swallowed event
// returns TRUE ("handled"), so nothing else acts on it.
int g_depth = 0;  // game thread only

// Runs `call` (the original function) unless replay.cpp keeps the event `e` from the game.
template <class Call>
BOOL Deliver(const replay::Event& e, Call call) {
    bool pass = ++g_depth != 1 || replay::HandleRealEvent(e);
    BOOL result = pass ? call() : TRUE;
    --g_depth;
    return result;
}

BOOL __fastcall HookedInputKey(void* self, void* edx, void* viewport, int32_t controllerId, FNameRaw key,
                               int32_t event, float amount, BOOL gamepad) {
    HookScope scope;
    auto call = [&] { return g_origInputKey(self, edx, viewport, controllerId, key, event, amount, gamepad); };
    if (!OnGameThread()) return call();
    return Deliver({'K', controllerId, key.index, key.number, event, amount, 0.0f, 0.0f, gamepad, 0}, call);
}

BOOL __fastcall HookedInputAxis(void* self, void* edx, void* viewport, int32_t controllerId, FNameRaw key,
                                float delta, float deltaTime, BOOL gamepad) {
    HookScope scope;
    auto call = [&] { return g_origInputAxis(self, edx, viewport, controllerId, key, delta, deltaTime, gamepad); };
    if (!OnGameThread()) return call();
    return Deliver({'A', controllerId, key.index, key.number, 4, 0.0f, delta, deltaTime, gamepad, 0}, call);
}

BOOL __fastcall HookedInputChar(void* self, void* edx, void* viewport, int32_t controllerId, wchar_t ch) {
    HookScope scope;
    auto call = [&] { return g_origInputChar(self, edx, viewport, controllerId, ch); };
    if (!OnGameThread()) return call();
    return Deliver({'C', controllerId, 0, 0, 0, 0.0f, 0.0f, 0.0f, FALSE, uint32_t(ch)}, call);
}

// --- Windows hooks (only the game thread's calls matter) ---
// The game reads some keys directly every frame (modifiers, held mouse buttons). A recording
// stores what these reads returned, so a replay can answer them the same way.
// During a replay, the recording answers these reads instead of the real keyboard and cursor.
// Whatever the game got is noted either way: a replay writes its own recording as it plays, so
// it can be taken over (replay.cpp).
SHORT KeyRead(GetKeyStateFn original, int key) {
    HookScope scope;
    SHORT result = original(key);
    if (OnGameThread()) {
        replay::ReplayKeyRead(key, result);  // replaces the result while replaying
        replay::NoteKeyRead(key, result);
    }
    return result;
}

SHORT WINAPI HookedGetKeyState(int key) { return KeyRead(g_origGetKeyState, key); }
SHORT WINAPI HookedGetAsyncKeyState(int key) { return KeyRead(g_origGetAsyncKeyState, key); }

BOOL WINAPI HookedGetCursorPos(POINT* point) {
    HookScope scope;
    BOOL ok = g_origGetCursorPos(point);
    if (OnGameThread() && point) {
        if (replay::ReplayCursorRead(point->x, point->y)) ok = TRUE;
        if (ok) replay::NoteCursorRead(point->x, point->y);
    }
    return ok;
}

// --- UWindowsClient::Tick: where the engine delivers all input each frame ---
// thiscall(float DeltaTime). It first hands over queued window messages (keys, mouse buttons,
// characters), then polls the mouse. A replay hands over the recorded input right before it.
constexpr uintptr_t kClientTickFn = 0x9C9EA0;
constexpr uint8_t kClientTickBytes[] = {0x55, 0x8B, 0xEC, 0x56, 0x57, 0x8B, 0xF9, 0xE8};
using ClientTickFn = void(__fastcall*)(void* self, void* edx, float deltaTime);
ClientTickFn g_origClientTick = nullptr;

void __fastcall HookedClientTick(void* self, void* edx, float deltaTime) {
    HookScope scope;
    if (OnGameThread()) replay::OnClientTick();
    g_origClientTick(self, edx, deltaTime);
}

bool CodeMatches(uintptr_t address, const uint8_t* bytes, size_t size) {
    return std::memcmp(reinterpret_cast<const void*>(address), bytes, size) == 0;
}

template <class Fn>
bool HookAt(uintptr_t address, Fn detour, Fn* original) {
    return MH_CreateHook(reinterpret_cast<void*>(address), reinterpret_cast<void*>(detour),
                         reinterpret_cast<void**>(original)) == MH_OK;
}

template <class Fn>
bool HookApi(const char* name, Fn detour, Fn* original) {
    return MH_CreateHookApi(L"user32", name, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(original)) ==
           MH_OK;
}

}  // namespace

bool Install() {
    if (game::GetVersion() != game::Version::V12) return false;
    if (!CodeMatches(kInputKeyFn, kInputKeyBytes, sizeof(kInputKeyBytes)) ||
        !CodeMatches(kInputAxisFn, kInputAxisBytes, sizeof(kInputAxisBytes)) ||
        !CodeMatches(kInputCharFn, kInputCharBytes, sizeof(kInputCharBytes)) ||
        !CodeMatches(kClientTickFn, kClientTickBytes, sizeof(kClientTickBytes))) {
        LOG("Input: unexpected code at the viewport client's input functions, not hooking");
        return false;
    }
    bool ok = HookAt(kInputKeyFn, &HookedInputKey, &g_origInputKey) &&
              HookAt(kInputAxisFn, &HookedInputAxis, &g_origInputAxis) &&
              HookAt(kInputCharFn, &HookedInputChar, &g_origInputChar) &&
              HookAt(kClientTickFn, &HookedClientTick, &g_origClientTick) &&
              HookApi("GetKeyState", &HookedGetKeyState, &g_origGetKeyState) &&
              HookApi("GetAsyncKeyState", &HookedGetAsyncKeyState, &g_origGetAsyncKeyState) &&
              HookApi("GetCursorPos", &HookedGetCursorPos, &g_origGetCursorPos);
    if (!ok || MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        LOG("Input: hooks failed");
        return false;
    }
    g_installed = true;
    LOG("Input hooks ready");
    return true;
}

void WaitIdle() {
    if (!g_installed) return;
    while (g_threadsInHooks.load() > 0) Sleep(10);
    Sleep(100);  // let the last caller finish the few instructions after the counter
}

bool PhysicallyDown(int virtualKey) {
    // The trampoline, not the hooked function: on the game thread the hook would answer with a
    // replay's recorded state, or note the read in a recording.
    GetKeyStateFn read = g_installed && g_origGetAsyncKeyState ? g_origGetAsyncKeyState : &GetAsyncKeyState;
    return (read(virtualKey) & 0x8000) != 0;
}

bool Inject(const replay::Event& e) {
    // Called on the game thread from UWindowsClient::Tick. We call the original functions (the
    // trampolines), so our own hooks don't see injected events. `this` is the viewport client's
    // FViewportClient part, and the first argument is its FViewport (GameViewportClient.Viewport).
    if (!g_installed || !OnGameThread()) return false;
    uintptr_t client = game::GameViewportClient();
    if (!client) return false;
    void* self = reinterpret_cast<void*>(client + kViewportClientInterface);
    void* viewport = *reinterpret_cast<void**>(client + kGameViewportClientViewport);
    if (!viewport) return false;
    FNameRaw key{e.name, e.nameNumber};
    switch (e.kind) {
        case 'K': g_origInputKey(self, nullptr, viewport, e.controller, key, e.event, e.amount, e.gamepad); break;
        case 'A':
            g_origInputAxis(self, nullptr, viewport, e.controller, key, e.delta, e.deltaTime, e.gamepad);
            break;
        case 'C': g_origInputChar(self, nullptr, viewport, e.controller, wchar_t(e.character)); break;
        default: return false;
    }
    return true;
}

}  // namespace tas::input
