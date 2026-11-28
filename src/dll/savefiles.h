#pragma once
#include <cstdint>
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

// The save slots: the number the game's Dis_Load / Dis_Save commands take (measured, devlog
// section 12): 2-10 mission starts (DisMission0-8.sav), 11-12 autosaves, 13 the quicksave,
// 14 and up the manual saves (Dishonored0.sav ...).
std::string SlotFile(int slot);   // "DisMission1.sav"; "" for a slot without a file
// The folder the saves are in: Steam\userdata\<account>\205100\remote (the newest one if several
// accounts played). "" if not found. Any thread.
std::wstring Folder();
// Reads a slot's save file as it is now. TAShonored's own reads don't count as the game's.
bool ReadSlot(int slot, std::vector<uint8_t>& bytes);
uint64_t Hash(const std::vector<uint8_t>& bytes);  // FNV-1a, 64 bits: "is it the same save?"

}  // namespace tas::savefiles
