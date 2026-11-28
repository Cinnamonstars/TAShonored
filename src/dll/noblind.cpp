#include "noblind.h"

#include <windows.h>

#include <MinHook.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "game.h"
#include "log.h"
#include "settings.h"

// These are read by the assembly below, so they live at file scope with plain types.
static volatile uint8_t g_noBlindEnabled = 0;
static uint32_t g_maxAlphaBits = 0;      // MaxDarkness as raw float bits
static void* g_fadeTrampoline = nullptr;  // MinHook: the original instructions + jump back

// HOW THE PATCH WORKS (Dishonored 1.2, function drawing the camera fade)
//   006C5B9A..006C5C06  computes the fade overlay color; alpha (opacity) ends up in the
//                       local variable [ebp-58h], clamped to 0..1, plus the World flag logic
//   006C5C0A            every path continues here (our hook)
// Our code runs at 006C5C0A: if the toggle is on and alpha > MaxDarkness, write
// MaxDarkness into [ebp-58h]. Then the original instructions run as normal.
//
// Comparing floats as integers works because both are >= 0: for non-negative floats,
// a bigger number always has bigger raw bits. That way we only touch EAX (which the next
// original instruction overwrites anyway) and don't disturb any SSE registers.
//
// __declspec(naked): the compiler adds no setup/cleanup code, so registers and the
// stack are exactly as the game left them. (32-bit MSVC only, which is fine here.)
__declspec(naked) static void FadeDetour() {
    __asm {
        cmp byte ptr [g_noBlindEnabled], 0
        je done
        mov eax, dword ptr [ebp-58h]
        cmp eax, dword ptr [g_maxAlphaBits]
        jle done
        mov eax, dword ptr [g_maxAlphaBits]
        mov dword ptr [ebp-58h], eax
    done:
        jmp dword ptr [g_fadeTrampoline]
    }
}

namespace tas::noblind {
namespace {

constexpr uintptr_t kPatchSite = 0x6C5C0A;  // mov eax,[esi+3Ch] / mov ecx,[eax+384h]
constexpr uint8_t kPatchSiteBytes[] = {0x8B, 0x46, 0x3C, 0x8B, 0x88, 0x84, 0x03, 0x00, 0x00};
constexpr uintptr_t kFadeRead = 0x6C5B9A;   // the code the CE table patches
constexpr uint8_t kFadeReadBytes[] = {0x8B, 0x8F, 0x84, 0x03, 0x00, 0x00, 0xF3, 0x0F, 0x10,
                                      0x81, 0x74, 0x02, 0x00, 0x00, 0x0F, 0x2F, 0xC8};
bool g_available = false;
float g_maxDarkness = 0.75f;

}  // namespace

bool Install() {
    if (game::GetVersion() != game::Version::V12) return false;
    if (std::memcmp(reinterpret_cast<const void*>(kFadeRead), kFadeReadBytes, sizeof(kFadeReadBytes)) != 0) {
        LOG("NoBlind: fade code is already modified (Cheat Engine fade table active?); its effect stays on");
    }
    if (std::memcmp(reinterpret_cast<const void*>(kPatchSite), kPatchSiteBytes, sizeof(kPatchSiteBytes)) != 0) {
        LOG("NoBlind: unexpected code at %08X, not patching", unsigned(kPatchSite));
        return false;
    }
    g_maxDarkness = std::clamp(settings::GetFloat(L"NoBlind", L"MaxDarkness", 0.75f), 0.0f, 1.0f);
    std::memcpy(&g_maxAlphaBits, &g_maxDarkness, 4);

    if (MH_CreateHook(reinterpret_cast<void*>(kPatchSite), reinterpret_cast<void*>(&FadeDetour),
                      &g_fadeTrampoline) != MH_OK ||
        MH_EnableHook(reinterpret_cast<void*>(kPatchSite)) != MH_OK) {
        LOG("NoBlind: hook failed");
        return false;
    }
    g_available = true;
    LOG("NoBlind ready (max darkness %.2f)", g_maxDarkness);
    return true;
}

void Toggle() {
    if (g_available) g_noBlindEnabled = g_noBlindEnabled ? 0 : 1;
}
bool Available() { return g_available; }
bool Enabled() { return g_noBlindEnabled != 0; }
float MaxDarkness() { return g_maxDarkness; }
void SetMaxDarkness(float darkness) {
    g_maxDarkness = std::clamp(darkness, 0.0f, 1.0f);
    // One aligned 4-byte write: the detour on the game thread sees either the old or the new value.
    uint32_t bits;
    std::memcpy(&bits, &g_maxDarkness, 4);
    g_maxAlphaBits = bits;
    settings::SetFloat(L"NoBlind", L"MaxDarkness", g_maxDarkness);
}

}  // namespace tas::noblind
