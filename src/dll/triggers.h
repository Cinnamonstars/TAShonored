#pragma once

#include <imgui.h>

#include "game.h"
#include "world_draw.h"

// Draws the level's invisible gameplay shapes as wireframes: trigger volumes and triggers (what
// scripted events, cutscenes and map changes hang on), and optionally blocking volumes (invisible
// walls), pain and water volumes, and level streaming volumes: where a trigger really starts,
// where the invisible walls are.
//
// A volume is drawn with its real collision shape (BrushComponent.BrushAggGeom: convex hulls,
// transformed by the component's LocalToWorld), a trigger as its cylinder. Shapes are read once
// per actor; the list is refreshed every two seconds, as streaming levels come and go.
// Disabled ones (no collision, or switched off) are drawn faint. Devlog section 14.
//
// Invisible walls can also be static meshes that are hidden in game but still block (devlog
// section 23). Those are drawn as their collision boxes, in their own category. Both kinds of
// invisible wall are drawn as see-through solid blocks rather than wireframes (devlog section 24).
//
// Triggers whose Kismet events lead to a map change are magenta and labeled with the map, and so
// are interactables (doors, boats) whose "used" event does, as a ring (kismet.h, devlog section 16).
namespace tas::triggers {

enum class Category { Triggers, Blocking, HiddenMeshes, PainWater, Streaming, Count };
const char* CategoryName(Category c);

void LoadSettings();  // once at startup: [Triggers] in settings.ini

void Draw(ImDrawList* draw, const world::Camera& cam, const game::Vec3& viewer);  // render thread
void Clear();  // no player: forget everything

bool Visible();
void Toggle();  // saved; any thread
bool CategoryOn(Category c);
void SetCategory(Category c, bool on);
float Distance();  // metres
void SetDistance(float metres);

}  // namespace tas::triggers
