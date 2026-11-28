#include "input_hook.h"

#include <windows.h>
#include <intrin.h>  // _ReturnAddress

#include <MinHook.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <tuple>

#include "determinism.h"
#include "game.h"
#include "log.h"
#include "replay.h"
#include "settings.h"
#include "stackwalk.h"
#include "time_control.h"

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
constexpr int kSlotInputKey = 6, kSlotInputAxis = 8, kSlotInputChar = 10;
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
using DispatchMessageWFn = LRESULT(WINAPI*)(const MSG*);
using PeekMessageWFn = BOOL(WINAPI*)(MSG*, HWND, UINT, UINT, UINT);
using GetKeyStateFn = SHORT(WINAPI*)(int);
using GetCursorPosFn = BOOL(WINAPI*)(POINT*);
DispatchMessageWFn g_origDispatchMessageW = nullptr;
PeekMessageWFn g_origPeekMessageW = nullptr;
GetKeyStateFn g_origGetKeyState = nullptr;
GetKeyStateFn g_origGetAsyncKeyState = nullptr;
GetCursorPosFn g_origGetCursorPos = nullptr;

bool g_installed = false;
bool g_probeLog = false;  // [Replay] InputLog: the step 0 probe's logging
std::atomic<int> g_threadsInHooks{0};

const char* EventName(int32_t event) {
    static const char* const names[] = {"Pressed", "Released", "Repeat", "DoubleClick", "Axis"};
    return event >= 0 && event < 5 ? names[event] : "?";
}

bool OnGameThread() {
    DWORD game = determinism::GameThreadId();
    return game != 0 && GetCurrentThreadId() == game;
}

// --- Probe state. Everything below is only touched by the game thread. ---
int g_dispatchDepth = 0;  // >0 while the game thread is inside DispatchMessageW (the message pump)

// What happened during each engine frame, in order, as letters:
//   P PeekMessage   D DispatchMessage   K InputKey   A InputAxis   C InputChar
//   S GetKeyState   Y GetAsyncKeyState  M GetCursorPos
// A frame "starts" at our frame hook (determinism.cpp), so anything that comes after the last
// event of a frame but before the next frame hook shows up at the end of that frame's line.
// That's how we see whether keyboard events arrive in the engine's tick or in the message pump
// before it.
uint32_t g_orderFrame = 0;
std::string g_order;
bool g_orderHasKey = false;
int g_orderLogged = 0;
constexpr int kMaxOrderLogs = 40;

void FlushOrder() {
    if (g_orderHasKey && g_orderLogged < kMaxOrderLogs) {
        ++g_orderLogged;
        // Runs of the same letter (PeekMessage in a loop) are written once with a count: "P3".
        std::string text;
        for (size_t i = 0; i < g_order.size();) {
            size_t j = i;
            while (j < g_order.size() && g_order[j] == g_order[i]) ++j;
            text += g_order[i];
            if (j - i > 1) text += std::to_string(j - i);
            text += ' ';
            i = j;
        }
        LOG("Input order, frame %u: %s", g_orderFrame, text.c_str());
    }
    g_order.clear();
    g_orderHasKey = false;
}

void Note(char what) {
    uint32_t frame = determinism::FrameCounter();
    if (frame != g_orderFrame) {
        FlushOrder();
        g_orderFrame = frame;
    }
    if (g_order.size() < 400) g_order.push_back(what);
    if (what == 'K' || what == 'C') g_orderHasKey = true;
}

// Totals for the summary written every 10 s: one entry per kind of event, key, whether it came
// through the message pump, and the two functions above the hook (who called it).
using SummaryKey = std::tuple<char, int32_t, bool, uintptr_t, uintptr_t>;
struct SummaryCount {
    uint32_t calls = 0, nonzero = 0, frames = 0;
    uint32_t lastFrame = 0;
};
std::map<SummaryKey, SummaryCount> g_summary;
std::map<std::pair<char, uintptr_t>, uint32_t> g_directReads;  // GetKeyState etc. by caller
double g_lastSummary = 0.0;
int g_keyLogs = 0, g_axisLogs = 0, g_charLogs = 0;
std::atomic<int> g_otherThreadLogs{0};  // this one can be bumped from any thread

void Count(char kind, int32_t nameIndex, const uintptr_t (&stack)[3], bool nonzero) {
    SummaryCount& c = g_summary[{kind, nameIndex, g_dispatchDepth > 0, stack[1], stack[2]}];
    ++c.calls;
    if (nonzero) ++c.nonzero;
    uint32_t frame = determinism::FrameCounter();
    if (c.frames == 0 || c.lastFrame != frame) {
        ++c.frames;
        c.lastFrame = frame;
    }
}

void MaybeWriteSummary() {
    double now = timectl::RealSeconds();
    if (now - g_lastSummary < 10.0) return;
    g_lastSummary = now;
    if (g_summary.empty() && g_directReads.empty()) return;
    LOG("--- Input summary, last 10 s (game thread) ---");
    for (const auto& [key, c] : g_summary) {
        auto [kind, name, pump, caller1, caller2] = key;
        const char* kindName = kind == 'K' ? "InputKey" : kind == 'A' ? "InputAxis" : "InputChar";
        LOG("  %-9s %-20s %s from %08X<%08X: %u calls on %u frames (%u nonzero)", kindName,
            kind == 'C' ? "-" : game::NameText(name).c_str(), pump ? "pump" : "tick", unsigned(caller1),
            unsigned(caller2), c.calls, c.frames, c.nonzero);
    }
    for (const auto& [key, n] : g_directReads) {
        const char* api = key.first == 'S' ? "GetKeyState" : key.first == 'Y' ? "GetAsyncKeyState" : "GetCursorPos";
        LOG("  %-17s called from %08X: %u times", api, unsigned(key.second), n);
    }
    g_summary.clear();
    g_directReads.clear();
}

struct HookScope {  // counts threads inside our hooks, for a safe unload
    HookScope() { ++g_threadsInHooks; }
    ~HookScope() { --g_threadsInHooks; }
};

// --- Viewport client hooks ---
// Each hook (on the game thread): optionally log for the probe, then let replay.cpp see the
// event. g_depth makes sure only the outermost call counts, in case the engine forwards an
// event to itself. A swallowed event returns TRUE ("handled"), so nothing else acts on it.
int g_depth = 0;  // game thread only

BOOL __fastcall HookedInputKey(void* self, void* edx, void* viewport, int32_t controllerId, FNameRaw key,
                               int32_t event, float amount, BOOL gamepad) {
    uintptr_t frame;
    __asm mov frame, ebp
    HookScope scope;
    if (!OnGameThread()) {
        if (g_probeLog && g_otherThreadLogs.fetch_add(1) < 20) {
            LOG("InputKey on another thread (%lu): %s %s", GetCurrentThreadId(), game::NameText(key.index).c_str(),
                EventName(event));
        }
        return g_origInputKey(self, edx, viewport, controllerId, key, event, amount, gamepad);
    }
    if (g_probeLog) {
        uintptr_t stack[3];
        WalkStack(frame, stack);
        Note('K');
        Count('K', key.index, stack, true);
        if (g_keyLogs < 60) {
            ++g_keyLogs;
            LOG("InputKey frame %u: %s %s (amount %.2f, controller %d, gamepad %d) %s, from %08X<%08X<%08X",
                determinism::FrameCounter(), game::NameText(key.index).c_str(), EventName(event), amount,
                controllerId, gamepad, g_dispatchDepth > 0 ? "in the message pump" : "in the tick",
                unsigned(stack[0]), unsigned(stack[1]), unsigned(stack[2]));
        }
        MaybeWriteSummary();
    }
    bool pass = true;
    if (++g_depth == 1) {
        replay::Event e{'K', controllerId, key.index, key.number, event, amount, 0.0f, 0.0f, gamepad, 0};
        pass = replay::HandleRealEvent(e);
    }
    BOOL result = pass ? g_origInputKey(self, edx, viewport, controllerId, key, event, amount, gamepad) : TRUE;
    --g_depth;
    return result;
}

BOOL __fastcall HookedInputAxis(void* self, void* edx, void* viewport, int32_t controllerId, FNameRaw key,
                                float delta, float deltaTime, BOOL gamepad) {
    uintptr_t frame;
    __asm mov frame, ebp
    HookScope scope;
    if (!OnGameThread()) return g_origInputAxis(self, edx, viewport, controllerId, key, delta, deltaTime, gamepad);
    if (g_probeLog) {
        uintptr_t stack[3];
        WalkStack(frame, stack);
        Note('A');
        Count('A', key.index, stack, delta != 0.0f);
        if (delta != 0.0f && g_axisLogs < 30) {
            ++g_axisLogs;
            LOG("InputAxis frame %u: %s %.4f (frame time %.6f, controller %d, gamepad %d) %s, from %08X<%08X<%08X",
                determinism::FrameCounter(), game::NameText(key.index).c_str(), delta, deltaTime, controllerId,
                gamepad, g_dispatchDepth > 0 ? "in the message pump" : "in the tick", unsigned(stack[0]),
                unsigned(stack[1]), unsigned(stack[2]));
        }
        MaybeWriteSummary();
    }
    bool pass = true;
    if (++g_depth == 1) {
        replay::Event e{'A', controllerId, key.index, key.number, 4, 0.0f, delta, deltaTime, gamepad, 0};
        pass = replay::HandleRealEvent(e);
    }
    BOOL result =
        pass ? g_origInputAxis(self, edx, viewport, controllerId, key, delta, deltaTime, gamepad) : TRUE;
    --g_depth;
    return result;
}

BOOL __fastcall HookedInputChar(void* self, void* edx, void* viewport, int32_t controllerId, wchar_t ch) {
    uintptr_t frame;
    __asm mov frame, ebp
    HookScope scope;
    if (!OnGameThread()) return g_origInputChar(self, edx, viewport, controllerId, ch);
    if (g_probeLog) {
        uintptr_t stack[3];
        WalkStack(frame, stack);
        Note('C');
        Count('C', 0, stack, true);
        if (g_charLogs < 20) {
            ++g_charLogs;
            LOG("InputChar frame %u: U+%04X %s", determinism::FrameCounter(), unsigned(ch),
                g_dispatchDepth > 0 ? "in the message pump" : "in the tick");
        }
    }
    bool pass = true;
    if (++g_depth == 1) {
        replay::Event e{'C', controllerId, 0, 0, 0, 0.0f, 0.0f, 0.0f, FALSE, uint32_t(ch)};
        pass = replay::HandleRealEvent(e);
    }
    BOOL result = pass ? g_origInputChar(self, edx, viewport, controllerId, ch) : TRUE;
    --g_depth;
    return result;
}

// --- Windows hooks (only the game thread's calls matter) ---
LRESULT WINAPI HookedDispatchMessageW(const MSG* msg) {
    HookScope scope;
    if (!g_probeLog || !OnGameThread()) return g_origDispatchMessageW(msg);
    Note('D');
    ++g_dispatchDepth;
    LRESULT result = g_origDispatchMessageW(msg);
    --g_dispatchDepth;
    return result;
}

BOOL WINAPI HookedPeekMessageW(MSG* msg, HWND window, UINT first, UINT last, UINT remove) {
    HookScope scope;
    if (g_probeLog && OnGameThread()) Note('P');
    return g_origPeekMessageW(msg, window, first, last, remove);
}

void NoteDirectRead(char api, void* caller) {
    Note(api);
    ++g_directReads[{api, reinterpret_cast<uintptr_t>(caller)}];
}

// The game reads some keys directly every frame (modifiers, held mouse buttons). A recording
// stores what these reads returned, so a replay can answer them the same way.
// During a replay, the recording answers these reads instead of the real keyboard and cursor.
// Whatever the game got is noted either way: a replay writes its own recording as it plays, so
// it can be taken over (replay.cpp).
SHORT WINAPI HookedGetKeyState(int key) {
    HookScope scope;
    SHORT result = g_origGetKeyState(key);
    if (OnGameThread()) {
        if (g_probeLog) NoteDirectRead('S', _ReturnAddress());
        replay::ReplayKeyRead(key, result);  // replaces the result while replaying
        replay::NoteKeyRead(key, result);
    }
    return result;
}

SHORT WINAPI HookedGetAsyncKeyState(int key) {
    HookScope scope;
    SHORT result = g_origGetAsyncKeyState(key);
    if (OnGameThread()) {
        if (g_probeLog) NoteDirectRead('Y', _ReturnAddress());
        replay::ReplayKeyRead(key, result);
        replay::NoteKeyRead(key, result);
    }
    return result;
}

BOOL WINAPI HookedGetCursorPos(POINT* point) {
    HookScope scope;
    BOOL ok = g_origGetCursorPos(point);
    if (OnGameThread()) {
        if (g_probeLog) NoteDirectRead('M', _ReturnAddress());
        if (point && replay::ReplayCursorRead(point->x, point->y)) ok = TRUE;
        if (ok && point) replay::NoteCursorRead(point->x, point->y);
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
    g_probeLog = settings::GetString(L"Replay", L"InputLog", L"0") != L"0";
    // Cross-check against the live object, if there is one yet.
    if (uintptr_t client = game::GameViewportClient()) {
        uintptr_t vtable = *reinterpret_cast<uintptr_t*>(client + kViewportClientInterface);
        auto slot = [&](int i) { return reinterpret_cast<uintptr_t*>(vtable)[i]; };
        LOG("Input: GameViewport %08X, FViewportClient vtable %08X: InputKey %08X, InputAxis %08X, InputChar %08X%s",
            unsigned(client), unsigned(vtable), unsigned(slot(kSlotInputKey)), unsigned(slot(kSlotInputAxis)),
            unsigned(slot(kSlotInputChar)),
            slot(kSlotInputKey) == kInputKeyFn && slot(kSlotInputAxis) == kInputAxisFn &&
                    slot(kSlotInputChar) == kInputCharFn
                ? " (as expected)"
                : " (DIFFERENT from the expected functions)");
    }
    bool ok = HookAt(kInputKeyFn, &HookedInputKey, &g_origInputKey) &&
              HookAt(kInputAxisFn, &HookedInputAxis, &g_origInputAxis) &&
              HookAt(kInputCharFn, &HookedInputChar, &g_origInputChar) &&
              HookAt(kClientTickFn, &HookedClientTick, &g_origClientTick) &&
              HookApi("DispatchMessageW", &HookedDispatchMessageW, &g_origDispatchMessageW) &&
              HookApi("PeekMessageW", &HookedPeekMessageW, &g_origPeekMessageW) &&
              HookApi("GetKeyState", &HookedGetKeyState, &g_origGetKeyState) &&
              HookApi("GetAsyncKeyState", &HookedGetAsyncKeyState, &g_origGetAsyncKeyState) &&
              HookApi("GetCursorPos", &HookedGetCursorPos, &g_origGetCursorPos);
    if (!ok || MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        LOG("Input: hooks failed");
        return false;
    }
    g_installed = true;
    LOG("Input hooks ready%s", g_probeLog ? " (probe logging on: [Replay] InputLog=1)" : "");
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
