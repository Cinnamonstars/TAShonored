#include "pickups.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

#include "log.h"
#include "settings.h"
#include "time_control.h"

namespace tas::pickups {
namespace {

// Field offsets (1.2), from the reflection dump (devlog section 3):
constexpr uint32_t kActorFlags = 0x120;      // Actor: bHidden 0x2, bDeleteMe 0x8
constexpr uint32_t kActorFlags2 = 0x124;     // Actor: bPendingDelete 0x400000
constexpr uint32_t kLocation = 0xC4;         // Actor.Location
constexpr uint32_t kPickupFlags = 0x384;     // DisPickup_Base: being destroyed 0x2, on an NPC (pickpocket) 0x4
constexpr uint32_t kTravelling = 0x388;      // DisPickup_Base.m_pTravellingTowardPC: being picked up
constexpr uint32_t kItemTweaks = 0x3B0;      // DisAbstractItemPickup.m_pTweaks
constexpr uint32_t kAbstractItem = 0xDC;     // DisTweaks_AbstractItemPickup.m_pAbstractItem
constexpr uint32_t kCurAmmo = 0x3B0;         // DisStatPickup.m_CurAmmo[8] (filled in when it spawns)
constexpr uint32_t kPawnTweaks = 0x748;      // DishonoredPawn.m_pPawnTweaks
constexpr uint32_t kRuneItem = 0x1E4;        // DisTweaks_PlayerPawn.m_pRuneItem: what a rune gives
constexpr float kUnitsPerMetre = 100.0f;

// What a pickup class is. Decided by its name, or the name of a class it extends.
enum class ClassKind : uint8_t { Other, Mana, Health, Charm, Item, Stat };

struct Pickup {
    uintptr_t actor;
    uintptr_t cls;  // checked every frame: a destroyed actor's memory may be reused
    ClassKind kind;
};

constexpr const char* kCategoryNames[] = {"Mana potions", "Health potions", "Runes",
                                          "Bone charms",  "Grenades and spring razors", "Bullets and bolts"};
constexpr const wchar_t* kCategoryKeys[] = {L"Mana", L"Health", L"Runes", L"Charms", L"Gadgets", L"Ammo"};
constexpr ImU32 kColors[] = {
    IM_COL32(80, 160, 255, 255),  IM_COL32(255, 90, 90, 255),  IM_COL32(200, 120, 255, 255),
    IM_COL32(80, 230, 200, 255),  IM_COL32(255, 170, 60, 255), IM_COL32(230, 220, 150, 255),
};
// eDisAmmoType (DisGlobalEnums): the index into m_CurAmmo.
constexpr const char* kAmmoNames[] = {"Bullets",       "Explosive bullets", "Bolts",    "Sleep darts",
                                      "Incendiary bolts", "Spring razors",  "Grenades", "Sticky grenades"};

std::atomic<bool> g_visible{true};
std::atomic<bool> g_categories[size_t(Category::Count)];
std::atomic<float> g_distance{60.0f};

// Render thread only:
std::unordered_map<uintptr_t, ClassKind> g_classKinds;
std::vector<uintptr_t> g_actors;
std::vector<Pickup> g_pickups;
double g_lastScan = -1e9;
uintptr_t g_scannedPawn = 0;  // a new pawn (load, map change) means scan at once
uintptr_t g_runeItem = 0;

ClassKind KindOf(uintptr_t cls) {
    if (auto found = g_classKinds.find(cls); found != g_classKinds.end()) return found->second;
    ClassKind kind = ClassKind::Other;
    // From the class up through the classes it extends: the first one we know decides.
    uintptr_t c = cls;
    for (int depth = 0; c && depth < 32; ++depth, c = game::SuperClass(c)) {
        std::string name = game::ObjectName(c);
        if (name == "DisElixirMana") kind = ClassKind::Mana;
        else if (name == "DisElixirHealth") kind = ClassKind::Health;
        else if (name == "DisWhaleBoneCharm") kind = ClassKind::Charm;
        else if (name == "DisAbstractItemPickup") kind = ClassKind::Item;
        else if (name == "DisStatPickup") kind = ClassKind::Stat;  // also DishonoredInventoryPickup
        else if (name != "DisAbstractItemPickupNote" && name != "DisAbstractItemPickupAudioLog" &&
                 name != "Actor" && name != "Object") {
            continue;
        }
        break;  // decided (notes and audiographs stay Other)
    }
    if (g_classKinds.size() > 8192) g_classKinds.clear();  // only real classes should get here
    g_classKinds.emplace(cls, kind);
    return kind;
}

void Scan(uintptr_t pawn) {
    g_pickups.clear();
    uintptr_t tweaks = 0;
    g_runeItem = 0;
    if (game::ReadValue(pawn + kPawnTweaks, tweaks)) game::ReadValue(tweaks + kRuneItem, g_runeItem);
    if (!game::LevelActors(g_actors)) return;
    for (uintptr_t actor : g_actors) {
        uintptr_t cls = game::ObjectClass(actor);
        ClassKind kind = cls ? KindOf(cls) : ClassKind::Other;
        if (kind != ClassKind::Other) g_pickups.push_back({actor, cls, kind});
    }
    if (pawn != g_scannedPawn) {
        LOG("Pickups: %zu found among %zu actors", g_pickups.size(), g_actors.size());
    }
}

// What a pickup is right now and its label; false if it isn't one to show (picked up, coins,
// food, a note...).
bool Describe(const Pickup& p, Category& category, std::string& label) {
    switch (p.kind) {
        case ClassKind::Mana: category = Category::Mana, label = "Mana"; return true;
        case ClassKind::Health: category = Category::Health, label = "Health"; return true;
        case ClassKind::Charm: category = Category::Charms, label = "Bone charm"; return true;
        case ClassKind::Item: {
            // Runes and coins are both abstract items: compare with the item a rune gives.
            uintptr_t tweaks = 0, item = 0;
            if (!g_runeItem || !game::ReadValue(p.actor + kItemTweaks, tweaks) ||
                !game::ReadValue(tweaks + kAbstractItem, item) || item != g_runeItem) {
                return false;
            }
            category = Category::Runes, label = "Rune";
            return true;
        }
        case ClassKind::Stat: {
            int32_t ammo[8]{};
            if (!game::ReadMemory(p.actor + kCurAmmo, ammo, sizeof(ammo))) return false;
            bool gadget = false;
            for (int i = 0; i < 8; ++i) {
                if (ammo[i] <= 0 || ammo[i] > 999) continue;
                if (!label.empty()) label += ", ";
                label += std::string(kAmmoNames[i]) + " " + std::to_string(ammo[i]);
                gadget = gadget || i >= 5;
            }
            if (label.empty()) return false;  // food, or emptied
            category = gadget ? Category::Gadgets : Category::Ammo;
            return true;
        }
        default: return false;
    }
}

}  // namespace

const char* CategoryName(Category c) { return kCategoryNames[size_t(c)]; }

void LoadSettings() {
    g_visible = settings::GetBool(L"Pickups", L"Show", true);
    for (size_t i = 0; i < size_t(Category::Count); ++i) g_categories[i] = settings::GetBool(L"Pickups", kCategoryKeys[i], true);
    g_distance = std::clamp(settings::GetFloat(L"Pickups", L"Distance", 60.0f), 5.0f, 500.0f);
}

void Draw(ImDrawList* draw, const world::Camera& cam, const game::Vec3& viewer) {
    uintptr_t pawn = game::PlayerPawn();
    if (!pawn || !g_visible || !cam.valid) return;
    // The list: again after a load or map change (new pawn), and every second for pickups that
    // appear later (dropped by NPCs, out of broken containers).
    double now = timectl::RealSeconds();
    if (pawn != g_scannedPawn || now - g_lastScan > 1.0) {
        Scan(pawn);
        g_scannedPawn = pawn;
        g_lastScan = now;
    }
    float maxDistance = g_distance * kUnitsPerMetre;
    for (const Pickup& p : g_pickups) {
        uint32_t flags = 0, flags2 = 0, pickupFlags = 0;
        uintptr_t travelling = 0;
        game::Vec3 at{};
        if (game::ObjectClass(p.actor) != p.cls || !game::ReadValue(p.actor + kActorFlags, flags) ||
            !game::ReadValue(p.actor + kActorFlags2, flags2) || !game::ReadValue(p.actor + kPickupFlags, pickupFlags) ||
            !game::ReadValue(p.actor + kTravelling, travelling) || !game::ReadValue(p.actor + kLocation, at)) {
            continue;
        }
        // Hidden, destroyed, being destroyed, or flying into your hands right now.
        if ((flags & 0xA) || (flags2 & 0x400000) || (pickupFlags & 0x2) || travelling) continue;
        float dx = at.x - viewer.x, dy = at.y - viewer.y, dz = at.z - viewer.z;
        float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (distance > maxDistance) continue;
        Category category;
        std::string label;
        if (!Describe(p, category, label) || !g_categories[size_t(category)]) continue;
        ImVec2 screen;
        if (!world::Project(cam, at, screen)) continue;

        // Full strength in the nearer half of the range, fading to 40% at its end.
        float fade = distance < maxDistance * 0.5f ? 1.0f : 1.0f - 0.6f * (distance / maxDistance - 0.5f) * 2.0f;
        ImU32 color = (kColors[size_t(category)] & ~IM_COL32_A_MASK) | (ImU32(255 * fade) << IM_COL32_A_SHIFT);
        ImU32 shadow = IM_COL32(0, 0, 0, int(200 * fade));
        if (pickupFlags & 0x4) label += " (pickpocket)";
        char text[160];
        snprintf(text, sizeof(text), "%s  %.0f m", label.c_str(), distance / kUnitsPerMetre);
        draw->AddCircleFilled(screen, 5.0f, color);
        draw->AddCircle(screen, 5.0f, shadow, 0, 1.5f);
        ImVec2 textPos(screen.x + 9.0f, screen.y - 7.0f);
        draw->AddText(ImVec2(textPos.x + 1.0f, textPos.y + 1.0f), shadow, text);  // readable on bright walls
        draw->AddText(textPos, color, text);
    }
}

void Clear() {
    g_pickups.clear();
    g_scannedPawn = 0;
}

bool Visible() { return g_visible; }
void Toggle() {
    g_visible = !g_visible;
    settings::SetBool(L"Pickups", L"Show", g_visible);
}
bool CategoryOn(Category c) { return g_categories[size_t(c)]; }
void SetCategory(Category c, bool on) {
    g_categories[size_t(c)] = on;
    settings::SetBool(L"Pickups", kCategoryKeys[size_t(c)], on);
}
float Distance() { return g_distance; }
void SetDistance(float metres) {
    g_distance = std::clamp(metres, 5.0f, 500.0f);
    settings::SetFloat(L"Pickups", L"Distance", g_distance);
}

}  // namespace tas::pickups
