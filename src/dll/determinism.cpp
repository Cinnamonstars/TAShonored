#include "determinism.h"

#include <windows.h>
#include <intrin.h>  // _ReturnAddress

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>

#include "game.h"
#include "log.h"
#include "paths.h"
#include "replay.h"
#include "settings.h"
#include "stackwalk.h"
#include "time_control.h"

namespace tas::determinism {
namespace {

// --- Engine globals (Dishonored 1.2) ---
// Found by following the code that reads the -BENCHMARK, -FPS= and -FIXEDSEED command line
// options (devlog section 8). They match Unreal Engine 3's own names for them.
//
// appUpdateTimeAndHandleMaxTickRate() runs once per frame on the game thread, right before
// the engine ticks the world. In C++ it does roughly this:
//     if (GIsBenchmarking || GUseFixedTimeStep) {
//         GDeltaTime = GFixedDeltaTime;  GCurrentTime += GDeltaTime;   // no clock, no limiter
//     } else {
//         GCurrentTime = clock();  GDeltaTime = GCurrentTime - last;  ...wait for the fps cap...
//     }
constexpr uintptr_t kUpdateTimeFn = 0x9DDA00;
constexpr uint8_t kUpdateTimeBytes[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x20, 0x53,
                                        0x56, 0x8B, 0x35, 0x10, 0xA1, 0xF4, 0x00};
constexpr uintptr_t kIsBenchmarking = 0x1380974;    // int, set by -BENCHMARK (it also does other things)
constexpr uintptr_t kUseFixedTimeStep = 0x138922C;  // int, read by the engine but never set
constexpr uintptr_t kFixedDeltaTime = 0x11ED6B0;    // double, 1/30 s, or 1/N with -FPS=N
constexpr uintptr_t kDeltaTime = 0x11ED6B8;         // double, the frame's length, passed to Engine.Tick
constexpr uintptr_t kSRandSeed = 0x13891A8;         // int, appSRand()'s state (0 with -FIXEDSEED)
// GEngine (DishonoredEngine) and two GameEngine fields from the reflection dump.
constexpr uintptr_t kEngine = 0x13B51CC;
constexpr uint32_t kEngineFlags = 0x2B8;           // bitfield holding bSmoothFrameRate
constexpr uint32_t kSmoothFrameRateBit = 0x200;
constexpr uint32_t kMaxSmoothedFrameRate = 0x4A8;  // float, the fps cap
// The exe's import table entries for msvcr90.dll's rand() and srand(): the functions the game calls.
constexpr uintptr_t kRandImport = 0xF4A460;
constexpr uintptr_t kSrandImport = 0xF4A378;
// msvcr90 keeps rand()'s state per thread, in the thread's _tiddata block (VC9 mtdll.h):
// _tid, _thandle, _terrno, _tdoserrno, _fpds, then _holdrand at +0x14.
constexpr uint32_t kHoldRandOffset = 0x14;

template <class T>
volatile T& Global(uintptr_t address) {
    return *reinterpret_cast<volatile T*>(address);
}

// --- State ---
using UpdateTimeFn = void(__cdecl*)();
using RandFn = int(__cdecl*)();
using SrandFn = void(__cdecl*)(unsigned);
using GetPtdFn = void*(__cdecl*)();
UpdateTimeFn g_origUpdateTime = nullptr;
RandFn g_origRand = nullptr;
SrandFn g_origSrand = nullptr;
GetPtdFn g_getptd = nullptr;

bool g_available = false;
std::atomic<int> g_threadsInHook{0};
std::atomic<DWORD> g_gameThread{0};  // whoever calls appUpdateTime is the game thread

// Fixed step: the UI sets "wanted", the game thread applies it at the start of a frame.
std::atomic<bool> g_fixedWanted{false};
std::atomic<float> g_fixedFps{60.0f};
std::atomic<bool> g_lockstepWanted{true};  // lockstep clock while the fixed step is on
// The fixed step's fps follows the engine's fps cap, so fps-cap binds ("set Engine
// MaxSmoothedFrameRate 30") work under the fixed step too. The cap only applies while
// bSmoothFrameRate is on; otherwise the panel's fps is used.
std::atomic<bool> g_followCap{true};
std::atomic<float> g_effectiveFps{60.0f};  // the fps the fixed step uses right now
std::atomic<float> g_fpsOverride{0.0f};    // set by a replay (0 = none)
// While inputs are recorded or replayed, fixed step, lockstep and reseed-on-load are locked on.
std::atomic<bool> g_forced{false};
// The last load's random numbers (count and hash): two loads of the same save match.
uint32_t g_lastLoadCalls = 0, g_lastLoadHash = 0;  // game thread only
bool g_lastLoadValid = false;
bool g_fixedApplied = false;      // game thread only
double g_originalFixedDelta = 1.0 / 30.0;
std::atomic<float> g_lastDeltaMs{0.0f};

// rand() counters. The game thread's are only written by the game thread.
std::atomic<uint32_t> g_gameRandCalls{0};
std::atomic<uint32_t> g_otherRandCalls{0};
std::atomic<uint32_t> g_gameRandHash{0};  // FNV-1a over the game thread's rand() results since the reseed
std::atomic<uint32_t> g_gamePerFrame{0}, g_otherPerFrame{0};
uint32_t g_lastGameCalls = 0, g_lastOtherCalls = 0;  // game thread only
std::atomic<uint32_t> g_srandCalls{0};
std::atomic<uint32_t> g_lastSrandSeed{0};
constexpr uint32_t kMaxSrandLogs = 64;

bool g_fixedSeedFlag = false;
bool g_benchmarkFlag = false;
std::atomic<uint32_t> g_seed{0};  // [Research] Seed
std::atomic<bool> g_reseedOnLoad{false};
std::atomic<bool> g_reseedRequested{false};
bool g_wasLoading = false;   // game thread only
bool g_holdRandOk = false;   // the +0x14 layout was confirmed after a reseed

// Trace: one line per frame, written on the game thread.
FILE* g_trace = nullptr;
uint32_t g_traceFrame = 0;
double g_traceGameSeconds = 0.0;
std::atomic<bool> g_tracing{false};
std::atomic<float> g_traceProgress{0.0f};
std::atomic<float> g_traceLength{15.0f};  // [Research] TraceSeconds
// [Research] WriteTraces: off by default. Replays don't need the trace (they use the rand hash,
// which is kept either way); it's for research into the remaining drift. Each trace also walks
// the stack on every game-thread rand() call while it runs.
std::atomic<bool> g_writeTraces{false};
char g_lastTraceName[96] = "";
std::atomic<bool> g_traceNameReady{false};

// While tracing: which code called rand() on the game thread this frame, and how often.
// A caller is three return addresses: where rand() returns to, then the two functions above
// that. The extra levels matter because much of the game calls small shared helpers
// (appFrand, appRandHelper, VRand) instead of rand() itself. A frame has about 100 calls from
// a few dozen places, so a short list searched from the start is fast enough.
// Game thread only (the rand hook and the trace both run there).
struct CallerCount {
    uintptr_t stack[3];
    uint32_t count;
};
constexpr int kMaxCallers = 512;
CallerCount g_callers[kMaxCallers];
int g_callerCount = 0;
uint32_t g_callerOverflow = 0;  // calls from places that didn't fit in the list

void CountCaller(const uintptr_t (&stack)[3]) {
    for (int i = 0; i < g_callerCount; ++i) {
        if (std::memcmp(g_callers[i].stack, stack, sizeof(stack)) == 0) {
            ++g_callers[i].count;
            return;
        }
    }
    if (g_callerCount < kMaxCallers) {
        CallerCount& c = g_callers[g_callerCount++];
        std::memcpy(c.stack, stack, sizeof(stack));
        c.count = 1;
    } else {
        ++g_callerOverflow;
    }
}

constexpr uint32_t kFnvOffset = 2166136261u;
constexpr uint32_t kFnvPrime = 16777619u;

bool OnGameThread() { return GetCurrentThreadId() == g_gameThread.load(std::memory_order_relaxed); }

uint32_t* HoldRand() {
    void* ptd = g_getptd ? g_getptd() : nullptr;
    return ptd ? reinterpret_cast<uint32_t*>(static_cast<char*>(ptd) + kHoldRandOffset) : nullptr;
}

bool CommandLineHas(const wchar_t* option) {
    std::wstring line = GetCommandLineW();
    for (auto& c : line) c = wchar_t(std::towlower(c));
    return line.find(option) != std::wstring::npos;
}

// Reseeding when a load starts (game thread). Actors created during the load draw random
// numbers before the loading screen ends: a rat swarm, for one, picks the frame of its first
// pawn check then. So the load itself has to start from a known state too.
bool g_loadSeeded = false;  // game thread only: this load was reseeded at its start
uint32_t g_loadStartGameCalls = 0, g_loadStartOtherCalls = 0;
void ReseedAtLoadStart();   // defined below, next to Reseed()

// --- rand() / srand() hooks (every thread) ---
int __cdecl HookedRand() {
    // A function with inline assembly always gets a standard ebp frame from the compiler,
    // so ebp here is our own frame: [ebp] = the caller's ebp, [ebp+4] = our return address.
    uintptr_t frame;
    __asm mov frame, ebp
    bool gameThread = OnGameThread();
    // The first random number of a load: reseed before it's drawn.
    if (gameThread && !g_loadSeeded && g_reseedOnLoad.load(std::memory_order_relaxed) && game::IsLoading()) {
        ReseedAtLoadStart();
    }
    int r = g_origRand();
    if (gameThread) {
        g_gameRandCalls.store(g_gameRandCalls.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        uint32_t h = g_gameRandHash.load(std::memory_order_relaxed);
        g_gameRandHash.store((h ^ uint32_t(r)) * kFnvPrime, std::memory_order_relaxed);
        if (g_trace) {
            uintptr_t stack[3];
            WalkStack(frame, stack);
            stack[0] = reinterpret_cast<uintptr_t>(_ReturnAddress());  // exact, whatever the walk found
            CountCaller(stack);
        }
    } else {
        g_otherRandCalls.fetch_add(1, std::memory_order_relaxed);
    }
    return r;
}

void __cdecl HookedSrand(unsigned seed) {
    void* caller = _ReturnAddress();  // where in the game srand was called from
    g_origSrand(seed);
    uint32_t n = g_srandCalls.fetch_add(1) + 1;
    g_lastSrandSeed = seed;
    if (n <= kMaxSrandLogs) {
        LOG("srand(%u) called from %p on the %s thread%s", seed, caller, OnGameThread() ? "game" : "another",
            n == kMaxSrandLogs ? " (no more srand logs)" : "");
    }
}

// --- Trace ---
void StopTrace(const char* why) {
    if (!g_trace) return;
    fprintf(g_trace, "# end: %s after %u frames, %.3f game seconds\n", why, g_traceFrame, g_traceGameSeconds);
    fclose(g_trace);
    g_trace = nullptr;
    g_tracing = false;
    LOG("Trace stopped (%s): %u frames", why, g_traceFrame);
}

void StartTrace() {
    StopTrace("a new trace started");
    std::wstring dir = paths::DataFile(L"traces");
    CreateDirectoryW(dir.c_str(), nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char name[96];
    snprintf(name, sizeof(name), "trace-%04d%02d%02d-%02d%02d%02d.txt", t.wYear, t.wMonth, t.wDay, t.wHour,
             t.wMinute, t.wSecond);
    std::wstring path = dir + L"\\" + std::wstring(name, name + strlen(name));
    if (_wfopen_s(&g_trace, path.c_str(), L"w") || !g_trace) {
        g_trace = nullptr;
        LOG("Could not create trace file %s", name);
        return;
    }
    g_traceNameReady = false;
    strcpy_s(g_lastTraceName, name);
    g_traceNameReady = true;
    g_traceFrame = 0;
    g_traceGameSeconds = 0.0;
    g_tracing = true;
    bool fixed = g_fixedApplied || g_benchmarkFlag;
    fprintf(g_trace, "# TAShonored %s determinism trace\n", TASHONORED_VERSION);
    fprintf(g_trace,
            "# map %s, fixed step %s (%.3f fps), lockstep clock %s, seed %u, -FIXEDSEED %s, -ONETHREAD %s, "
            "speed %.0f%%\n",
            game::LevelName().c_str(), fixed ? "on" : "off", fixed ? 1.0 / Global<double>(kFixedDeltaTime) : 0.0,
            timectl::LockstepActive() ? "on" : "off", g_seed.load(), g_fixedSeedFlag ? "yes" : "no",
            CommandLineHas(L"onethread") ? "yes" : "no", timectl::Speed() * 100.0);
    fprintf(g_trace,
            "# columns: frame delta_ms rand_game rand_other rand_hash holdrand srand_seed "
            "pos_x pos_y pos_z vel_x vel_y vel_z yaw pitch\n"
            "# each line is written at the start of a frame, before the world ticks; rand counts are\n"
            "# the calls since the previous line, rand_hash covers every game-thread call since the reseed\n"
            "# after | : game-thread rand() callers since the previous line, as\n"
            "# return address<its caller<the caller above:count\n");
    LOG("Trace started: %s", name);
}

void WriteTraceLine(double deltaSeconds, uint32_t gameCalls, uint32_t otherCalls) {
    game::PlayerSnapshot p = game::ReadPlayer();
    uint32_t* hold = g_holdRandOk ? HoldRand() : nullptr;
    fprintf(g_trace, "%u %.6f %u %u %08X %08X %08X", g_traceFrame, deltaSeconds * 1000.0, gameCalls, otherCalls,
            g_gameRandHash.load(), hold ? *hold : 0u, uint32_t(Global<int32_t>(kSRandSeed)));
    if (p.valid) {
        fprintf(g_trace, " %.3f %.3f %.3f %.3f %.3f %.3f %d %d", p.position.x, p.position.y, p.position.z,
                p.velocity.x, p.velocity.y, p.velocity.z, p.view.rotation.yaw, p.view.rotation.pitch);
    } else {
        fprintf(g_trace, " - - - - - - - -");
    }
    // Callers sorted by address, so two traces list them in the same order.
    std::sort(g_callers, g_callers + g_callerCount, [](const CallerCount& a, const CallerCount& b) {
        return std::lexicographical_compare(a.stack, a.stack + 3, b.stack, b.stack + 3);
    });
    fprintf(g_trace, " |");
    for (int i = 0; i < g_callerCount; ++i) {
        const CallerCount& c = g_callers[i];
        fprintf(g_trace, " %X<%X<%X:%u", unsigned(c.stack[0]), unsigned(c.stack[1]), unsigned(c.stack[2]), c.count);
    }
    if (g_callerOverflow) fprintf(g_trace, " other:%u", g_callerOverflow);
    fputc('\n', g_trace);
    g_callerCount = 0;
    g_callerOverflow = 0;
    ++g_traceFrame;
    g_traceGameSeconds += deltaSeconds;
    g_traceProgress = float(g_traceGameSeconds);
    if (g_traceGameSeconds >= g_traceLength) StopTrace("time is up");
}

// Temporary (devlog section 12): what the mission and save-slot fields hold around loads, to
// find out what they mean before recordings and ghosts are sorted into mission folders.
void LogMission(const char* when) {
    game::MissionInfo m = game::ReadMission();
    LOG("%s: map %s, mission %d, chapter %s, difficulty %d, save slot %d, pending mission-start slot %d, "
        "presence chapter %d, GBA_QuickLoad = %s",
        when, game::LevelName().c_str(), m.number, m.chapter.c_str(), int(m.difficulty), m.saveSlot,
        m.pendingMissionStartSlot, m.presenceChapter, game::BindingCommand("GBA_QuickLoad").c_str());
}

// --- Reseed (game thread) ---
void Reseed() {
    uint32_t seed = g_seed;
    g_origSrand(seed);                   // this thread's rand() state
    Global<int32_t>(kSRandSeed) = int32_t(seed);  // the engine's appSRand() state
    g_gameRandHash = kFnvOffset;
    g_lastGameCalls = g_gameRandCalls;  // so the trace's first line counts from here
    g_lastOtherCalls = g_otherRandCalls;
    g_callerCount = 0;
    g_callerOverflow = 0;
    uint32_t* hold = HoldRand();
    // Our srand just wrote the seed, so if the layout guess is right we read it back here.
    g_holdRandOk = hold && *hold == seed;
    LOG("Reseeded the game thread: srand(%u), GSRandSeed = %u (rand state readout %s)", seed, seed,
        g_holdRandOk ? "verified" : "unavailable");
}

void ReseedAtLoadStart() {
    g_loadSeeded = true;
    LOG("Loading screen: reseeding for the load itself");
    Reseed();
    g_loadStartGameCalls = g_gameRandCalls;
    g_loadStartOtherCalls = g_otherRandCalls;
}

// The engine's fps cap, or 0 when it's uncapped (bSmoothFrameRate off).
float EngineFpsCap() {
    uintptr_t engine = Global<uintptr_t>(kEngine);
    if (!engine) return 0.0f;
    uint32_t flags = *reinterpret_cast<const uint32_t*>(engine + kEngineFlags);
    if (!(flags & kSmoothFrameRateBit)) return 0.0f;
    return *reinterpret_cast<const float*>(engine + kMaxSmoothedFrameRate);
}

double CurrentFixedFps() {
    float fps = g_fixedFps;
    if (float replayFps = g_fpsOverride; replayFps > 0.0f) {
        fps = replayFps;  // a replay plays each frame at the fps it was recorded at
    } else if (g_followCap) {
        float cap = EngineFpsCap();
        // Low caps are real tricks (2.46 fps binds), so only nonsense values are clamped.
        if (cap > 0.0f) fps = std::clamp(cap, 1.0f, 1000.0f);
    }
    if (fps != g_effectiveFps.load() && g_fixedApplied) LOG("Fixed step: %.0f fps", fps);
    g_effectiveFps = fps;
    return fps;
}

// --- The per-frame hook (game thread) ---
void BeforeFrame() {
    // Fixed time step, applied here so the engine never sees a half-made change.
    bool wanted = g_fixedWanted;
    double fps = CurrentFixedFps();
    if (wanted) {
        Global<double>(kFixedDeltaTime) = 1.0 / fps;
        Global<int32_t>(kUseFixedTimeStep) = 1;
    } else if (g_fixedApplied) {
        Global<int32_t>(kUseFixedTimeStep) = 0;
        Global<double>(kFixedDeltaTime) = g_originalFixedDelta;
    }
    if (wanted != g_fixedApplied) LOG("Fixed time step %s", wanted ? "on" : "off");
    g_fixedApplied = wanted;
    bool fixed = wanted || Global<int32_t>(kIsBenchmarking) != 0;
    timectl::SetFixedMode(fixed);
    if (fixed) timectl::OnFixedFrame(Global<double>(kFixedDeltaTime), g_lockstepWanted);

    // Loads are reseeded twice: when the loading screen appears (or at the load's first random
    // number, see HookedRand), and when it ends, the first well-defined moment after a load.
    bool loading = game::IsLoading();
    if (loading && g_trace) StopTrace("a loading screen started");
    if (loading && !g_wasLoading) {
        LogMission("Load start");
        replay::OnLoadStart();
    }
    if (loading && !g_wasLoading && !g_loadSeeded && g_reseedOnLoad) ReseedAtLoadStart();
    bool loadEnded = g_wasLoading && !loading;
    if (loadEnded) {
        LogMission("Load end");
        g_lastLoadValid = g_loadSeeded;
        if (g_loadSeeded) {
            // Two loads of the same save should match here if loading itself is deterministic.
            g_lastLoadCalls = g_gameRandCalls - g_loadStartGameCalls;
            g_lastLoadHash = g_gameRandHash;
            LOG("Load finished: %u rand() calls on the game thread (results hash %08X), %u on other threads",
                g_lastLoadCalls, g_lastLoadHash, g_otherRandCalls - g_loadStartOtherCalls);
        }
        g_loadSeeded = false;
        if (g_reseedOnLoad) g_reseedRequested = true;
    }
    g_wasLoading = loading;
    if (g_reseedRequested.exchange(false)) {
        Reseed();
        if (g_writeTraces) StartTrace();
    }
    // Frame 0 of a recording: only at the end of a real load (the manual "Now" reseed doesn't count).
    if (loadEnded) replay::OnLoadEnd();
}

void AfterFrame() {
    double delta = Global<double>(kDeltaTime);
    g_lastDeltaMs = float(delta * 1000.0);
    uint32_t game = g_gameRandCalls.load(std::memory_order_relaxed);
    uint32_t other = g_otherRandCalls.load(std::memory_order_relaxed);
    // These counts cover the previous frame: from the last call here to this one.
    uint32_t gameDelta = game - g_lastGameCalls, otherDelta = other - g_lastOtherCalls;
    g_lastGameCalls = game;
    g_lastOtherCalls = other;
    g_gamePerFrame = gameDelta;
    g_otherPerFrame = otherDelta;
    if (g_trace) WriteTraceLine(delta, gameDelta, otherDelta);
    replay::OnFrame();  // checkpoints and the previous frame's inputs
}

std::atomic<uint32_t> g_frameCounter{0};  // engine frames since TAShonored was loaded

void __cdecl HookedUpdateTime() {
    ++g_threadsInHook;
    DWORD self = GetCurrentThreadId();
    DWORD expected = 0;
    if (g_gameThread.compare_exchange_strong(expected, self)) LOG("Game thread is %lu", self);
    if (self == g_gameThread) {
        g_frameCounter.fetch_add(1, std::memory_order_relaxed);
        BeforeFrame();
        g_origUpdateTime();
        AfterFrame();
    } else {
        g_origUpdateTime();  // not expected; leave it alone
    }
    --g_threadsInHook;
}

}  // namespace

bool Install() {
    if (game::GetVersion() != game::Version::V12) return false;
    if (std::memcmp(reinterpret_cast<const void*>(kUpdateTimeFn), kUpdateTimeBytes, sizeof(kUpdateTimeBytes)) != 0) {
        LOG("Determinism: unexpected code at %08X, not hooking", unsigned(kUpdateTimeFn));
        return false;
    }
    g_originalFixedDelta = Global<double>(kFixedDeltaTime);
    g_benchmarkFlag = Global<int32_t>(kIsBenchmarking) != 0;
    g_fixedSeedFlag = CommandLineHas(L"fixedseed");
    g_fixedFps = std::clamp(settings::GetFloat(L"Research", L"FixedStepFps", 60.0f), 10.0f, 1000.0f);
    g_lockstepWanted = settings::GetBool(L"Research", L"LockstepClock", true);
    g_followCap = settings::GetBool(L"Research", L"FixedStepFollowsCap", true);
    g_seed = uint32_t(wcstoul(settings::GetString(L"Research", L"Seed", L"0").c_str(), nullptr, 10));
    g_traceLength = std::clamp(settings::GetFloat(L"Research", L"TraceSeconds", 15.0f), 1.0f, 600.0f);
    g_writeTraces = settings::GetBool(L"Research", L"WriteTraces", false);
    LOG("Determinism: GFixedDeltaTime %.6f s (%.2f fps), -BENCHMARK %s, -FIXEDSEED %s, GSRandSeed %u",
        g_originalFixedDelta, 1.0 / g_originalFixedDelta, g_benchmarkFlag ? "yes" : "no",
        g_fixedSeedFlag ? "yes" : "no", uint32_t(Global<int32_t>(kSRandSeed)));

    void* rand = *reinterpret_cast<void**>(kRandImport);
    void* srand = *reinterpret_cast<void**>(kSrandImport);
    HMODULE crt = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(rand), &crt);
    g_getptd = crt ? reinterpret_cast<GetPtdFn>(GetProcAddress(crt, "_getptd")) : nullptr;

    if (MH_CreateHook(reinterpret_cast<void*>(kUpdateTimeFn), reinterpret_cast<void*>(&HookedUpdateTime),
                      reinterpret_cast<void**>(&g_origUpdateTime)) != MH_OK ||
        MH_CreateHook(rand, reinterpret_cast<void*>(&HookedRand), reinterpret_cast<void**>(&g_origRand)) != MH_OK ||
        MH_CreateHook(srand, reinterpret_cast<void*>(&HookedSrand), reinterpret_cast<void**>(&g_origSrand)) != MH_OK ||
        MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        LOG("Determinism: hooks failed");
        return false;
    }
    g_available = true;
    LOG("Determinism tools ready (rand %p, srand %p, _getptd %p)", rand, srand, reinterpret_cast<void*>(g_getptd));
    return true;
}

void Shutdown() {
    g_fixedWanted = false;  // the next frame switches it off itself
    g_reseedOnLoad = false;
}

void WaitIdle() {
    if (!g_available) return;
    while (g_threadsInHook.load() > 0) Sleep(10);
    // The hooks are off now, so nothing else touches these.
    if (g_trace) StopTrace("TAShonored unloaded");
    if (g_fixedApplied) {
        Global<int32_t>(kUseFixedTimeStep) = 0;
        Global<double>(kFixedDeltaTime) = g_originalFixedDelta;
        g_fixedApplied = false;
        timectl::SetFixedMode(false);
    }
}

bool Available() { return g_available; }
uint32_t GameThreadId() { return g_gameThread; }
uint32_t FrameCounter() { return g_frameCounter.load(std::memory_order_relaxed); }

// While inputs are recorded or replayed (g_forced), the controls that change how the game
// runs are locked: changing them mid-recording would make the recording useless.
bool FixedStepOn() { return g_available && (g_fixedWanted || g_benchmarkFlag); }
void ToggleFixedStep() {
    if (g_available && !g_forced) g_fixedWanted = !g_fixedWanted;
}
float FixedStepFps() { return g_fixedFps; }
// The panel's settings are saved for the next time TAShonored is loaded.
void SetFixedStepFps(float fps) {
    if (g_forced) return;
    g_fixedFps = std::clamp(fps, 10.0f, 1000.0f);
    settings::SetFloat(L"Research", L"FixedStepFps", g_fixedFps);
}
float EffectiveFps() { return g_effectiveFps; }
bool FollowCap() { return g_followCap; }
void ToggleFollowCap() {
    if (g_forced) return;
    g_followCap = !g_followCap;
    settings::SetBool(L"Research", L"FixedStepFollowsCap", g_followCap);
}
bool LaunchedWithBenchmark() { return g_benchmarkFlag; }
bool LockstepClock() { return g_lockstepWanted; }
void ToggleLockstepClock() {
    if (g_forced) return;
    g_lockstepWanted = !g_lockstepWanted;
    settings::SetBool(L"Research", L"LockstepClock", g_lockstepWanted);
}
double LastDeltaMs() { return g_lastDeltaMs; }

RngInfo Rng() {
    RngInfo r;
    r.gameCallsPerFrame = g_gamePerFrame;
    r.otherCallsPerFrame = g_otherPerFrame;
    r.srandCalls = g_srandCalls;
    r.lastSrandSeed = g_lastSrandSeed;
    r.launchedWithFixedSeed = g_fixedSeedFlag;
    r.seed = g_seed;
    return r;
}
bool ReseedOnLoad() { return g_reseedOnLoad; }
void ToggleReseedOnLoad() {
    if (!g_forced) g_reseedOnLoad = !g_reseedOnLoad;
}
void ReseedAndTrace() {
    if (g_available && !g_forced) g_reseedRequested = true;
}

void SetForcedForInputs(bool on) {
    if (on) {
        g_fixedWanted = true;
        g_lockstepWanted = true;
        g_reseedOnLoad = true;
    }
    g_forced = on;
}
bool ControlsLocked() { return g_forced; }
void SetFpsOverride(float fps) { g_fpsOverride = fps; }
uint32_t Seed() { return g_seed; }
void SetSeed(uint32_t seed) {
    if (g_forced) return;
    g_seed = seed;
    settings::SetString(L"Research", L"Seed", std::to_wstring(seed));
}
uint32_t RandHash() { return g_gameRandHash; }
bool LastLoadRng(uint32_t& calls, uint32_t& hash) {
    calls = g_lastLoadCalls;
    hash = g_lastLoadHash;
    return g_lastLoadValid;
}

bool Tracing() { return g_tracing; }
float TraceSeconds() { return g_traceProgress; }
float TraceLength() { return g_traceLength; }
void SetTraceLength(float seconds) {
    g_traceLength = std::clamp(seconds, 1.0f, 600.0f);
    settings::SetFloat(L"Research", L"TraceSeconds", g_traceLength);
}
bool WriteTraces() { return g_writeTraces; }
void SetWriteTraces(bool on) {
    g_writeTraces = on;
    settings::SetBool(L"Research", L"WriteTraces", on);
}
std::string LastTraceFile() { return g_traceNameReady ? std::string(g_lastTraceName) : std::string(); }

}  // namespace tas::determinism
