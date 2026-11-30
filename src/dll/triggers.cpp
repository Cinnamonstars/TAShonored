#include "triggers.h"

#include <algorithm>
#include <atomic>
#include <cmath>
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
// Hidden collision meshes (devlog section 23):
constexpr uint32_t kAllComponents = 0x44;            // Actor.AllComponents (TArray of components)
constexpr uint32_t kComponentOwner = 0x48;           // ActorComponent.Owner
constexpr uint32_t kPrimitiveFlags = 0x114;          // PrimitiveComponent: HiddenGame 0x4
constexpr uint32_t kPrimitiveCollision = 0x118;      // PrimitiveComponent: CollideActors 0x10, BlockActors 0x40
constexpr uint32_t kStaticMesh = 0x1DC;              // StaticMeshComponent.StaticMesh
constexpr uint32_t kMeshBodySetup = 0x88;            // StaticMesh.BodySetup: its simple collision
constexpr uint32_t kMeshBounds = 0x8C;               // StaticMesh.Bounds (native, measured): origin, extent, radius
constexpr uint32_t kMeshSimpleBox = 0xC4;            // StaticMesh.UseSimpleBoxCollision (bit 0)
constexpr uint32_t kBoxElems = 0x44 + 0xC;           // RB_BodySetup.AggGeom (+0x44) .BoxElems (+0xC)
constexpr uint32_t kBoxElemSize = 0x50;              // KBoxElem: TM (4x4 matrix) +0, full sizes X/Y/Z +0x40
constexpr float kUnitsPerMetre = 100.0f;
constexpr float kLabelDistance = 20.0f * kUnitsPerMetre;
constexpr float kMarkerRadius = 60.0f;               // the ring around an interactable that changes the map
constexpr ImU32 kMapChangeColor = IM_COL32(255, 80, 255, 255);

// MapChangeActor: any other actor whose "used" event leads to a map change (a door, a boat).
// CollisionMesh: a hidden static mesh that blocks. Its entry is the mesh's component, not an actor.
enum class Kind : uint8_t {
    Other,
    TriggerVolume,
    DynamicTriggerVolume,
    Trigger,
    Blocking,
    Physics,
    Water,
    Streaming,
    MapChangeActor,
    CollisionMesh
};

// A flat face of a convex piece of a shape, for drawing it solid.
struct Face {
    std::vector<Vec3> points;  // its corners, in order around it (world space)
    Vec3 normal{};             // pointing out of the piece
};

struct Shape {
    std::vector<std::pair<Vec3, Vec3>> edges;  // world space (volumes)
    std::vector<std::vector<Face>> pieces;     // the same shape as faces, per convex piece
    bool cylinder = false;                     // triggers: drawn from these
    float cylinderRadius = 0.f, cylinderHalfHeight = 0.f;
    Vec3 center{};
    float radius = 0.f;  // bounding sphere, for the distance check
};

struct Volume {
    uintptr_t actor = 0, cls = 0;  // for a CollisionMesh: the component and its class
    Kind kind = Kind::Other;
    std::string name;  // the actor's object name, e.g. "TriggerVolume_12" (as Kismet refers to it)
    Shape shape;
    std::optional<kismet::MapChange> mapChange;  // its Kismet events lead to a map change
    bool dialog = false;                         // a conversation: drawn at its speaker
    uintptr_t speaker = 0, speakerClass = 0;     // ...found at each scan (FindSpeaker)
    bool speakerIsPawn = false;                  // ...an NPC: the ring goes at its feet
};

constexpr const char* kCategoryNames[] = {"Triggers", "Blocking volumes (invisible walls)",
                                          "Hidden collision meshes (invisible walls)", "Pain and water volumes",
                                          "Level streaming volumes"};
constexpr const wchar_t* kCategoryKeys[] = {L"Triggers", L"Blocking", L"HiddenMeshes", L"PainWater", L"Streaming"};
constexpr bool kCategoryDefaults[] = {true, false, false, false, false};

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

// Is the class (or one it extends) named `name`? Cached per class and name. `name` is always a
// string literal here, so its address can stand for the text (no string is built per call).
bool IsA(uintptr_t cls, const char* name) {
    static std::map<std::pair<uintptr_t, uintptr_t>, bool> cache;
    auto key = std::make_pair(cls, reinterpret_cast<uintptr_t>(name));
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
// `isPawn`: an NPC (1-3 can be one).
uintptr_t FindSpeaker(uintptr_t dialog, const std::vector<uintptr_t>& npcs, bool& isPawn) {
    uintptr_t actor = 0, voice = 0, spawner = 0;
    isPawn = false;
    // Samuel's conversation is "attached" to his spawner: that's not where he stands, so a
    // spawner goes on to the next steps instead.
    bool attachedSpawner = false;
    if (game::ReadValue(dialog + kSpeakerActor, actor) && actor) {
        attachedSpawner = IsA(game::ObjectClass(actor), "DishonoredSpawner");
    }
    if (actor && !attachedSpawner) {
        isPawn = IsA(game::ObjectClass(actor), "DishonoredNPCPawn");
        return actor;
    }
    if (game::ReadValue(dialog + kSpeakerVoice, voice) && voice) {
        for (uintptr_t npc : npcs) {
            for (uintptr_t oneShot : ReadFirstFields(npc + kPawnOneShots, 8)) {
                if (oneShot != voice) continue;
                isPawn = true;
                return npc;
            }
        }
    }
    if (!game::ReadValue(dialog + kSpeakerSpawner, spawner) || !spawner) spawner = attachedSpawner ? actor : 0;
    if (!spawner) return dialog;
    if (std::vector<uintptr_t> pawns = ReadFirstFields(spawner + kSpawnedPawns, 4); !pawns.empty()) {
        isPawn = true;
        return pawns.front();
    }
    return spawner;
}

// The speakers of the conversations among `volumes`, found again at each scan (NPCs come and go).
void FindSpeakers(std::vector<Volume>& volumes) {
    bool any = std::any_of(volumes.begin(), volumes.end(), [](const Volume& v) { return v.dialog; });
    if (!any) return;
    std::vector<uintptr_t> npcs;
    for (uintptr_t actor : g_actors) {
        if (uintptr_t cls = game::ObjectClass(actor); cls && IsA(cls, "DishonoredNPCPawn")) npcs.push_back(actor);
    }
    for (Volume& v : volumes) {
        if (!v.dialog) continue;
        v.speaker = FindSpeaker(v.actor, npcs, v.speakerIsPawn);
        v.speakerClass = game::ObjectClass(v.speaker);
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
        case Kind::CollisionMesh: return Category::HiddenMeshes;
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

// Adds a face to a convex piece from its corners in any order: they're sorted by angle around
// the face's middle, and the normal is turned away from `inside` (a point inside the piece).
void AddFace(std::vector<Vec3> points, const Vec3& inside, std::vector<Face>& piece) {
    if (points.size() < 3) return;
    Vec3 middle{};
    for (const Vec3& p : points) middle = Add(middle, p);
    float n = float(points.size());
    middle = {middle.x / n, middle.y / n, middle.z / n};
    Vec3 normal{};
    for (size_t i = 1; i + 1 < points.size() && Dot(normal, normal) < 0.5f; ++i) {
        normal = Normalized(Cross(Sub(points[i], points[0]), Sub(points[i + 1], points[0])));
    }
    if (Dot(normal, normal) < 0.5f) return;  // all in a line: no face
    if (Dot(normal, Sub(middle, inside)) < 0.f) normal = {-normal.x, -normal.y, -normal.z};
    // Two directions in the face's plane, to measure each corner's angle around the middle.
    Vec3 axisX = Normalized(Sub(points[0], middle)), axisY = Cross(normal, axisX);
    auto angle = [&](const Vec3& p) { return std::atan2(Dot(Sub(p, middle), axisY), Dot(Sub(p, middle), axisX)); };
    std::sort(points.begin(), points.end(), [&](const Vec3& a, const Vec3& b) { return angle(a) < angle(b); });
    piece.push_back({std::move(points), normal});
}

// A box from its 8 corners (corner i has bit 0 = +x side, bit 1 = +y, bit 2 = +z): its 12 edges
// (each corner joins the corners that differ in one bit) and its 6 faces (the 4 corners that
// agree in one bit).
void AddBox(const Vec3 (&c)[8], Shape& out) {
    Vec3 inside{};
    for (const Vec3& corner : c) inside = Add(inside, corner);
    inside = {inside.x / 8.f, inside.y / 8.f, inside.z / 8.f};
    std::vector<Face> piece;
    for (int bit : {1, 2, 4}) {
        for (int side : {0, bit}) {
            std::vector<Vec3> face;
            for (int i = 0; i < 8; ++i) {
                if ((i & bit) == side) face.push_back(c[i]);
            }
            AddFace(std::move(face), inside, piece);
        }
    }
    out.pieces.push_back(std::move(piece));
    for (int i = 0; i < 8; ++i) {
        for (int bit : {1, 2, 4}) {
            if (!(i & bit)) out.edges.push_back({c[i], c[i | bit]});
        }
    }
}

// The box the engine keeps around the component (axis-aligned, world space).
void BoxEdges(const Vec3& origin, const Vec3& extent, Shape& out) {
    Vec3 c[8];
    for (int i = 0; i < 8; ++i) {
        c[i] = {origin.x + (i & 1 ? extent.x : -extent.x), origin.y + (i & 2 ? extent.y : -extent.y),
                origin.z + (i & 4 ? extent.z : -extent.z)};
    }
    AddBox(c, out);
}

// A box given in a mesh's own space: half sizes `half` around the origin of `boxToMesh` (which can
// also turn it), placed in the world by the component's `meshToWorld`.
void MeshBoxEdges(const float boxToMesh[16], const Vec3& half, const float meshToWorld[16], Shape& out) {
    Vec3 c[8];
    for (int i = 0; i < 8; ++i) {
        Vec3 corner{i & 1 ? half.x : -half.x, i & 2 ? half.y : -half.y, i & 4 ? half.z : -half.z};
        c[i] = Transform(meshToWorld, Transform(boxToMesh, corner));
    }
    AddBox(c, out);
}

// A hidden mesh's shape. Its collision is in the mesh's own coordinates; the component's
// LocalToWorld matrix scales, turns and moves it into the world (the wall in the intro is a 1 m
// cube stretched to 0.8 x 9.85 x 40 m). The shape is the boxes of the mesh's simple collision
// (StaticMesh.BodySetup -> AggGeom.BoxElems: each a matrix TM and full sizes X, Y, Z), which the
// player collides with when UseSimpleBoxCollision is on. Otherwise (per-triangle collision, or
// other simple shapes), the mesh's own bounding box: the right place, maybe a little too big.
bool MeshShape(uintptr_t component, uintptr_t mesh, Shape& out) {
    float meshToWorld[16], bounds[7];
    if (!mesh || !game::ReadMemory(component + kLocalToWorld, meshToWorld, sizeof(meshToWorld)) ||
        !game::ReadMemory(component + kBounds, bounds, sizeof(bounds))) {
        return false;
    }
    out.center = {bounds[0], bounds[1], bounds[2]};
    out.radius = bounds[6];
    uint32_t simpleBox = 0;
    uintptr_t body = 0, boxes = 0;
    int32_t boxCount = 0;
    if (game::ReadValue(mesh + kMeshSimpleBox, simpleBox) && (simpleBox & 1) && game::ReadValue(mesh + kMeshBodySetup, body) &&
        game::ReadValue(body + kBoxElems, boxes) && game::ReadValue(body + kBoxElems + 4, boxCount) && boxes &&
        boxCount > 0 && boxCount <= 64) {
        for (int32_t i = 0; i < boxCount; ++i) {
            float elem[19];  // TM (16 floats), then X, Y, Z
            if (!game::ReadMemory(boxes + uintptr_t(i) * kBoxElemSize, elem, sizeof(elem))) return false;
            MeshBoxEdges(elem, {elem[16] * 0.5f, elem[17] * 0.5f, elem[18] * 0.5f}, meshToWorld, out);
        }
        return true;
    }
    float meshBounds[7];  // origin, extent, radius, in mesh space
    if (!game::ReadMemory(mesh + kMeshBounds, meshBounds, sizeof(meshBounds)) || !(meshBounds[6] > 0.f)) return false;
    const float boxToMesh[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, meshBounds[0], meshBounds[1], meshBounds[2], 1};
    MeshBoxEdges(boxToMesh, {meshBounds[3], meshBounds[4], meshBounds[5]}, meshToWorld, out);
    return true;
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
        // The faces: triangles in one plane (same normal, same distance from the origin) make one.
        struct Plane {
            Vec3 normal{};
            float distance = 0.f;
            std::vector<int32_t> corners;
        };
        std::vector<Plane> planes;
        for (int32_t t = 0; t < indexCount; t += 3) {
            int32_t i[3] = {indices[t], indices[t + 1], indices[t + 2]};
            if (std::min({i[0], i[1], i[2]}) < 0 || std::max({i[0], i[1], i[2]}) >= vertexCount) return false;
            Vec3 normal = Normalized(Cross(Sub(vertices[i[1]], vertices[i[0]]), Sub(vertices[i[2]], vertices[i[0]])));
            float distance = Dot(normal, vertices[i[0]]);
            auto plane = std::find_if(planes.begin(), planes.end(), [&](const Plane& p) {
                return Dot(p.normal, normal) > 0.999f && std::fabs(p.distance - distance) < 1.0f;
            });
            if (plane == planes.end()) plane = planes.insert(planes.end(), Plane{normal, distance, {}});
            for (int32_t corner : i) {
                if (std::find(plane->corners.begin(), plane->corners.end(), corner) == plane->corners.end()) {
                    plane->corners.push_back(corner);
                }
            }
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
        Vec3 inside{};  // the average corner: inside a convex piece
        for (const Vec3& v : vertices) inside = Add(inside, v);
        inside = {inside.x / float(vertexCount), inside.y / float(vertexCount), inside.z / float(vertexCount)};
        std::vector<Face> piece;
        for (const Plane& plane : planes) {
            std::vector<Vec3> points;
            for (int32_t corner : plane.corners) points.push_back(vertices[size_t(corner)]);
            AddFace(std::move(points), inside, piece);
        }
        out.pieces.push_back(std::move(piece));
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
        out.pieces.clear();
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

// Static meshes that are hidden in game but still block: invisible walls made of meshes instead
// of volumes. Cooking merges most of a level's static meshes into a few
// StaticMeshCollectionActors, so they're components of those (Actor.AllComponents): one entry
// per component. Shapes already read (`known`) are kept, like the volumes'.
void AddCollisionMeshes(uintptr_t actor, const std::unordered_map<uintptr_t, size_t>& known, std::vector<Volume>& next) {
    uintptr_t data = 0;
    int32_t count = 0;
    if (!game::ReadValue(actor + kAllComponents, data) || !game::ReadValue(actor + kAllComponents + 4, count) || !data ||
        count <= 0 || count > 4096) {
        return;
    }
    std::vector<uintptr_t> components(static_cast<size_t>(count));
    if (!game::ReadMemory(data, components.data(), sizeof(uintptr_t) * components.size())) return;
    for (uintptr_t component : components) {
        uintptr_t cls = game::ObjectClass(component);
        uint32_t flags = 0, collision = 0;
        if (!cls || !IsA(cls, "StaticMeshComponent") || !game::ReadValue(component + kPrimitiveFlags, flags) ||
            !game::ReadValue(component + kPrimitiveCollision, collision) || !(flags & 0x4) || !(collision & 0x40)) {
            continue;  // not a mesh, shown, or doesn't block
        }
        if (auto found = known.find(component); found != known.end() && g_volumes[found->second].cls == cls) {
            next.push_back(std::move(g_volumes[found->second]));
            continue;
        }
        Volume v;
        v.actor = component;
        v.cls = cls;
        v.kind = Kind::CollisionMesh;
        uintptr_t mesh = 0;
        game::ReadValue(component + kStaticMesh, mesh);
        v.name = game::ObjectName(mesh);  // e.g. "Collision_model"
        if (!MeshShape(component, mesh, v.shape)) continue;
        next.push_back(std::move(v));
    }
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
        if (IsA(cls, "StaticMeshActorBase")) AddCollisionMeshes(actor, known, next);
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
    FindSpeakers(next);
    g_volumes = std::move(next);
}

ImU32 ColorOf(Kind kind, uint32_t volumeFlags) {
    switch (kind) {
        case Kind::Trigger: return IM_COL32(255, 140, 40, 255);
        case Kind::Blocking: return IM_COL32(190, 190, 205, 255);
        case Kind::CollisionMesh: return IM_COL32(140, 225, 235, 255);
        case Kind::Streaming: return IM_COL32(90, 220, 110, 255);
        case Kind::Water: return IM_COL32(70, 150, 255, 255);
        case Kind::Physics: return (volumeFlags & 0x2) ? IM_COL32(255, 70, 70, 255) : IM_COL32(70, 150, 255, 255);
        default: return IM_COL32(255, 220, 60, 255);  // trigger volumes
    }
}

// Draws a shape as a see-through solid: its faces filled, darker the more they face away from a
// light above, so the block reads as a block. Of each convex piece only the faces turned toward
// the camera are drawn, so every spot is covered once. From inside a piece none are turned
// toward it, and all of its faces are drawn (they're all around you).
void DrawSolid(ImDrawList* draw, const world::Camera& cam, const Shape& s, ImU32 color) {
    static const Vec3 kLight = Normalized({0.35f, 0.25f, 0.9f});
    auto facesCamera = [&](const Face& f) { return Dot(f.normal, Sub(cam.location, f.points[0])) > 0.f; };
    float alpha = float((color >> IM_COL32_A_SHIFT) & 0xFF) * (90.f / 255.f);  // 90 at full, less when faint
    for (const std::vector<Face>& piece : s.pieces) {
        bool outside = std::any_of(piece.begin(), piece.end(), facesCamera);
        for (const Face& f : piece) {
            if (outside && !facesCamera(f)) continue;
            float shade = 0.55f + 0.45f * std::max(0.f, Dot(f.normal, kLight));
            auto channel = [&](int shift) { return ImU32(float((color >> shift) & 0xFF) * shade) << shift; };
            ImU32 faceColor = channel(IM_COL32_R_SHIFT) | channel(IM_COL32_G_SHIFT) | channel(IM_COL32_B_SHIFT) |
                              (ImU32(alpha) << IM_COL32_A_SHIFT);
            world::Polygon(draw, cam, f.points.data(), f.points.size(), faceColor);
        }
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
        if (v.kind == Kind::CollisionMesh) {
            // A component: its own flags, and its actor's bCollideActors (both must be on to collide).
            uint32_t flags = 0, collision = 0;
            uintptr_t owner = 0;
            if (!game::ReadValue(v.actor + kPrimitiveFlags, flags) || !(flags & 0x4)) continue;  // shown now: a visible mesh
            game::ReadValue(v.actor + kPrimitiveCollision, collision);
            flags2 = 0;
            if (game::ReadValue(v.actor + kComponentOwner, owner)) game::ReadValue(owner + kActorFlags2, flags2);
            active = (collision & 0x10) && (flags2 & 0x10000000);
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
        } else if (v.kind == Kind::Blocking || v.kind == Kind::CollisionMesh) {
            DrawSolid(draw, cam, v.shape, color);  // invisible walls: solid blocks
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
