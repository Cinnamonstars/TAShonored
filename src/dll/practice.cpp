#include "practice.h"

#include <mutex>

#include "game.h"
#include "log.h"
#include "overlay.h"
#include "trail.h"

namespace tas::practice {
namespace {
std::mutex g_lock;  // the panel reads the saved state from the render thread
game::SavedState g_saved;
}  // namespace

void SavePosition() {
    game::SavedState state;
    if (!game::CaptureState(state)) {
        overlay::Toast("Can't save position: no player right now");
        return;
    }
    {
        std::lock_guard lock(g_lock);
        g_saved = state;
    }
    // A new practice spot: start fresh, without a ghost from somewhere else in this map.
    trail::StartFresh();
    LOG("Position saved in %s at %.1f %.1f %.1f", state.levelName.c_str(), state.location.x, state.location.y,
        state.location.z);
    overlay::Toast("Position saved");
}

void LoadPosition() {
    game::SavedState state;
    {
        std::lock_guard lock(g_lock);
        state = g_saved;
    }
    std::string error;
    if (!game::RestoreState(state, error)) {
        overlay::Toast(("Can't load position: " + error).c_str());
        return;
    }
    trail::NewAttempt();
    overlay::Toast("Position loaded");
}

bool HasSaved() {
    std::lock_guard lock(g_lock);
    return g_saved.valid;
}

std::string SavedLevel() {
    std::lock_guard lock(g_lock);
    return g_saved.levelName;
}

}  // namespace tas::practice
