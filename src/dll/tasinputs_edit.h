#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// The input editor's model of a .tasinputs file (devlog section 18): the file's lines grouped by
// frame, plus a "piano roll" view of it (which keys are held on which frame, how far the mouse
// moved). Editing the view rewrites the file's events so they stay what the game would really
// have received:
// - a key press is a Pressed event (plus the typed character for letters, digits and space), a
//   release a Released event, and a held mouse button gets a Repeat every frame;
// - the game's direct keyboard reads ("keys" lines, GetKeyState answers) show the key held, and
//   their toggle bit flips on every press.
// Frames that weren't touched keep their text exactly, so an unedited file is written back
// byte for byte. No game access: tools/tasinputs_check tests this against real recordings.
namespace tas::tasedit {

// One input event, as in the file: "K W Pressed", "A MouseX -1 0.00400000019", "C 77".
struct Token {
    std::string text;
    char kind = '?';    // 'K' key, 'A' axis, 'C' typed character
    std::string name;   // the key or axis ("" for C)
    int event = -1;     // K: 0 Pressed, 1 Released, 2 Repeat, 3 DoubleClick
    bool plain = false; // no controller number or gamepad flag: the keyboard and mouse
};
Token ParseToken(const std::string& text);

// A frame's lines. The optional strings are a line's text after "<word> <frame>" (e.g. " 250"
// for "fps 12 250"); an empty optional means the file has no such line on this frame.
struct Frame {
    // `load`: a loading screen comes before this frame (a recording through several maps).
    std::optional<std::string> load, fps, check, keys, cursor;
    std::vector<Token> events;
    std::vector<std::string> extra;  // lines this file doesn't know, kept after the frame's lines
};

struct Doc {
    std::wstring path;                 // where it was read from
    std::vector<std::string> header;   // the lines before the first frame
    std::vector<std::string> trailer;  // "end=" and what follows it
    std::vector<Frame> frames;
    bool crlf = true;                  // the line ending the file uses
    int32_t firstEdited = -1;          // the first frame an edit touched (-1 = none)
    std::string sourceName;            // the file name it was read from (for the edit= line)

    // The piano roll, rebuilt after every change (Rebuild):
    std::vector<std::string> columns;        // keys shown: those pressed in the file, plus added ones
    std::vector<std::vector<uint8_t>> held;  // [column][frame]: held after that frame's events
    std::vector<float> fpsAt;                // [frame]
    std::vector<double> timeAt;              // [frame]: game seconds at the frame's start
};

bool Load(const std::wstring& path, Doc& doc, std::string& error);
std::string Serialize(const Doc& doc);  // the file's text: unedited, the same bytes as read
bool Save(const std::wstring& path, const Doc& doc, std::string& error);
void Rebuild(Doc& doc);  // the piano roll from the frames (Load and the edits call it)

bool IsMouseButton(const std::string& key);
std::string NameOf(const std::wstring& path);  // the file name part of a path (our names are ASCII)
// Was the column's key held before `frame`'s events (by `held`, a column of Doc::held or an edit
// of it)? The frame before says, except on frame 0 and after a loading screen: there the key's
// first event says (a Released or Repeat means it was already down), or else the key reads.
bool HeldBefore(const Doc& doc, size_t column, const std::vector<uint8_t>& held, uint32_t frame);
int AddColumn(Doc& doc, const std::string& key);  // its index (an existing column's, if it's there)

// Edits. Frames are clamped to the file; `from` <= `to`.
void SetHeld(Doc& doc, int column, uint32_t from, uint32_t to, bool held);
// The mouse's movement on a frame ("MouseX" or "MouseY"); 0 if it didn't move.
float MouseAxis(const Doc& doc, uint32_t frame, const char* axis);
void SetMouseAxis(Doc& doc, uint32_t frame, const char* axis, float value);  // 0 removes it
void InsertFrames(Doc& doc, uint32_t at, uint32_t count);  // before `at`; they continue frame at-1
// False (and nothing deleted) if a loading screen is among them: the frames before and after one
// are in different maps.
bool DeleteFrames(Doc& doc, uint32_t at, uint32_t count);
// The map a loading screen before this frame leads to ("" if there's none before it).
std::string LoadsInto(const Doc& doc, uint32_t frame);

// The events on a frame that aren't a column's or the mouse axes' (the wheel, gamepad, typed
// characters of keys without a column...): how many, and their text joined with " | ".
int OtherEvents(const Doc& doc, uint32_t frame, std::string* text);

// For the check tool: how well the "keys" lines agree with the events.
struct KeyReadCheck {
    uint32_t heldMismatches = 0;  // frames where a column's held bit and its events disagree
    // Frames where a toggle bit changed without a press, or a press didn't change it. Expected
    // once per key at a take over (the reads switch from the replay's answers to your keyboard).
    uint32_t toggleJumps = 0;
    std::string report;           // the first few of each
};
KeyReadCheck CheckKeyReads(const Doc& doc);

}  // namespace tas::tasedit
