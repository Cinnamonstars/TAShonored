#include "triggers.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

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
constexpr float kUnitsPerMetre = 100.0f;
constexpr float kLabelDistance = 20.0f * kUnitsPerMetre;

enum class Kind : uint8_t { Other, TriggerVolume, DynamicTriggerVolume, Trigger, Blocking, Physics, Water, Streaming };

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
    if (pawn != g_scannedPawn) g_volumes.clear();  // a load: every actor is new
    if (!game::LevelActors(g_actors)) return;
    // Shapes already read are kept; volumes of streaming levels that went away are dropped.
    std::unordered_map<uintptr_t, size_t> known;
    for (size_t i = 0; i < g_volumes.size(); ++i) known[g_volumes[i].actor] = i;
    std::vector<Volume> next;
    for (uintptr_t actor : g_actors) {
        uintptr_t cls = game::ObjectClass(actor);
        Kind kind = cls ? KindOf(cls) : Kind::Other;
        if (kind == Kind::Other) continue;
        if (auto found = known.find(actor); found != known.end() && g_volumes[found->second].cls == cls) {
            next.push_back(std::move(g_volumes[found->second]));
            continue;
        }
        Volume v;
        v.actor = actor;
        v.cls = cls;
        v.kind = kind;
        v.name = game::ObjectName(actor);
        if (BuildShape(v, v.shape)) next.push_back(std::move(v));
    }
    if (pawn != g_scannedPawn) LOG("Triggers: %zu volumes and triggers", next.size());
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
        Vec3 d = Sub(v.shape.center, viewer);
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
        ImU32 color = ColorOf(v.kind, volumeFlags);
        if (!active) color = (color & ~IM_COL32_A_MASK) | (ImU32(70) << IM_COL32_A_SHIFT);  // switched off: faint
        if (v.shape.cylinder) {
            DrawCylinder(draw, cam, v.shape, color);
        } else {
            for (const auto& [a, b] : v.shape.edges) world::Line(draw, cam, a, b, color, 1.5f);
        }
        ImVec2 screen;
        if (distance < kLabelDistance && world::Project(cam, v.shape.center, screen)) {
            std::string label = active ? v.name : v.name + " (off)";
            draw->AddText(ImVec2(screen.x + 1.0f, screen.y + 1.0f), IM_COL32(0, 0, 0, 200), label.c_str());
            draw->AddText(screen, color, label.c_str());
        }
    }
}

void Clear() {
    g_volumes.clear();
    g_scannedPawn = 0;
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
