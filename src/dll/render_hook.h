#pragma once

// Hooks Direct3D 9 so we can draw our overlay on top of every game frame.
namespace tas::render {
bool Install();     // find IDirect3DDevice9::Present/Reset and hook them
void WaitIdle();    // after hooks are disabled: wait until no game thread is inside our hooks
}  // namespace tas::render
