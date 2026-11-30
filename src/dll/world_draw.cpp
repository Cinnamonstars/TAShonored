#include "world_draw.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <vector>

namespace tas::world {
namespace {

using game::Vec3;

constexpr float kPi = 3.14159265358979f;
constexpr float kNearPlane = 5.0f;  // ignore anything closer than 5 units in front of the camera

Vec3 Add(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 Sub(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 Scale(const Vec3& a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
// The cross product is perpendicular to both inputs (zero if they point the same way).
Vec3 Cross(const Vec3& a, const Vec3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
Vec3 Lerp(const Vec3& a, const Vec3& b, float t) {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
}
float UnrealToRadians(int32_t units) { return float(units) * (2.0f * kPi / 65536.0f); }

ImVec2 ToScreen(const Camera& cam, float depth, float right, float up) {
    return ImVec2(cam.center.x + right * cam.scale / depth, cam.center.y - up * cam.scale / depth);
}

}  // namespace

Camera MakeCamera(const game::View& view, ImVec2 displaySize) {
    Camera cam;
    if (!view.valid) return cam;
    // Same axes as Unreal's FRotationMatrix.
    float sp = std::sin(UnrealToRadians(view.rotation.pitch)), cp = std::cos(UnrealToRadians(view.rotation.pitch));
    float sy = std::sin(UnrealToRadians(view.rotation.yaw)), cy = std::cos(UnrealToRadians(view.rotation.yaw));
    float sr = std::sin(UnrealToRadians(view.rotation.roll)), cr = std::cos(UnrealToRadians(view.rotation.roll));
    cam.forward = {cp * cy, cp * sy, sp};
    cam.right = {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp};
    cam.up = {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
    cam.location = view.location;
    cam.center = ImVec2(displaySize.x * 0.5f, displaySize.y * 0.5f);
    // Unreal's FOV is horizontal: half the screen width covers tan(fov/2) at distance 1.
    cam.scale = (displaySize.x * 0.5f) / std::tan(view.fov * 0.5f * kPi / 180.0f);
    cam.valid = true;
    return cam;
}

bool Project(const Camera& cam, const Vec3& point, ImVec2& out) {
    if (!cam.valid) return false;
    Vec3 d = Sub(point, cam.location);
    float depth = Dot(d, cam.forward);
    if (depth < kNearPlane) return false;
    out = ToScreen(cam, depth, Dot(d, cam.right), Dot(d, cam.up));
    return true;
}

void Line(ImDrawList* draw, const Camera& cam, const Vec3& a, const Vec3& b, ImU32 color, float thickness) {
    if (!cam.valid) return;
    Vec3 da = Sub(a, cam.location), db = Sub(b, cam.location);
    float depthA = Dot(da, cam.forward), depthB = Dot(db, cam.forward);
    if (depthA < kNearPlane && depthB < kNearPlane) return;  // fully behind
    // If one end is behind the camera, move it along the line to the near plane.
    Vec3 pa = a, pb = b;
    if (depthA < kNearPlane) pa = Lerp(a, b, (kNearPlane - depthA) / (depthB - depthA));
    if (depthB < kNearPlane) pb = Lerp(b, a, (kNearPlane - depthB) / (depthA - depthB));
    ImVec2 sa, sb;
    if (Project(cam, pa, sa) && Project(cam, pb, sb)) draw->AddLine(sa, sb, color, thickness);
}

void Polygon(ImDrawList* draw, const Camera& cam, const Vec3* points, size_t count, ImU32 color) {
    if (!cam.valid || count < 3) return;
    // Cut off the part behind the near plane (Sutherland-Hodgman clipping, with one plane): walk
    // the edges, keep each corner in front of it, and add a corner where an edge crosses it.
    // Corners are projected straight away (one exactly on the plane would fail Project's check).
    auto toScreen = [&](const Vec3& p, float depth) {
        Vec3 d = Sub(p, cam.location);
        return ToScreen(cam, depth, Dot(d, cam.right), Dot(d, cam.up));
    };
    std::vector<ImVec2> screen;
    for (size_t i = 0; i < count; ++i) {
        const Vec3& a = points[i];
        const Vec3& b = points[(i + 1) % count];
        float depthA = Dot(Sub(a, cam.location), cam.forward), depthB = Dot(Sub(b, cam.location), cam.forward);
        if (depthA >= kNearPlane) screen.push_back(toScreen(a, depthA));
        if ((depthA >= kNearPlane) != (depthB >= kNearPlane)) {
            screen.push_back(toScreen(Lerp(a, b, (kNearPlane - depthA) / (depthB - depthA)), kNearPlane));
        }
    }
    if (screen.size() < 3) return;
    // ImGui's anti-aliased fill wants the corners in clockwise screen order (as in Arrow): a
    // positive signed area (the shoelace formula).
    float area = 0.0f;
    for (size_t i = 0; i < screen.size(); ++i) {
        const ImVec2& a = screen[i];
        const ImVec2& b = screen[(i + 1) % screen.size()];
        area += a.x * b.y - b.x * a.y;
    }
    if (area < 0.0f) std::reverse(screen.begin(), screen.end());
    draw->AddConvexPolyFilled(screen.data(), int(screen.size()), color);
}

void Arrow(ImDrawList* draw, const Camera& cam, const Vec3& from, const Vec3& to, ImU32 color, float thickness,
           float headLength) {
    if (!cam.valid) return;
    Vec3 d = Sub(to, from);
    float length = std::sqrt(Dot(d, d));
    if (length < 1.0f) return;
    Vec3 dir = Scale(d, 1.0f / length);
    float head = std::fmin(headLength, length * 0.4f);  // short arrows get a smaller head
    Vec3 base = Sub(to, Scale(dir, head));                // where the head meets the shaft
    Line(draw, cam, from, base, color, thickness);

    // The head is a flat triangle turned toward the camera, so it reads from any angle: its
    // two back corners go sideways, perpendicular to the arrow and to the line of sight.
    Vec3 side = Cross(dir, Sub(cam.location, to));
    float sideLength = std::sqrt(Dot(side, side));
    if (sideLength < 1e-3f) return;  // looking straight along the arrow: the head has no width
    side = Scale(side, head * 0.5f / sideLength);
    ImVec2 tip, left, right;
    if (!Project(cam, to, tip) || !Project(cam, Add(base, side), left) || !Project(cam, Sub(base, side), right)) {
        return;
    }
    // ImGui's anti-aliased fill wants the corners in clockwise screen order (y points down).
    float turn = (left.x - tip.x) * (right.y - tip.y) - (left.y - tip.y) * (right.x - tip.x);
    if (turn < 0.0f) std::swap(left, right);
    draw->AddTriangleFilled(tip, left, right, color);
}

void GroundCircle(ImDrawList* draw, const Camera& cam, const Vec3& center, float radius, ImU32 color,
                  float thickness) {
    constexpr int kSegments = 24;
    // The polygon's corners on a circle of radius 1, worked out once (cos and sin aren't free,
    // and many rings are drawn every frame).
    struct Corner {
        float x, y;
    };
    static const auto kCorners = [] {
        std::array<Corner, kSegments + 1> corners{};
        for (int i = 0; i <= kSegments; ++i) {
            float angle = 2.0f * kPi * float(i) / float(kSegments);
            corners[size_t(i)] = {std::cos(angle), std::sin(angle)};
        }
        return corners;
    }();
    Vec3 previous{center.x + radius, center.y, center.z};
    for (int i = 1; i <= kSegments; ++i) {
        Vec3 next{center.x + radius * kCorners[size_t(i)].x, center.y + radius * kCorners[size_t(i)].y, center.z};
        Line(draw, cam, previous, next, color, thickness);
        previous = next;
    }
}

}  // namespace tas::world
