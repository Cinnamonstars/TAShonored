#include "game.h"

#include <windows.h>

#include <cstring>

#include "log.h"

namespace tas::game {
namespace {

// Addresses for each supported version. "Module-relative" means: add the address
// where Dishonored.exe is loaded (always 0x400000, the exe has no ASLR) to get
// the real address. Sources: MrWalrus' D-Trainer (memoryLibrary.ini) and
// fatalis' LiveSplit.Dishonored, which agree with each other.
struct Offsets {
    uint32_t playerPtr;  // module-relative static pointer -> player pawn
    uint32_t position;   // pawn + offset -> Vec3
    uint32_t velocity;   // pawn + offset -> Vec3
    uint32_t health;     // pawn + offset -> int32
    uint32_t mana;       // pawn + offset -> int32
};

constexpr uint32_t kImageSize12 = 0x01160000;  // SizeOfImage of the 1.2 exe
constexpr Offsets kOffsets12{0xFCCBDC, 0xC4, 0x1B4, 0x344, 0xA58};

Version g_version = Version::Unknown;
const Offsets* g_offsets = nullptr;
uintptr_t g_base = 0;
uint32_t g_imageSize = 0;

// Copies memory, returning false instead of crashing if the address is invalid.
// __try/__except is MSVC "structured exception handling": a bad read raises an
// access violation, which we catch here. This function must not contain C++
// objects with destructors, which is why it's tiny and separate.
bool SafeCopy(void* dst, uintptr_t src, size_t size) {
    __try {
        memcpy(dst, reinterpret_cast<const void*>(src), size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <class T>
bool Read(uintptr_t address, T& out) {
    return address != 0 && SafeCopy(&out, address, sizeof(T));
}

}  // namespace

void Init() {
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(g_base + dos->e_lfanew);
    g_imageSize = nt->OptionalHeader.SizeOfImage;

    if (g_imageSize == kImageSize12) {
        g_version = Version::V12;
        g_offsets = &kOffsets12;
    }
    LOG("Game module base 0x%08X, image size 0x%08X -> version %s",
        static_cast<unsigned>(g_base), g_imageSize, VersionName());
}

Version GetVersion() { return g_version; }

const char* VersionName() {
    switch (g_version) {
        case Version::V12: return "1.2";
        default: return "unknown";
    }
}

uint32_t ImageSize() { return g_imageSize; }

PlayerSnapshot ReadPlayer() {
    PlayerSnapshot s;
    if (!g_offsets) return s;

    uintptr_t pawn = 0;
    if (!Read(g_base + g_offsets->playerPtr, pawn) || pawn == 0) return s;
    s.pawn = pawn;

    bool ok = Read(pawn + g_offsets->position, s.position) &&
              Read(pawn + g_offsets->velocity, s.velocity) &&
              Read(pawn + g_offsets->health, s.health) &&
              Read(pawn + g_offsets->mana, s.mana);
    s.valid = ok;
    return s;
}

}  // namespace tas::game
