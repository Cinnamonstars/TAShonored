#include "determinism.h"

#include <windows.h>
#include <intrin.h>  // _ReturnAddress

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <string>
#include <unordered_map>

#include "game.h"
#include "log.h"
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
// msvcr90 keeps rand()'s state per thread, so srand() only reseeds the thread that calls it.
constexpr uintptr_t kRandImport = 0xF4A460;
constexpr uintptr_t kSrandImport = 0xF4A378;

template <class T>
volatile T& Global(uintptr_t address) {
    return *reinterpret_cast<volatile T*>(address);
}

// --- State ---
using UpdateTimeFn = void(__cdecl*)();
using RandFn = int(__cdecl*)();
using SrandFn = void(__cdecl*)(unsigned);
UpdateTimeFn g_origUpdateTime = nullptr;
RandFn g_origRand = nullptr;
SrandFn g_origSrand = nullptr;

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
// What those three were before they were forced on: put back when the recording or replay ends.
std::atomic<bool> g_savedFixed{false}, g_savedLockstep{true}, g_savedReseed{false};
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

bool g_fixedSeedFlag = false;
bool g_benchmarkFlag = false;
std::atomic<uint32_t> g_seed{0};  // [Research] Seed
std::atomic<bool> g_reseedOnLoad{false};
std::atomic<bool> g_reseedRequested{false};
bool g_wasLoading = false;   // game thread only

constexpr uint32_t kFnvOffset = 2166136261u;
constexpr uint32_t kFnvPrime = 16777619u;

// --- Who gets which random number (devlog section 20) ---
// The game's game-thread rand() calls all share one sequence, so one call coming a frame early
// hands every later number to a different caller, and sooner or later something that matters gets
// a different one: a camera shake after a big landing, a camera that's 1 unit off, then a blink
// that lands elsewhere. Measured in the traces: the first such call is usually NPC face animation.
// 0x93CA80/0x93CC70 are Arkane's NPC face animation (eye blinks and eye movement); 0x9532A0 and
// 0x94ED90 are next to it in their character component code and wobble the same way (what they
// animate isn't known). All run from a job queue that still wobbles by a frame (section 8).
// Other sites wobble too, more rarely (a call at 0x961333, one at 0xB79064 that moves with the
// faces), hence a sequence per call site below. The face call sites, by the function they're in:
constexpr uintptr_t kFaceRandSites[] = {
    0x9533A4, 0x9533EB,  // 0x9532A0
    0x93CB98,            // 0x93CA80
    0x93CF04, 0x93CF3A, 0x93D0F8, 0x93D125, 0x93D16D, 0x93D241, 0x93D267,  // 0x93CC70
};
// 0x94ED90 calls appFrand() (0x401090, rand() / RAND_MAX as a float) instead, so rand() returns
// into appFrand. appFrand has an ebp frame: the stack walk's next entry is where it was called from.
constexpr uintptr_t kFrandReturn = 0x40109A;
constexpr uintptr_t kFaceFrandSites[] = {0x94F005, 0x94F019, 0x94F0BA};

// Small shared helpers that call rand() for the rest of the game, like appFrand. Each has an ebp
// frame (checked in the exe: push ebp / mov ebp, esp, or the 16-byte aligned version of it), so
// the stack walk's second entry is the helper's caller.
constexpr uintptr_t kHelperReturns[] = {
    0x40109A,                      // appFrand (0x401090)
    0x401967,                      // 0x4018D0
    0x402266, 0x402281, 0x40229C,  // 0x402240 (three numbers: probably a random vector)
    0x408767,                      // 0x408740
    0x410DCB, 0x410DE6,            // 0x410D90
};

bool IsHelper(uintptr_t returnAddress) {
    for (uintptr_t r : kHelperReturns) {
        if (returnAddress == r) return true;
    }
    return false;
}

// `caller` = who called the helper, when returnAddress is in one (else 0).
bool IsFaceSite(uintptr_t returnAddress, uintptr_t caller) {
    for (uintptr_t site : kFaceRandSites) {
        if (returnAddress == site) return true;
    }
    if (returnAddress != kFrandReturn) return false;
    for (uintptr_t site : kFaceFrandSites) {
        if (caller == site) return true;
    }
    return false;
}

// While loads are reseeded (every recording and replay), every game-thread rand() call site gets
// its own sequence (devlog section 20), and so does every game-thread appSRand() call site (see
// below). A helper's calls are told apart by the helper's caller, so appFrand's callers don't share
// one either. The faces' calls aren't counted or hashed: they're known to wobble. Without reseeding,
// everyone shares the game's own sequence.
// Each site's state, by (return address, helper caller). Game thread only; cleared at each reseed,
// and a site starts from the seed mixed with its address, so sites that start at the same moment
// don't all draw the same numbers.
std::unordered_map<uint64_t, uint32_t> g_siteHold;
std::unordered_map<uintptr_t, uint32_t> g_srandSiteHold;  // appSRand's, by return address
uint32_t g_siteSeed = 0;

int NextRand(uint32_t& hold) {  // msvcr90's rand(): holdrand = holdrand * 214013 + 2531011, bits 16-30
    hold = hold * 214013u + 2531011u;
    return int((hold >> 16) & 0x7FFF);
}

uint32_t StartState(uint64_t key) { return g_siteSeed ^ uint32_t((key * 0x9E3779B97F4A7C15ull) >> 32); }

int SiteRand(uintptr_t returnAddress, uintptr_t caller) {
    uint64_t key = (uint64_t(caller) << 32) | returnAddress;
    auto [it, added] = g_siteHold.try_emplace(key, 0u);
    if (added) it->second = StartState(key);
    return NextRand(it->second);
}

// --- The engine's own generator, appSRand() (0x4010F0) ---
// Unreal's second random number generator: one global state (GSRandSeed), shared by every thread
// that calls it, 69 call sites. Measured: GSRandSeed differs between two runs from frame 3 or 4 on,
// even between two runs whose rand() numbers matched for all 15,000 traced frames, so other
// threads use it too. The game thread's calls get their own sequence per call site; other
// threads keep the shared one. The function, from the exe:
//     GSRandSeed = GSRandSeed * 196314165 + 907633515;
//     return float(1.0 + 23 random mantissa bits) - 1.0;   // [0, 1)
constexpr uintptr_t kAppSRandFn = 0x4010F0;
constexpr uint8_t kAppSRandBytes[] = {0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08, 0x83, 0xE4, 0xF0, 0x83, 0xC4, 0x04,
                                      0x55, 0x8B, 0x6B, 0x04, 0x89, 0x6C, 0x24, 0x04, 0x8B, 0xEC, 0x83, 0xEC,
                                      0x10, 0xA1, 0xA8, 0x91, 0x38, 0x01};  // ... mov eax, [GSRandSeed]

float NextSRand(uint32_t& seed) {
    seed = seed * 196314165u + 907633515u;
    uint32_t bits = (seed & 0x007FFFFFu) | 0x3F800000u;  // a float in [1, 2)
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value - 1.0f;
}

// --- Rendering in step with the game ---
// GSystemSettings (0x13B0ED0) +0x70 is bAllowOneFrameThreadLag, the [SystemSettings]
// OneFrameThreadLag=True in DishonoredEngine.ini. At the end of every frame the engine waits for
// the rendering thread (FFrameEndSync, its only reader, at 0x9E026F), but with this on only for
// the frame *before*: the rendering thread may still be drawing the last frame when the next one
// starts. Anything the game decides from what was drawn ("was this seen lately") can then land a
// frame apart depending on how fast frames come. Measured: one random-number call (0xB79064)
// moved by a frame between fast-forwarded and normal-speed runs, and was the same in two runs at
// the same speed. So while the fixed step is on, it's switched off, and put back after.
constexpr uintptr_t kAllowOneFrameThreadLag = 0x13B0F40;
bool g_threadLagUsable = false;  // it held 0 or 1 when we looked (Install)
bool g_threadLagOff = false;     // game thread only: we switched it off
int32_t g_savedThreadLag = 1;

bool OnGameThread() { return GetCurrentThreadId() == g_gameThread.load(std::memory_order_relaxed); }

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
    if (!gameThread) {
        g_otherRandCalls.fetch_add(1, std::memory_order_relaxed);
        return g_origRand();
    }
    bool face = false;
    int r;
    if (g_reseedOnLoad.load(std::memory_order_relaxed)) {
        uintptr_t returnAddress = reinterpret_cast<uintptr_t>(_ReturnAddress());
        uintptr_t caller = 0;
        if (IsHelper(returnAddress)) {
            uintptr_t stack[2];  // [0] = into the helper, [1] = the helper's caller
            WalkStack(frame, stack);
            caller = stack[1];
        }
        face = IsFaceSite(returnAddress, caller);
        r = SiteRand(returnAddress, caller);
    } else {
        r = g_origRand();
    }
    if (!face) {  // the faces' calls aren't counted or hashed
        g_gameRandCalls.store(g_gameRandCalls.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        uint32_t h = g_gameRandHash.load(std::memory_order_relaxed);
        g_gameRandHash.store((h ^ uint32_t(r)) * kFnvPrime, std::memory_order_relaxed);
    }
    return r;
}

using AppSRandFn = float(__cdecl*)();
AppSRandFn g_origAppSRand = nullptr;

float __cdecl HookedAppSRand() {
    if (!OnGameThread() || !g_reseedOnLoad.load(std::memory_order_relaxed)) return g_origAppSRand();
    uintptr_t returnAddress = reinterpret_cast<uintptr_t>(_ReturnAddress());
    auto [it, added] = g_srandSiteHold.try_emplace(returnAddress, 0u);
    if (added) it->second = StartState(returnAddress ^ 0x5352414Eull);  // apart from rand()'s sites
    return NextSRand(it->second);
}

void ApplyThreadLag(bool off) {  // game thread, at the start of a frame
    if (!g_threadLagUsable) return;
    volatile int32_t& lag = Global<int32_t>(kAllowOneFrameThreadLag);
    if (off) {
        if (!g_threadLagOff) {
            g_savedThreadLag = lag;
            g_threadLagOff = true;
            LOG("Rendering in step with the game: OneFrameThreadLag off (it was %d)", g_savedThreadLag);
        }
        lag = 0;  // every frame, in case the video options set it again
    } else if (g_threadLagOff) {
        lag = g_savedThreadLag;
        g_threadLagOff = false;
        LOG("OneFrameThreadLag back to %d", g_savedThreadLag);
    }
}

// Counts the game's own srand() calls for the Settings tab's developer readout.
void __cdecl HookedSrand(unsigned seed) {
    g_origSrand(seed);
    g_srandCalls.fetch_add(1);
    g_lastSrandSeed = seed;
}

// One line per load in the log: which map, mission and save slot (devlog section 12).
void LogLoadStart() {
    game::MissionInfo m = game::ReadMission();
    LOG("Load start: map %s, mission %d (%s), save slot %d", game::LevelName().c_str(), game::CurrentMission(),
        m.chapter.c_str(), m.saveSlot);
}

// --- Reseed (game thread) ---
void Reseed(const char* when) {
    uint32_t seed = g_seed;
    g_origSrand(seed);                   // this thread's rand() state
    Global<int32_t>(kSRandSeed) = int32_t(seed);  // the engine's appSRand() state
    g_siteHold.clear();                  // every call site's own sequence
    g_srandSiteHold.clear();             // ...and appSRand's
    g_siteSeed = seed;
    g_gameRandHash = kFnvOffset;
    LOG("Reseeded the game thread (seed %u, %s)", seed, when);
}

void ReseedAtLoadStart() {
    g_loadSeeded = true;
    Reseed("load start");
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
    ApplyThreadLag(fixed && g_reseedOnLoad);

    // Loads are reseeded twice: when the loading screen appears (or at the load's first random
    // number, see HookedRand), and when it ends, the first well-defined moment after a load.
    bool loading = game::IsLoading();
    if (loading && !g_wasLoading) {
        LogLoadStart();
        replay::OnLoadStart();
        if (!g_loadSeeded && g_reseedOnLoad) ReseedAtLoadStart();
    }
    bool loadEnded = g_wasLoading && !loading;
    if (loadEnded) {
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
    if (g_reseedRequested.exchange(false)) Reseed(loadEnded ? "load end" : "requested");
    // Frame 0 of a recording: only at the end of a real load (the manual "Now" reseed doesn't count).
    if (loadEnded) replay::OnLoadEnd();
}

void AfterFrame() {
    g_lastDeltaMs = float(Global<double>(kDeltaTime) * 1000.0);
    // The developer readout's counts cover the previous frame: from the last call here to this one.
    uint32_t game = g_gameRandCalls.load(std::memory_order_relaxed);
    uint32_t other = g_otherRandCalls.load(std::memory_order_relaxed);
    g_gamePerFrame = game - g_lastGameCalls;
    g_otherPerFrame = other - g_lastOtherCalls;
    g_lastGameCalls = game;
    g_lastOtherCalls = other;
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
    LOG("Determinism: GFixedDeltaTime %.6f s (%.2f fps), -BENCHMARK %s, -FIXEDSEED %s",
        g_originalFixedDelta, 1.0 / g_originalFixedDelta, g_benchmarkFlag ? "yes" : "no",
        g_fixedSeedFlag ? "yes" : "no");

    void* rand = *reinterpret_cast<void**>(kRandImport);
    void* srand = *reinterpret_cast<void**>(kSrandImport);
    if (MH_CreateHook(reinterpret_cast<void*>(kUpdateTimeFn), reinterpret_cast<void*>(&HookedUpdateTime),
                      reinterpret_cast<void**>(&g_origUpdateTime)) != MH_OK ||
        MH_CreateHook(rand, reinterpret_cast<void*>(&HookedRand), reinterpret_cast<void**>(&g_origRand)) != MH_OK ||
        MH_CreateHook(srand, reinterpret_cast<void*>(&HookedSrand), reinterpret_cast<void**>(&g_origSrand)) != MH_OK) {
        LOG("Determinism: hooks failed");
        return false;
    }
    // appSRand and the thread lag flag only if they look the way they did when measured.
    if (std::memcmp(reinterpret_cast<const void*>(kAppSRandFn), kAppSRandBytes, sizeof(kAppSRandBytes)) != 0 ||
        MH_CreateHook(reinterpret_cast<void*>(kAppSRandFn), reinterpret_cast<void*>(&HookedAppSRand),
                      reinterpret_cast<void**>(&g_origAppSRand)) != MH_OK) {
        LOG("Determinism: appSRand not hooked (unexpected code at %08X)", unsigned(kAppSRandFn));
    }
    int32_t lag = Global<int32_t>(kAllowOneFrameThreadLag);
    g_threadLagUsable = lag == 0 || lag == 1;
    if (!g_threadLagUsable) LOG("Determinism: OneFrameThreadLag reads %d, leaving it alone", lag);
    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        LOG("Determinism: hooks failed");
        return false;
    }
    g_available = true;
    LOG("Determinism tools ready");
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
    if (g_fixedApplied) {
        Global<int32_t>(kUseFixedTimeStep) = 0;
        Global<double>(kFixedDeltaTime) = g_originalFixedDelta;
        g_fixedApplied = false;
        timectl::SetFixedMode(false);
    }
    if (g_threadLagOff) {
        Global<int32_t>(kAllowOneFrameThreadLag) = g_savedThreadLag;
        g_threadLagOff = false;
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
    return r;
}
bool ReseedOnLoad() { return g_reseedOnLoad; }
void ToggleReseedOnLoad() {
    if (!g_forced) g_reseedOnLoad = !g_reseedOnLoad;
}
void ReseedNow() {
    if (g_available && !g_forced) g_reseedRequested = true;
}

void SetForcedForInputs(bool on) {
    if (on == g_forced) return;
    if (on) {
        g_savedFixed = g_fixedWanted.load();
        g_savedLockstep = g_lockstepWanted.load();
        g_savedReseed = g_reseedOnLoad.load();
        g_fixedWanted = true;
        g_lockstepWanted = true;
        g_reseedOnLoad = true;
    } else {
        // The next frame applies them (BeforeFrame), like a click in the panel would.
        g_fixedWanted = g_savedFixed.load();
        g_lockstepWanted = g_savedLockstep.load();
        g_reseedOnLoad = g_savedReseed.load();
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

}  // namespace tas::determinism
