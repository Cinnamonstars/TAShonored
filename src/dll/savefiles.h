#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Watches the game's save files being written and read, so the trail can tell a
// *reset* (loading a save from before the attempt) from a save/load that's part of
// the run (quicksave/quickload tricks, autosave loads).
//
// Dishonored keeps its saves in Steam Cloud's folder (DisQuickSave.sav,
// DisAutoSave0.sav, DisMission3.sav, ...). We hook CreateFileW/CreateFileA, the Windows
// functions every file open goes through, and note any "Dis*.sav" file (OPTIONS.sav
// excluded). Measured: the game's own reads never come through there, because the game
// goes through Steam's cloud storage interface and Steam opens the file (devlog section 21).
// So the Steam calls are hooked too: the game's save reads and writes go to the log and to
// the trail (TakeEvents), and a replay can hand the game a recording's own copy of its save (Serve).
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
// Reads a slot's save as the game would get it now: the served bytes while that slot is
// served, else its file. TAShonored's own reads don't count as the game's.
bool ReadSlot(int slot, std::vector<uint8_t>& bytes);
uint64_t Hash(const std::vector<uint8_t>& bytes);  // FNV-1a, 64 bits: "is it the same save?"
// Read or write a whole file as TAShonored, e.g. the save copies next to recordings: like ReadSlot,
// the CreateFile hooks don't take them for the game's own save reads and writes.
bool ReadOwnFile(const std::wstring& path, std::vector<uint8_t>& bytes);
bool WriteOwnFile(const std::wstring& path, const std::vector<uint8_t>& bytes);

// Until StopServing, the game's reads of this slot's save get these bytes instead of its file.
// The file itself and Steam Cloud are never touched. A replay uses it to load the copy of the save
// that's kept next to a recording, when the slot holds another save now. False if the Steam hooks
// aren't installed (then nothing is served). Any thread.
bool Serve(int slot, std::vector<uint8_t> bytes, const std::string& from);
void StopServing(const char* why);  // logs it if a slot was being served
int ServedSlot();                   // -1 if none

// Was this slot's save the last one the game read through Steam, at most `seconds` ago (real
// time)? A save load reads its file just before the loading screen; a map transition reads none.
// (The main menu's Load list reads every save, so only the last read counts.) Any thread.
bool GameReadSlot(int slot, double seconds);

}  // namespace tas::savefiles
