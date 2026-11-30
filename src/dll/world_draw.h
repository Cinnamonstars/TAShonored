#pragma once

#include <imgui.h>

#include "game.h"

// Drawing things that live in the 3D world (trails, markers) on top of the 2D overlay.
//
// To place a world point on screen we need the camera: where it is, which way it
// looks, and its field of view. We express the point in camera coordinates
// (how far in front, how far right, how far up) and divide by the distance in
// front, which is what makes far things smaller ("perspective divide").
namespace tas::world {

struct Camera {
    bool valid = false;
    game::Vec3 location{};
    game::Vec3 forward{}, right{}, up{};  // Unreal: X forward, Y right, Z up
    float scale = 1.f;                    // pixels per unit at distance 1
    ImVec2 center{};
};

Camera MakeCamera(const game::View& view, ImVec2 displaySize);

// Returns false if the point is behind the camera.
bool Project(const Camera& cam, const game::Vec3& point, ImVec2& out);

// Draws a 3D line, cut where it passes behind the camera.
void Line(ImDrawList* draw, const Camera& cam, const game::Vec3& a, const game::Vec3& b, ImU32 color,
          float thickness);

// A filled flat 3D polygon (convex, corners in order around it), cut where it passes behind the
// camera. There's no depth test: it's drawn over everything, so give it a see-through color.
void Polygon(ImDrawList* draw, const Camera& cam, const game::Vec3* points, size_t count, ImU32 color);

// A 3D line from `from` to `to` with a filled head at `to`. The head is `headLength` world
// units long (it shrinks with distance, like everything else in the world).
void Arrow(ImDrawList* draw, const Camera& cam, const game::Vec3& from, const game::Vec3& to, ImU32 color,
           float thickness, float headLength);

// A circle lying flat on the ground (e.g. at the blink target), drawn as a projected polygon.
void GroundCircle(ImDrawList* draw, const Camera& cam, const game::Vec3& center, float radius, ImU32 color,
                  float thickness);

}  // namespace tas::world
