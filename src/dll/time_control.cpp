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

// --- Lockstep clock (fixed time step only) ---
// Some game code measures *real* time inside a frame: Arkane's job queue runs queued jobs until
// 0.9 ms have passed, so how much work a frame does depends on the CPU's speed at that moment.
// With the lockstep clock, the game thread's QueryPerformanceCounter stands still during a frame
// and moves exactly one fixed step between frames: such code then sees the same time every run.
// Other threads keep the normal clock. Everything here except g_lockstepActive is only touched
// by the game thread (its QPC calls and OnFixedFrame), so it needs no locking.
std::atomic<bool> g_lockstepActive{false};
DWORD g_lockstepThread = 0;
double g_lockstepCounts = 0.0;   // what the game thread's QPC says this frame (as a double: no rounding drift)
int64_t g_lockstepFrameReal = 0; // real QPC when this frame started
int64_t g_lockstepMaxSeen = 0;   // the highest value handed out, so the clock never goes back
constexpr double kLockstepGraceSeconds = 0.25;  // a frame longer than this (a load) lets time run again

int64_t QpcFrequency() {
    static const int64_t frequency = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    return frequency;
}

int64_t LockstepQpc() {
    int64_t value = int64_t(g_lockstepCounts);
    // Safety valve: code that waits for time to pass (with nothing else to wait for) would wait
    // forever on a clock that stands still. After the grace period, real time runs on from here.
    LARGE_INTEGER real;
    g_origQpc(&real);
    int64_t late = real.QuadPart - g_lockstepFrameReal - int64_t(kLockstepGraceSeconds * double(QpcFrequency()));
    if (late > 0) value += late;
    if (value > g_lockstepMaxSeen) g_lockstepMaxSeen = value;
    return value;
}

BOOL WINAPI HookedQpc(LARGE_INTEGER* out) {
    if (out && g_lockstepActive.load(std::memory_order_relaxed) && GetCurrentThreadId() == g_lockstepThread) {
        out->QuadPart = LockstepQpc();
        return TRUE;
    }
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

// Fixed time step mode: pause and step are applied by OnFixedFrame (game thread) instead of
// OnPresent (render thread). The render thread presents a frame while the game thread already
// works on the next one, so OnPresent could swallow a step meant for the next frame.
std::atomic<bool> g_fixedMode{false};
double g_nextFixedFrame = 0.0;  // real time the next fixed-step frame may start (game thread only)
std::atomic<bool> g_fastForward{false};  // SetFastForward: no pacing between fixed-step frames
// How fast a fast-forward ran, for the log: frames counted in OnFixedFrame while it's on.
std::atomic<uint32_t> g_fastFrames{0};
std::atomic<double> g_fastSince{0.0};  // real seconds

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
    g_fastForward = false;
    g_lockstepActive = false;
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

void Pause() {
    std::lock_guard lock(g_control);
    if (g_state != State::Running) return;
    SetState(State::PausePending);
    LOG("Pause");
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
    if (g_fixedMode) return;  // OnFixedFrame handles it
    std::lock_guard lock(g_control);
    if (g_state == State::PausePending || g_state == State::Stepping) {
        ApplyClockSpeed(0.0);
        SetState(State::Paused);
    }
}

void Tick() {
    State s = g_state;
    if (s != State::PausePending && s != State::Stepping) return;
    if (g_fixedMode) return;  // the next engine frame applies it, however long a load takes
    std::lock_guard lock(g_control);
    // E.g. during a loading screen there may be no frame to wait for.
    if ((g_state == State::PausePending || g_state == State::Stepping) &&
        RealSeconds() - g_stateChangedAt > kFallbackSeconds) {
        ApplyClockSpeed(0.0);
        SetState(State::Paused);
    }
}

void SetFixedMode(bool on) {
    g_fixedMode = on;
    if (!on) g_lockstepActive = false;
}

void SetFastForward(bool on) {
    if (g_fastForward.exchange(on) == on) return;
    if (on) {
        g_fastFrames = 0;
        g_fastSince = RealSeconds();
        LOG("Fast-forward on");
        return;
    }
    double seconds = RealSeconds() - g_fastSince;
    uint32_t frames = g_fastFrames;
    LOG("Fast-forward off: %u frames in %.2f s (%.0f fps)", frames, seconds, seconds > 0.0 ? frames / seconds : 0.0);
}
bool FastForward() { return g_fastForward; }

bool LockstepActive() { return g_lockstepActive; }

void OnFixedFrame(double fixedDelta, bool lockstepClock) {
    // 1. Pause and frame advance, exactly at frame boundaries: hold the game thread here,
    //    the way the engine's own limiter holds it while the clock is frozen in normal mode.
    bool held = false;
    for (;;) {
        State s = g_state;
        if (s == State::Running) break;
        if (s == State::PausePending || s == State::Stepping) {
            std::lock_guard lock(g_control);
            if (g_state == State::PausePending) {
                ApplyClockSpeed(0.0);
                SetState(State::Paused);
                continue;  // and wait below
            }
            if (g_state == State::Stepping) {
                ApplyClockSpeed(0.0);
                SetState(State::Paused);
                held = true;
                break;  // let exactly this one frame run
            }
            continue;
        }
        held = true;
        Sleep(1);  // Paused (Shutdown() sets Running, so unloading always gets us out)
    }

    // 2. Pacing: one frame every fixedDelta / speed real seconds.
    double now = RealSeconds();
    // After a pause, a load or an alt-tab we're far behind: start over instead of catching up.
    // Fast-forward starts every frame right away.
    if (g_fastForward) ++g_fastFrames;
    if (held || g_nextFixedFrame == 0.0 || now - g_nextFixedFrame > 0.1 || g_fastForward) g_nextFixedFrame = now;
    while (now < g_nextFixedFrame) {
        if (g_nextFixedFrame - now > 0.002) {
            Sleep(1);  // coarse wait (about 1 ms, the game sets timeBeginPeriod)
        } else {
            YieldProcessor();  // the last 2 ms: spin, Sleep isn't precise enough
        }
        now = RealSeconds();
    }
    double speed = g_state == State::Running ? Speed() : 1.0;
    g_nextFixedFrame += fixedDelta / speed;

    // 3. Lockstep clock: one fixed step further for the frame that starts now.
    if (!lockstepClock) {
        g_lockstepActive = false;
        return;
    }
    if (!g_lockstepActive || g_lockstepThread != GetCurrentThreadId()) {
        // Start from the clock everyone else sees right now, so nothing jumps.
        LARGE_INTEGER shared;
        g_lockstepActive = false;  // so the call below reads the normal clock
        HookedQpc(&shared);
        g_lockstepThread = GetCurrentThreadId();
        g_lockstepCounts = double(shared.QuadPart);
        g_lockstepMaxSeen = shared.QuadPart;
        g_lockstepActive = true;
    } else {
        g_lockstepCounts += fixedDelta * double(QpcFrequency());
        // After a long frame the valve handed out later values: never go back below them.
        if (g_lockstepCounts < double(g_lockstepMaxSeen)) g_lockstepCounts = double(g_lockstepMaxSeen);
    }
    LARGE_INTEGER real;
    g_origQpc(&real);
    g_lockstepFrameReal = real.QuadPart;
}

}  // namespace tas::timectl
