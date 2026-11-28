#include "time_control.h"

#include <windows.h>

#include <MinHook.h>

#include <atomic>
#include <cstdint>
#include <mutex>

#include "log.h"

namespace tas::timectl {
namespace {

using QpcFn = BOOL(WINAPI*)(LARGE_INTEGER*);
using MillisecondsFn = DWORD(WINAPI*)();

QpcFn g_origQpc = nullptr;  // trampolines to the real functions
MillisecondsFn g_origTimeGetTime = nullptr;
MillisecondsFn g_origGetTickCount = nullptr;

// A counter that runs at `speed` times real time. Whenever the speed changes we
// "rebase" it: remember where both clocks are right now, so virtual time continues
// smoothly from there instead of jumping.
struct ScaledQpc {
    int64_t realBase = 0, virtualBase = 0;
    int64_t Get(int64_t real, double speed) const {
        return virtualBase + int64_t(double(real - realBase) * speed);
    }
    void Rebase(int64_t real, double oldSpeed) {
        virtualBase = Get(real, oldSpeed);
        realBase = real;
    }
};
// Same for 32-bit millisecond counters, which wrap around after 49 days (unsigned math handles that).
struct ScaledMilliseconds {
    uint32_t realBase = 0, virtualBase = 0;
    uint32_t Get(uint32_t real, double speed) const {
        return virtualBase + uint32_t(double(uint32_t(real - realBase)) * speed);
    }
    void Rebase(uint32_t real, double oldSpeed) {
        virtualBase = Get(real, oldSpeed);
        realBase = real;
    }
};

// The clock hooks run on every thread, thousands of times per second, so reading
// must be as cheap as possible. We use a "seqlock": the writer bumps a counter to an
// odd number, updates the parameters, then bumps it to even. A reader reads the
// counter, the clock and the parameters, then the counter again; if the counter was
// odd or changed in between, a speed change happened meanwhile and it simply retries.
// Readers never write shared memory, so threads don't slow each other down.
struct ClockParams {
    double speed = 1.0;  // speed applied to the clock right now (0 while paused)
    ScaledQpc qpc;
    ScaledMilliseconds timeGetTime;
    ScaledMilliseconds getTickCount;
};
std::atomic<uint32_t> g_sequence{0};
ClockParams g_params;
std::mutex g_writeLock;
// Until the speed is changed for the first time, virtual time == real time: skip all math.
std::atomic<bool> g_identity{true};

int64_t RealQpc() {
    LARGE_INTEGER v;
    (g_origQpc ? g_origQpc : QueryPerformanceCounter)(&v);
    return v.QuadPart;
}

// Calls `readReal` and converts the result with consistent parameters (see above).
template <class ReadReal, class Convert>
auto ReadClock(ReadReal readReal, Convert convert) {
    for (;;) {
        uint32_t before = g_sequence.load(std::memory_order_acquire);
        if (before & 1) continue;  // a speed change is in progress
        auto real = readReal();
        ClockParams params = g_params;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_sequence.load(std::memory_order_relaxed) == before) return convert(real, params);
    }
}

BOOL WINAPI HookedQpc(LARGE_INTEGER* out) {
    if (!out || g_identity.load(std::memory_order_relaxed)) return g_origQpc(out);
    BOOL ok = TRUE;
    out->QuadPart = ReadClock(
        [&] {
            LARGE_INTEGER real;
            ok = g_origQpc(&real);
            return real.QuadPart;
        },
        [](int64_t real, const ClockParams& c) { return c.qpc.Get(real, c.speed); });
    return ok;
}

DWORD WINAPI HookedTimeGetTime() {
    if (g_identity.load(std::memory_order_relaxed)) return g_origTimeGetTime();
    return ReadClock([] { return uint32_t(g_origTimeGetTime()); },
                     [](uint32_t real, const ClockParams& c) { return c.timeGetTime.Get(real, c.speed); });
}

DWORD WINAPI HookedGetTickCount() {
    if (g_identity.load(std::memory_order_relaxed)) return g_origGetTickCount();
    return ReadClock([] { return uint32_t(g_origGetTickCount()); },
                     [](uint32_t real, const ClockParams& c) { return c.getTickCount.Get(real, c.speed); });
}

void ApplyClockSpeed(double speed) {
    std::lock_guard lock(g_writeLock);
    g_sequence.fetch_add(1, std::memory_order_acq_rel);  // odd: readers wait
    ClockParams p = g_params;
    p.qpc.Rebase(RealQpc(), p.speed);
    if (g_origTimeGetTime) p.timeGetTime.Rebase(g_origTimeGetTime(), p.speed);
    if (g_origGetTickCount) p.getTickCount.Rebase(g_origGetTickCount(), p.speed);
    p.speed = speed;
    g_params = p;
    g_identity.store(false, std::memory_order_relaxed);
    g_sequence.fetch_add(1, std::memory_order_release);  // even: done
}

// --- Pause / step state machine ---
// Running      -> clock at the selected speed
// PausePending -> pause requested; freeze right after the next frame is shown,
//                 so that frame still gets drawn with the PAUSED banner on it
// Paused       -> clock frozen; the game waits in its frame limiter
// Stepping     -> clock running at 100% until one more frame is shown
enum class State { Running, PausePending, Paused, Stepping };

constexpr double kSpeedPresets[] = {1.0, 0.5, 0.25, 0.1, 0.05, 0.02};
constexpr int kPresetCount = int(sizeof(kSpeedPresets) / sizeof(kSpeedPresets[0]));
constexpr double kFallbackSeconds = 0.5;  // if no frame shows up in time, act anyway

std::mutex g_control;  // all state changes below happen under this lock
std::atomic<State> g_state{State::Running};
std::atomic<int> g_presetIndex{0};
double g_stateChangedAt = 0.0;  // real seconds

void SetState(State s) {
    g_state = s;
    g_stateChangedAt = RealSeconds();
}

void SelectPreset(int index) {
    std::lock_guard lock(g_control);
    if (index < 0) index = 0;
    if (index >= kPresetCount) index = kPresetCount - 1;
    g_presetIndex = index;
    if (g_state == State::Running) ApplyClockSpeed(kSpeedPresets[index]);
    LOG("Speed %.0f%%", kSpeedPresets[index] * 100.0);
}

template <class Fn>
bool HookApi(const wchar_t* module, const char* name, Fn hook, Fn* original) {
    if (MH_CreateHookApi(module, name, reinterpret_cast<void*>(hook), reinterpret_cast<void**>(original)) != MH_OK) {
        LOG("Could not hook %s", name);
        return false;
    }
    return true;
}

}  // namespace

bool Install() {
    bool ok = HookApi(L"kernel32", "QueryPerformanceCounter", &HookedQpc, &g_origQpc);
    // These two are optional: the engine's frame timing only needs QPC.
    if (GetModuleHandleW(L"winmm")) HookApi(L"winmm", "timeGetTime", &HookedTimeGetTime, &g_origTimeGetTime);
    HookApi(L"kernel32", "GetTickCount", &HookedGetTickCount, &g_origGetTickCount);
    if (!ok || MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        LOG("Clock hooks failed; time control disabled");
        return false;
    }
    LOG("Clock hooks installed");
    return true;
}

void Shutdown() {
    std::lock_guard lock(g_control);
    SetState(State::Running);
    ApplyClockSpeed(1.0);
}

double RealSeconds() {
    static const double frequency = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return double(f.QuadPart);
    }();
    return double(RealQpc()) / frequency;
}

double Speed() { return kSpeedPresets[g_presetIndex]; }

bool IsPaused() { return g_state != State::Running; }

void SpeedUp() { SelectPreset(g_presetIndex - 1); }
void SpeedDown() { SelectPreset(g_presetIndex + 1); }
void ResetSpeed() { SelectPreset(0); }

void TogglePause() {
    std::lock_guard lock(g_control);
    if (g_state == State::Running) {
        SetState(State::PausePending);
        LOG("Pause");
    } else {
        SetState(State::Running);
        ApplyClockSpeed(Speed());
        LOG("Resume");
    }
}

void StepFrame() {
    std::lock_guard lock(g_control);
    if (g_state != State::Paused) return;
    SetState(State::Stepping);
    ApplyClockSpeed(1.0);
}

void OnPresent() {
    State s = g_state;
    if (s != State::PausePending && s != State::Stepping) return;  // fast path: nothing to do
    std::lock_guard lock(g_control);
    if (g_state == State::PausePending || g_state == State::Stepping) {
        ApplyClockSpeed(0.0);
        SetState(State::Paused);
    }
}

void Tick() {
    State s = g_state;
    if (s != State::PausePending && s != State::Stepping) return;
    std::lock_guard lock(g_control);
    // E.g. during a loading screen there may be no frame to wait for.
    if ((g_state == State::PausePending || g_state == State::Stepping) &&
        RealSeconds() - g_stateChangedAt > kFallbackSeconds) {
        ApplyClockSpeed(0.0);
        SetState(State::Paused);
    }
}

}  // namespace tas::timectl
