#pragma once

// Blindness toggle: lets you see through fade-to-black (Blind Weepers, Boyle Blind Warp
// practice). Based on the community Cheat Engine table, with one difference:
//
// The game's fade code reads Camera.FadeAmount, turns it into the opacity of a black
// overlay, and *when the fade reaches 100%* also sets a flag on the world object
// (World+0x184, after two timer checks). The CE table scales FadeAmount itself by
// 0.75, so the fade never reaches 100% and that flag is never set. What the flag does
// is still unknown, so practicing with the CE table may not match a real run.
//
// We patch a few instructions later instead: the game's logic runs untouched, and we
// only cap the opacity that's about to be drawn (MaxDarkness in settings.ini).
namespace tas::noblind {
bool Install();      // 1.2 only; checks the game code is what we expect before patching
void Toggle();
bool Available();
bool Enabled();
float MaxDarkness();
void SetMaxDarkness(float darkness);  // 0..1, applies at once and is saved
}  // namespace tas::noblind
