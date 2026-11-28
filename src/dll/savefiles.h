#pragma once
#include <string>
#include <vector>

// Watches the game's save files being written and read, so the trail can tell a
// *reset* (loading a save from before the attempt) from a save/load that's part of
// the run (quicksave/quickload tricks, autosave loads).
//
// Dishonored keeps its saves in Steam Cloud's folder (DisQuickSave.sav,
// DisAutoSave0.sav, DisMission3.sav, ...), and the file access happens inside the game
// process. So we hook CreateFileW/CreateFileA, the Windows functions every file open
// goes through, and note any "Dis*.sav" file (OPTIONS.sav excluded).
namespace tas::savefiles {

bool Install();

struct Event {
    std::string file;  // e.g. "DisQuickSave.sav"
    bool write;        // opened for writing (a save) or reading (a load)
};
// Hands over the events since the last call (render thread, once per frame).
void TakeEvents(std::vector<Event>& out);

}  // namespace tas::savefiles
