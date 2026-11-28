#include "triggers.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "kismet.h"
#include "log.h"
#include "settings.h"
#include "time_control.h"

namespace tas::triggers {
namespace {

using game::Vec3;

// Field offsets (1.2), from the reflection dump:
constexpr uint32_t kActorFlags2 = 0x124;             // Actor: bCollideActors 0x10000000
constexpr uint32_t kCollisionComponent = 0x208;      // Actor.CollisionComponent (a volume's BrushComponent)
constexpr uint32_t kCylinder = 0x248;                // Trigger.CylinderComponent
constexpr uint32_t kCylinderHalfHeight = 0x1C4;      // CylinderComponent.CollisionHeight (half the height)
constexpr uint32_t kCylinderRadius = 0x1C8;          // CylinderComponent.CollisionRadius
constexpr uint32_t kLocalToWorld = 0x60;             // PrimitiveComponent.LocalToWorld (4x4 matrix)
constexpr uint32_t kBounds = 0xCC;                   // PrimitiveComponent.Bounds: Origin, BoxExtent, SphereRadius
constexpr uint32_t kConvexElems = 0x1C8 + 0x24;      // BrushComponent.BrushAggGeom (+0x1C8) .ConvexElems (+0x24)
constexpr uint32_t kConvexElemSize = 0x64;           // KConvexElem: VertexData +0, FaceTriData +0x18
constexpr uint32_t kDynamicEnabled = 0x278;          // DynamicTriggerVolume.bEnabled (bit 0)
constexpr uint32_t kVolumeFlags = 0x280;             // PhysicsVolume: bPainCausing 0x2, bWaterVolume 0x800;
                                                     // LevelStreamingVolume: bDisabled 0x2
constexpr uint32_t kActorLocation = 0xC4;            // Actor.Location
// A conversation (DisDialogOneShot) is an actor of its own, not where the person is. Its
// m_MeSpeaker (+0x254, a DisOneOffSpeaker) says who talks:
constexpr uint32_t kSpeakerNickName = 0x254;         // m_SpeakerNickName (FName, e.g. "Samuel")
constexpr uint32_t kSpeakerSpawner = 0x254 + 0x8;    // m_pSpawner: the DishonoredSpawner that makes the NPC
constexpr uint32_t kSpeakerActor = 0x254 + 0xC;      // m_pAttachedActor: or an actor it's attached to
constexpr uint32_t kSpeakerVoice = 0x254 + 0x10;     // m_pVoiceData: the conversation's voice data
constexpr uint32_t kSpawnedPawns = 0x264;            // DishonoredSpawner.m_SpawnedPawns (TArray of pawns)
// An NPC lists the voice data of its conversations: DishonoredNPCPawn.m_SpawnerInfo (+0xC80)
// .m_DialogOneShots (+0x4), a TArray of DisSpeakerOneShotInfo (8 bytes, m_pOneShot +0).
constexpr uint32_t kPawnOneShots = 0xC80 + 0x4;
constexpr uint32_t kPawnCylinder = 0x3E0;            // Pawn.CylinderComponent (CollisionHeight +0x1C4)
constexpr float kUnitsPerMetre = 100.0f;
constexpr float kLabelDistance = 20.0f * kUnitsPerMetre;
constexpr float kMarkerRadius = 60.0f;               // the ring around an interactable that changes the map
constexpr ImU32 kMapChangeColor = IM_COL32(255, 80, 255, 255);

// MapChangeActor: any other actor whose "used" event leads to a map change (a door, a boat).
enum class Kind : uint8_t {
    Other,
    TriggerVolume,
    DynamicTriggerVolume,
    Trigger,
    Blocking,
    Physics,
    Water,
    Streaming,
    MapChangeActor
};

struct Shape {
    std::vector<std::pair<Vec3, Vec3>> edges;  // world space (volumes)
    bool cylinder = false;                     // triggers: drawn from these
    float cylinderRadius = 0.f, cylinderHalfHeight = 0.f;
    Vec3 center{};
    float radius = 0.f;  // bounding sphere, for the distance check
};

struct Volume {
    uintptr_t actor = 0, cls = 0;
    Kind kind = Kind::Other;
    std::string name;  // the actor's object name, e.g. "TriggerVolume_12" (as Kismet refers to it)
    Shape shape;
    std::optional<kismet::MapChange> mapChange;  // its Kismet events lead to a map change
    bool dialog = false;                         // a conversation: drawn at its speaker
    uintptr_t speaker = 0, speakerClass = 0;     // ...found at each scan (FindSpeaker)
    bool speakerIsPawn = false;                  // ...an NPC: the ring goes at its feet
    std::string speakerHow;                      // how it was found, for the log
};

constexpr const char* kCategoryNames[] = {"Triggers", "Blocking volumes (invisible walls)", "Pain and water volumes",
                                          "Level streaming volumes"};
constexpr const wchar_t* kCategoryKeys[] = {L"Triggers", L"Blocking", L"PainWater", L"Streaming"};
constexpr bool kCategoryDefaults[] = {true, false, false, false};

std::atomic<bool> g_visible{false};
std::atomic<bool> g_categories[size_t(Category::Count)];
std::atomic<float> g_distance{40.0f};

// Render thread only:
std::unordered_map<uintptr_t, Kind> g_classKinds;
std::vector<uintptr_t> g_actors;
std::vector<Volume> g_volumes;
std::unordered_map<uintptr_t, uintptr_t> g_noMapChange;  // other actors already checked: actor -> its class
uintptr_t g_scannedPawn = 0;
double g_lastScan = -1e9;
bool g_loggedMismatch = false;

Kind KindOf(uintptr_t cls) {
    if (auto found = g_classKinds.find(cls); found != g_classKinds.end()) return found->second;
    Kind kind = Kind::Other;
    // From the class up through the classes it extends: the first one we know decides.
    uintptr_t c = cls;
    for (int depth = 0; c && depth < 32; ++depth, c = game::SuperClass(c)) {
        std::string name = game::ObjectName(c);
        if (name == "DynamicTriggerVolume") kind = Kind::DynamicTriggerVolume;
        else if (name == "TriggerVolume") kind = Kind::TriggerVolume;
        else if (name == "Trigger") kind = Kind::Trigger;
        else if (name == "BlockingVolume") kind = Kind::Blocking;
        else if (name == "WaterVolume" || name == "DishonoredWaterVolume") kind = Kind::Water;
        else if (name == "PhysicsVolume") kind = Kind::Physics;
        else if (name == "LevelStreamingVolume") kind = Kind::Streaming;
        else if (name != "DefaultPhysicsVolume" && name != "Actor" && name != "Object") continue;
        break;  // decided (the default physics volume, the whole world, stays Other)
    }
    if (g_classKinds.size() > 8192) g_classKinds.clear();
    g_classKinds.emplace(cls, kind);
    return kind;
}

// Is the class (or one it extends) named `name`? Cached per class and name.
bool IsA(uintptr_t cls, const char* name) {
    static std::map<std::pair<uintptr_t, std::string>, bool> cache;
    auto key = std::make_pair(cls, std::string(name));
    if (auto found = cache.find(key); found != cache.end()) return found->second;
    bool result = false;
    for (uintptr_t c = cls; c && !result; c = game::SuperClass(c)) result = game::ObjectName(c) == name;
    if (cache.size() > 8192) cache.clear();
    cache.emplace(key, result);
    return result;
}

// Reads a TArray of pointers-first entries (`stride` bytes each): the first field of each.
std::vector<uintptr_t> ReadFirstFields(uintptr_t array, uint32_t stride) {
    uintptr_t data = 0;
    int32_t count = 0;
    std::vector<uintptr_t> out;
    if (!game::ReadValue(array, data) || !game::ReadValue(array + 4, count) || !data || count <= 0 || count > 64) return out;
    for (int32_t i = 0; i < count; ++i) {
        uintptr_t value = 0;
        if (game::ReadValue(data + uintptr_t(i) * stride, value) && value) out.push_back(value);
    }
    return out;
}

// Who speaks in a conversation, in the order that's most certain:
// 1. the actor it's attached to;
// 2. the NPC that lists the conversation's voice data among its own conversations;
// 3. the NPC its spawner made;
// 4. the spawner itself (its NPC isn't there), or the conversation itself (no speaker named).
// `how` says which, for the log. `isPawn`: an NPC (1-3 can be one).
uintptr_t FindSpeaker(uintptr_t dialog, const std::vector<uintptr_t>& npcs, std::string& how, bool& isPawn) {
    uintptr_t actor = 0, voice = 0, spawner = 0;
    isPawn = false;
    // Samuel's conversation is "attached" to his spawner: that's not where he stands, so a
    // spawner goes on to the next steps instead.
    bool attachedSpawner = false;
    if (game::ReadValue(dialog + kSpeakerActor, actor) && actor) {
        attachedSpawner = IsA(game::ObjectClass(actor), "DishonoredSpawner");
    }
    if (actor && !attachedSpawner) {
        how = "the actor it's attached to";
        isPawn = IsA(game::ObjectClass(actor), "DishonoredNPCPawn");
        return actor;
    }
    if (game::ReadValue(dialog + kSpeakerVoice, voice) && voice) {
        for (uintptr_t npc : npcs) {
            for (uintptr_t oneShot : ReadFirstFields(npc + kPawnOneShots, 8)) {
                if (oneShot != voice) continue;
                how = "the NPC with its voice data";
                isPawn = true;
                return npc;
            }
        }
    }
    if (!game::ReadValue(dialog + kSpeakerSpawner, spawner) || !spawner) spawner = attachedSpawner ? actor : 0;
    if (!spawner) {
        how = "the conversation itself (no speaker found)";
        return dialog;
    }
    if (std::vector<uintptr_t> pawns = ReadFirstFields(spawner + kSpawnedPawns, 4); !pawns.empty()) {
        how = "the NPC its spawner made";
        isPawn = true;
        return pawns.front();
    }
    how = "its spawner (no NPC found)";
    return spawner;
}

// The speakers of the conversations among `volumes`, found again at each scan (NPCs come and go).
void FindSpeakers(std::vector<Volume>& volumes) {
    std::vector<uintptr_t> npcs;
    bool any = std::any_of(volumes.begin(), volumes.end(), [](const Volume& v) { return v.dialog; });
    if (!any) return;
    for (uintptr_t actor : g_actors) {
        if (uintptr_t cls = game::ObjectClass(actor); cls && IsA(cls, "DishonoredNPCPawn")) npcs.push_back(actor);
    }
    for (Volume& v : volumes) {
        if (!v.dialog) continue;
        std::string how;
        v.speaker = FindSpeaker(v.actor, npcs, how, v.speakerIsPawn);
        v.speakerClass = game::ObjectClass(v.speaker);
        if (how != v.speakerHow) {
            LOG("Triggers: %s: speaker is %s (%s)", v.name.c_str(), how.c_str(), game::ObjectName(v.speaker).c_str());
            v.speakerHow = how;
        }
    }
}

// Where a map-change marker goes: the actor (a door), or a conversation's speaker; for an NPC,
// at its feet (an actor's Location is the middle of its collision cylinder).
Vec3 MarkerSpot(const Volume& v) {
    uintptr_t at = v.actor;
    bool pawn = false;
    if (v.dialog && v.speaker && game::ObjectClass(v.speaker) == v.speakerClass) {
        at = v.speaker;
        pawn = v.speakerIsPawn;
    }
    Vec3 spot = v.shape.center;
    game::ReadValue(at + kActorLocation, spot);
    uintptr_t cylinder = 0;
    float halfHeight = 0.0f;
    if (pawn && game::ReadValue(at + kPawnCylinder, cylinder) && game::ReadValue(cylinder + kCylinderHalfHeight, halfHeight) &&
        halfHeight > 0.0f && halfHeight < 500.0f) {
        spot.z -= halfHeight;
    }
    return spot;
}

Category CategoryOf(Kind kind) {
    switch (kind) {
        case Kind::Blocking: return Category::Blocking;
        case Kind::Physics:
        case Kind::Water: return Category::PainWater;
        case Kind::Streaming: return Category::Streaming;
        default: return Category::Triggers;
    }
}

Vec3 Add(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 Sub(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 Cross(const Vec3& a, const Vec3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float Dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 Normalized(const Vec3& v) {
    float length = std::sqrt(Dot(v, v));
    return length > 0.f ? Vec3{v.x / length, v.y / length, v.z / length} : Vec3{};
}

// Unreal multiplies a row vector by the matrix: world = x * row0 + y * row1 + z * row2 + row3.
Vec3 Transform(const float m[16], const Vec3& v) {
    return {v.x * m[0] + v.y * m[4] + v.z * m[8] + m[12], v.x * m[1] + v.y * m[5] + v.z * m[9] + m[13],
            v.x * m[2] + v.y * m[6] + v.z * m[10] + m[14]};
}

// The 12 edges of the box the engine keeps around the component (axis-aligned, world space).
void BoxEdges(const Vec3& origin, const Vec3& extent, Shape& out) {
    Vec3 c[8];
    for (int i = 0; i < 8; ++i) {
        c[i] = {origin.x + (i & 1 ? extent.x : -extent.x), origin.y + (i & 2 ? extent.y : -extent.y),
                origin.z + (i & 4 ? extent.z : -extent.z)};
    }
    for (int i = 0; i < 8; ++i) {
        for (int bit : {1, 2, 4}) {
            if (!(i & bit)) out.edges.push_back({c[i], c[i | bit]});
        }
    }
}

// A volume's real shape: the convex hulls of its brush, as triangles. Each edge between two
// triangles of the same face (the diagonals) is left out, so a box shows as a box. Checked
// against the engine's own bounding box: false if they disagree (then the box is drawn).
bool HullEdges(uintptr_t component, const Vec3& boundsOrigin, const Vec3& boundsExtent, Shape& out) {
    float m[16];
    uintptr_t elements = 0;
    int32_t elementCount = 0;
    if (!game::ReadMemory(component + kLocalToWorld, m, sizeof(m)) ||
        !game::ReadValue(component + kConvexElems, elements) ||
        !game::ReadValue(component + kConvexElems + 4, elementCount) || elementCount <= 0 || elementCount > 64) {
        return false;
    }
    Vec3 low{1e30f, 1e30f, 1e30f}, high{-1e30f, -1e30f, -1e30f};
    for (int32_t e = 0; e < elementCount; ++e) {
        uintptr_t element = elements + uintptr_t(e) * kConvexElemSize;
        uintptr_t vertexData = 0, triangleData = 0;
        int32_t vertexCount = 0, indexCount = 0;
        if (!game::ReadValue(element, vertexData) || !game::ReadValue(element + 4, vertexCount) ||
            !game::ReadValue(element + 0x18, triangleData) || !game::ReadValue(element + 0x1C, indexCount) ||
            vertexCount < 4 || vertexCount > 1024 || indexCount < 12 || indexCount > 12288 || indexCount % 3) {
            return false;
        }
        std::vector<Vec3> vertices(static_cast<size_t>(vertexCount));
        std::vector<int32_t> indices(static_cast<size_t>(indexCount));
        if (!game::ReadMemory(vertexData, vertices.data(), sizeof(Vec3) * vertices.size()) ||
            !game::ReadMemory(triangleData, indices.data(), sizeof(int32_t) * indices.size())) {
            return false;
        }
        for (Vec3& v : vertices) {
            v = Transform(m, v);
            low = {std::min(low.x, v.x), std::min(low.y, v.y), std::min(low.z, v.z)};
            high = {std::max(high.x, v.x), std::max(high.y, v.y), std::max(high.z, v.z)};
        }
        // Each edge with the normals of the triangles on either side of it.
        struct EdgeSides {
            Vec3 first{};
            int count = 0;
            bool flat = false;  // the two triangles lie in one plane
        };
        std::map<uint64_t, EdgeSides> edges;
        for (int32_t t = 0; t < indexCount; t += 3) {
            int32_t i[3] = {indices[t], indices[t + 1], indices[t + 2]};
            if (std::min({i[0], i[1], i[2]}) < 0 || std::max({i[0], i[1], i[2]}) >= vertexCount) return false;
            Vec3 normal = Normalized(Cross(Sub(vertices[i[1]], vertices[i[0]]), Sub(vertices[i[2]], vertices[i[0]])));
            for (int k = 0; k < 3; ++k) {
                uint32_t a = uint32_t(i[k]), b = uint32_t(i[(k + 1) % 3]);
                EdgeSides& side = edges[(uint64_t(std::min(a, b)) << 32) | std::max(a, b)];
                if (side.count == 0) side.first = normal;
                if (side.count == 1) side.flat = Dot(side.first, normal) > 0.999f;
                ++side.count;
            }
        }
        for (const auto& [key, side] : edges) {
            if (side.count == 2 && side.flat) continue;
            out.edges.push_back({vertices[key >> 32], vertices[key & 0xFFFFFFFF]});
        }
    }
    // The hull's box must match the engine's (allowing a little slack).
    Vec3 boundsLow = Sub(boundsOrigin, boundsExtent), boundsHigh = Add(boundsOrigin, boundsExtent);
    float slack = std::max(16.0f, 0.02f * std::max({boundsExtent.x, boundsExtent.y, boundsExtent.z}));
    bool match = std::fabs(low.x - boundsLow.x) < slack && std::fabs(low.y - boundsLow.y) < slack &&
                 std::fabs(low.z - boundsLow.z) < slack && std::fabs(high.x - boundsHigh.x) < slack &&
                 std::fabs(high.y - boundsHigh.y) < slack && std::fabs(high.z - boundsHigh.z) < slack;
    if (!match) {
        if (!g_loggedMismatch) {
            LOG("Triggers: a volume's hull (%.0f %.0f %.0f .. %.0f %.0f %.0f) doesn't match its bounds (%.0f %.0f %.0f .. "
                "%.0f %.0f %.0f); drawing bounding boxes for such volumes",
                low.x, low.y, low.z, high.x, high.y, high.z, boundsLow.x, boundsLow.y, boundsLow.z, boundsHigh.x,
                boundsHigh.y, boundsHigh.z);
        }
        g_loggedMismatch = true;
        out.edges.clear();
        return false;
    }
    return true;
}

bool BuildShape(const Volume& v, Shape& out) {
    if (v.kind == Kind::Trigger) {
        uintptr_t cylinder = 0;
        float m[16];
        if (!game::ReadValue(v.actor + kCylinder, cylinder) || !game::ReadMemory(cylinder + kLocalToWorld, m, sizeof(m)) ||
            !game::ReadValue(cylinder + kCylinderRadius, out.cylinderRadius) ||
            !game::ReadValue(cylinder + kCylinderHalfHeight, out.cylinderHalfHeight)) {
            return false;
        }
        out.cylinder = true;
        out.center = {m[12], m[13], m[14]};
        out.radius = std::sqrt(out.cylinderRadius * out.cylinderRadius + out.cylinderHalfHeight * out.cylinderHalfHeight);
        return out.cylinderRadius > 0.f;
    }
    uintptr_t component = 0;
    float bounds[7];
    if (!game::ReadValue(v.actor + kCollisionComponent, component) ||
        !game::ReadMemory(component + kBounds, bounds, sizeof(bounds))) {
        return false;
    }
    Vec3 origin{bounds[0], bounds[1], bounds[2]}, extent{bounds[3], bounds[4], bounds[5]};
    out.center = origin;
    out.radius = bounds[6];
    if (!HullEdges(component, origin, extent, out)) BoxEdges(origin, extent, out);
    return true;
}

void Scan(uintptr_t pawn) {
    bool newPawn = pawn != g_scannedPawn;
    if (newPawn) {  // a load: every actor is new
        g_volumes.clear();
        g_noMapChange.clear();
        kismet::Reset();
    }
    if (!game::LevelActors(g_actors)) return;
    kismet::AddRoots(g_actors);  // the level scripts, for remote events (kismet.h)
    // Shapes already read are kept; volumes of streaming levels that went away are dropped.
    std::unordered_map<uintptr_t, size_t> known;
    for (size_t i = 0; i < g_volumes.size(); ++i) known[g_volumes[i].actor] = i;
    std::vector<Volume> next;
    for (uintptr_t actor : g_actors) {
        uintptr_t cls = game::ObjectClass(actor);
        if (!cls) continue;
        if (auto found = known.find(actor); found != known.end() && g_volumes[found->second].cls == cls) {
            next.push_back(std::move(g_volumes[found->second]));
            continue;
        }
        Volume v;
        v.actor = actor;
        v.cls = cls;
        v.kind = KindOf(cls);
        if (v.kind == Kind::Other) {
            // Not a volume: is it something you use that changes the map? Each actor is checked
            // once (remembered with its class, in case a new actor gets the same address).
            if (auto checked = g_noMapChange.find(actor); checked != g_noMapChange.end() && checked->second == cls) {
                continue;
            }
            if (kismet::HasEvents(actor)) v.mapChange = kismet::MapChangeOf(actor, true);
            if (!v.mapChange) {
                g_noMapChange[actor] = cls;
                continue;
            }
            v.kind = Kind::MapChangeActor;
            v.name = game::ObjectName(actor);
            v.dialog = IsA(cls, "DisDialogOneShot");
            int32_t nickname = -1;
            if (v.dialog && game::ReadValue(actor + kSpeakerNickName, nickname)) {
                if (std::string speaker = game::NameText(nickname); !speaker.empty() && speaker != "None") {
                    v.name = speaker + " (talk)";
                }
            }
            game::ReadValue(actor + kActorLocation, v.shape.center);  // a conversation's: until its speaker is found
            v.shape.radius = kMarkerRadius;
            next.push_back(std::move(v));
            continue;
        }
        v.name = game::ObjectName(actor);
        if (!BuildShape(v, v.shape)) continue;
        if (kismet::HasEvents(actor)) v.mapChange = kismet::MapChangeOf(actor, false);
        next.push_back(std::move(v));
    }
    if (newPawn) {
        auto changes = std::count_if(next.begin(), next.end(), [](const Volume& v) { return v.mapChange.has_value(); });
        LOG("Triggers: %zu volumes, triggers and interactables, %d of them lead to a map change", next.size(),
            int(changes));
        kismet::LogSummary();
    }
    FindSpeakers(next);
    g_volumes = std::move(next);
}

ImU32 ColorOf(Kind kind, uint32_t volumeFlags) {
    switch (kind) {
        case Kind::Trigger: return IM_COL32(255, 140, 40, 255);
        case Kind::Blocking: return IM_COL32(190, 190, 205, 255);
        case Kind::Streaming: return IM_COL32(90, 220, 110, 255);
        case Kind::Water: return IM_COL32(70, 150, 255, 255);
        case Kind::Physics: return (volumeFlags & 0x2) ? IM_COL32(255, 70, 70, 255) : IM_COL32(70, 150, 255, 255);
        default: return IM_COL32(255, 220, 60, 255);  // trigger volumes
    }
}

void DrawCylinder(ImDrawList* draw, const world::Camera& cam, const Shape& s, ImU32 color) {
    Vec3 bottom{s.center.x, s.center.y, s.center.z - s.cylinderHalfHeight};
    Vec3 top{s.center.x, s.center.y, s.center.z + s.cylinderHalfHeight};
    world::GroundCircle(draw, cam, bottom, s.cylinderRadius, color, 1.5f);
    world::GroundCircle(draw, cam, top, s.cylinderRadius, color, 1.5f);
    for (int i = 0; i < 4; ++i) {
        float angle = float(i) * 1.5707964f;
        Vec3 offset{std::cos(angle) * s.cylinderRadius, std::sin(angle) * s.cylinderRadius, 0.f};
        world::Line(draw, cam, Add(bottom, offset), Add(top, offset), color, 1.5f);
    }
}

}  // namespace

const char* CategoryName(Category c) { return kCategoryNames[size_t(c)]; }

void LoadSettings() {
    g_visible = settings::GetBool(L"Triggers", L"Show", false);
    for (size_t i = 0; i < size_t(Category::Count); ++i) {
        g_categories[i] = settings::GetBool(L"Triggers", kCategoryKeys[i], kCategoryDefaults[i]);
    }
    g_distance = std::clamp(settings::GetFloat(L"Triggers", L"Distance", 40.0f), 5.0f, 500.0f);
}

void Draw(ImDrawList* draw, const world::Camera& cam, const Vec3& viewer) {
    uintptr_t pawn = game::PlayerPawn();
    if (!pawn || !g_visible || !cam.valid) return;
    double now = timectl::RealSeconds();
    if (pawn != g_scannedPawn || now - g_lastScan > 2.0) {
        Scan(pawn);
        g_scannedPawn = pawn;
        g_lastScan = now;
    }
    float maxDistance = g_distance * kUnitsPerMetre;
    for (const Volume& v : g_volumes) {
        if (!g_categories[size_t(CategoryOf(v.kind))] || game::ObjectClass(v.actor) != v.cls) continue;
        Vec3 center = v.shape.center;
        bool marker = v.kind == Kind::MapChangeActor;
        if (marker) center = MarkerSpot(v);  // read every frame: it can move (an NPC walks around)
        Vec3 d = Sub(center, viewer);
        float distance = std::sqrt(Dot(d, d));
        if (distance - v.shape.radius > maxDistance) continue;
        uint32_t flags2 = 0, volumeFlags = 0, dynamicFlags = 0;
        game::ReadValue(v.actor + kActorFlags2, flags2);
        if (v.kind == Kind::Physics || v.kind == Kind::Water || v.kind == Kind::Streaming) {
            game::ReadValue(v.actor + kVolumeFlags, volumeFlags);
        }
        // Only pain-causing or water physics volumes are interesting.
        if (v.kind == Kind::Physics && !(volumeFlags & 0x802)) continue;
        bool active = v.kind == Kind::Streaming ? !(volumeFlags & 0x2) : (flags2 & 0x10000000) != 0;
        if (v.kind == Kind::DynamicTriggerVolume && game::ReadValue(v.actor + kDynamicEnabled, dynamicFlags)) {
            active = active && (dynamicFlags & 1);
        }
        if (marker) active = true;  // something you use: its collision doesn't matter
        // A map change whose events are all switched off (or used up) doesn't fire (yet).
        bool eventOn = !v.mapChange || kismet::Enabled(*v.mapChange);
        ImU32 color = v.mapChange ? kMapChangeColor : ColorOf(v.kind, volumeFlags);
        if (!active || !eventOn) color = (color & ~IM_COL32_A_MASK) | (ImU32(70) << IM_COL32_A_SHIFT);  // faint
        ImVec2 screen;
        bool onScreen = world::Project(cam, center, screen);
        if (marker) {
            world::GroundCircle(draw, cam, center, kMarkerRadius, color, 2.0f);
            if (onScreen) draw->AddCircleFilled(screen, 5.0f, color);
        } else if (v.shape.cylinder) {
            DrawCylinder(draw, cam, v.shape, color);
        } else {
            for (const auto& [a, b] : v.shape.edges) world::Line(draw, cam, a, b, color, 1.5f);
        }
        // Map changes are labeled as far as they're drawn, everything else only up close.
        if (onScreen && distance < (v.mapChange ? maxDistance : kLabelDistance)) {
            std::string label = v.name;
            if (v.mapChange) label += " -> " + v.mapChange->destination;
            if (!active) {
                label += " (off)";
            } else if (!eventOn) {
                label += " (event off)";
            }
            draw->AddText(ImVec2(screen.x + 1.0f, screen.y + 1.0f), IM_COL32(0, 0, 0, 200), label.c_str());
            draw->AddText(screen, color, label.c_str());
        }
    }
}

void Clear() {
    g_volumes.clear();
    g_noMapChange.clear();
    g_scannedPawn = 0;
    kismet::Reset();
}

bool Visible() { return g_visible; }
void Toggle() {
    g_visible = !g_visible;
    settings::SetBool(L"Triggers", L"Show", g_visible);
}
bool CategoryOn(Category c) { return g_categories[size_t(c)]; }
void SetCategory(Category c, bool on) {
    g_categories[size_t(c)] = on;
    settings::SetBool(L"Triggers", kCategoryKeys[size_t(c)], on);
}
float Distance() { return g_distance; }
void SetDistance(float metres) {
    g_distance = std::clamp(metres, 5.0f, 500.0f);
    settings::SetFloat(L"Triggers", L"Distance", g_distance);
}

}  // namespace tas::triggers
