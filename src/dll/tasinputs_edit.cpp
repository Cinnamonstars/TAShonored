#include "tasinputs_edit.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <unordered_map>

#include "keynames.h"

namespace tas::tasedit {
namespace {

const char* const kEventNames[] = {"Pressed", "Released", "Repeat", "DoubleClick"};
// What GetKeyState answers for a held key: the high bits. Bit 0 is the toggle, which flips on
// every press (for Caps Lock it's the light, but Windows keeps it for every key).
constexpr uint16_t kHeldBits = 0xFF80;
constexpr uint32_t kMaxFrames = 2000000;  // the same limit as replay.cpp's reader

// A "keys" line: virtual key -> GetKeyState answer. A std::map keeps them in key order, the
// order the recorder writes them in.
using KeySet = std::map<int, uint16_t>;

bool StartsWith(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

bool SameText(const std::string& a, const char* b) {
    size_t i = 0;
    for (; i < a.size() && b[i]; ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    }
    return i == a.size() && !b[i];
}

std::vector<std::string> SplitSpaces(const std::string& s) {
    std::vector<std::string> parts;
    for (size_t i = 0; i < s.size();) {
        while (i < s.size() && s[i] == ' ') ++i;
        size_t j = i;
        while (j < s.size() && s[j] != ' ') ++j;
        if (j > i) parts.push_back(s.substr(i, j - i));
        i = j;
    }
    return parts;
}

std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(' ');
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(' ') - a + 1);
}

KeySet ParseKeys(const std::string& rest) {
    KeySet set;
    for (const std::string& pair : SplitSpaces(rest)) {
        char* end = nullptr;
        int vk = int(std::strtoul(pair.c_str(), &end, 16));
        if (*end != ':') continue;
        set[vk] = uint16_t(std::strtoul(end + 1, nullptr, 16));
    }
    return set;
}

std::string FormatKeys(const KeySet& set) {
    std::string text;
    char pair[16];
    for (const auto& [vk, state] : set) {
        snprintf(pair, sizeof(pair), " %02X:%04X", unsigned(vk), unsigned(state));
        text += pair;
    }
    return text;
}

uint16_t StateOf(const KeySet& set, int vk) {
    auto found = set.find(vk);
    return found == set.end() ? 0 : found->second;
}

// The game's key reads on a frame: the last "keys" line at or before it.
KeySet KeysAt(const Doc& doc, uint32_t frame) {
    for (int64_t f = std::min<int64_t>(frame, int64_t(doc.frames.size()) - 1); f >= 0; --f) {
        if (doc.frames[size_t(f)].keys) return ParseKeys(*doc.frames[size_t(f)].keys);
    }
    return {};
}

bool IsOwn(const Token& t, const std::string& key) { return t.kind == 'K' && t.plain && t.name == key; }

// The frames a key's state can't be followed into from the frame before: frame 0, and the first
// frame after each loading screen, whose own input isn't recorded (devlog section 19).
bool StartsStretch(const Doc& doc, uint32_t f) { return f == 0 || (f < doc.frames.size() && doc.frames[f].load); }

// Whether a key was already down when such a frame started: pressed before the recording, or
// during the loading screen (the key that got past it, say). Its first event up to the next
// loading screen tells: a Released or a Repeat means it was down. With no events, the key reads.
bool StartHeld(const Doc& doc, size_t column, uint32_t start) {
    const std::string& key = doc.columns[column];
    for (uint32_t f = start; f < doc.frames.size(); ++f) {
        if (f > start && doc.frames[f].load) break;
        for (const Token& t : doc.frames[f].events) {
            if (IsOwn(t, key) && t.event >= 0 && t.event <= 2) return t.event != 0;
        }
    }
    int vk = keynames::VirtualKeyOf(key);
    return vk && (StateOf(KeysAt(doc, start), vk) & 0x8000) != 0;
}
bool IsAxis(const Token& t, const char* axis) { return t.kind == 'A' && t.plain && t.name == axis; }
bool IsWheel(const std::string& key) { return key == "MouseScrollUp" || key == "MouseScrollDown"; }
bool IsButtonRepeat(const Token& t) { return t.kind == 'K' && t.plain && t.event == 2 && IsMouseButton(t.name); }

void MarkEdited(Doc& doc, uint32_t frame) {
    doc.firstEdited = doc.firstEdited < 0 ? int32_t(frame) : std::min(doc.firstEdited, int32_t(frame));
}

// The character Windows types for a press (the game gets it as an InputChar right after the
// key): letters (capitals with Shift, or without it while Caps Lock is on), digits, space, Enter,
// Escape, Tab, BackSpace. Shifted digits give symbols that depend on the keyboard layout, so those
// get none. -1 = none.
int TypedCharacter(const std::string& key, bool shift, bool capsLock) {
    if (key.size() == 1 && key[0] >= 'A' && key[0] <= 'Z') return shift != capsLock ? key[0] : key[0] - 'A' + 'a';
    int vk = keynames::VirtualKeyOf(key);
    if (vk >= '0' && vk <= '9') return shift ? -1 : vk;
    if (key == "SpaceBar") return 0x20;
    if (key == "Enter") return 0x0D;
    if (key == "Escape") return 0x1B;
    if (key == "Tab") return 0x09;
    if (key == "BackSpace") return 0x08;
    return -1;
}

bool ShiftHeld(const Doc& doc, uint32_t frame) {
    KeySet keys = KeysAt(doc, frame);
    return (StateOf(keys, 0xA0) | StateOf(keys, 0xA1)) & 0x8000;  // VK_LSHIFT, VK_RSHIFT
}

// Caps Lock is on: its toggle bit (measured: a recording with it on types "a" for Shift+A).
bool CapsLockOn(const Doc& doc, uint32_t frame) { return StateOf(KeysAt(doc, frame), 0x14) & 1; }  // VK_CAPITAL

// Rewrites one frame's events for `column` so they match `desired` (held after each frame):
// a Pressed where it starts, a Released where it ends, a Repeat on every held frame of a mouse
// button. The column's other events (and their typed characters) are taken out first. New
// events go where the old ones were, or where the game puts them: key messages first, mouse
// button repeats last (after the mouse movement).
void RegenerateFrame(Doc& doc, int column, const std::vector<uint8_t>& desired, uint32_t f) {
    const std::string& key = doc.columns[size_t(column)];
    bool mouse = IsMouseButton(key);
    bool before = HeldBefore(doc, size_t(column), desired, f);
    bool now = desired[f] != 0;
    std::vector<Token>& events = doc.frames[f].events;
    std::vector<Token> kept;
    int pressAt = -1, repeatAt = -1;
    bool dropCharacter = false;
    for (Token& t : events) {
        bool dropThis = dropCharacter;
        dropCharacter = false;
        if (IsOwn(t, key) && (t.event == 0 || t.event == 1)) {
            if (pressAt < 0) pressAt = int(kept.size());
            dropCharacter = t.event == 0;
            continue;
        }
        // Keyboard auto-repeats stay while the key stays held; mouse button repeats are redone.
        if (IsOwn(t, key) && t.event == 2 && (mouse || !now)) {
            if (repeatAt < 0) repeatAt = int(kept.size());
            dropCharacter = true;
            continue;
        }
        if (dropThis && t.kind == 'C') continue;  // the character the removed press typed
        kept.push_back(std::move(t));
    }
    std::vector<Token> messages, polled;
    if (now && !before) {
        messages.push_back(ParseToken("K " + key + " Pressed"));
        int character = TypedCharacter(key, ShiftHeld(doc, f), CapsLockOn(doc, f));
        if (character >= 0) {
            char text[16];
            snprintf(text, sizeof(text), "C %X", unsigned(character));
            messages.push_back(ParseToken(text));
        }
    } else if (!now && before) {
        messages.push_back(ParseToken("K " + key + " Released"));
    }
    if (now && mouse) polled.push_back(ParseToken("K " + key + " Repeat"));
    // The repeat first, then the messages at an index before it: messages end up first.
    kept.insert(kept.begin() + (repeatAt >= 0 ? repeatAt : int(kept.size())), polled.begin(), polled.end());
    kept.insert(kept.begin() + (pressAt >= 0 ? pressAt : 0), messages.begin(), messages.end());
    events = std::move(kept);
}

// What the file's key reads were recorded with, for frames >= from of the edited file: the key's
// held state and its presses (1 where it goes from up to down), per frame.
struct FileKey {
    std::vector<uint8_t> held, presses;
};

FileKey FileKeyOf(const Doc& doc, size_t column, const std::vector<uint8_t>& held, uint32_t from) {
    FileKey file;
    for (uint32_t f = from; f < held.size(); ++f) {
        file.held.push_back(held[f]);
        file.presses.push_back(held[f] && !HeldBefore(doc, column, held, f));
    }
    return file;
}

// Rewrites the column's key in the "keys" lines from `from` to the end, changing only what the
// edit changed: the held bits on frames whose held state changed, and the toggle bit flipped
// wherever the edit added or removed a press before that frame. The file's own reads are kept
// otherwise, because they don't always follow the events exactly: at a take over the reads
// switch from the replay's answers to your keyboard's, and a key the take over presses only
// shows up in the reads a frame later.
// A line is only written where the reads change, as the recorder does; a line that comes out
// the same keeps its text.
void RecomputeKeys(Doc& doc, int column, const std::vector<uint8_t>& desired, uint32_t from, const FileKey& file) {
    int vk = keynames::VirtualKeyOf(doc.columns[size_t(column)]);
    if (!vk || from >= doc.frames.size()) return;
    KeySet original = from > 0 ? KeysAt(doc, from - 1) : KeySet{};  // the file's reads, carried along
    KeySet written = original;                                       // the reads as rewritten
    bool flip = false;  // one press more or less than the file has, from here on
    for (uint32_t f = from; f < doc.frames.size(); ++f) {
        bool now = desired[f] != 0;
        bool pressed = now && !HeldBefore(doc, size_t(column), desired, f);
        if (pressed != (file.presses[f - from] != 0)) flip = !flip;
        Frame& frame = doc.frames[f];
        if (frame.keys) original = ParseKeys(*frame.keys);
        uint16_t read = StateOf(original, vk);
        uint16_t heldBits = now == (file.held[f - from] != 0) ? uint16_t(read & ~1) : (now ? kHeldBits : uint16_t(0));
        uint16_t state = uint16_t(heldBits | ((read & 1) ^ (flip ? 1 : 0)));
        if (!frame.keys && state == StateOf(written, vk)) continue;  // nothing changes here
        KeySet next = original;
        if (state) {
            next[vk] = state;
        } else {
            next.erase(vk);
        }
        if (next == written) {
            frame.keys.reset();
        } else if (!(frame.keys && next == original)) {
            frame.keys = FormatKeys(next);
        }
        written = std::move(next);
    }
}

// An edit of `column` from frame `from` to `to`: the events there, then the key reads.
void Apply(Doc& doc, int column, const std::vector<uint8_t>& desired, uint32_t from, uint32_t to,
           const FileKey& file) {
    for (uint32_t f = from; f <= to && f < doc.frames.size(); ++f) RegenerateFrame(doc, column, desired, f);
    RecomputeKeys(doc, column, desired, from, file);
}

float AxisValue(const Token& t) {
    std::vector<std::string> parts = SplitSpaces(t.text);
    return parts.size() >= 3 ? std::strtof(parts[2].c_str(), nullptr) : 0.0f;
}

std::string FormatFloat(float value) {
    char text[32];
    snprintf(text, sizeof(text), "%.9g", value);  // like the recorder: reads back to the same float
    return text;
}

// The file name part of a path.
std::string NameOf(const std::wstring& path) {
    std::string name;
    for (size_t i = path.find_last_of(L"\\/") + 1; i < path.size(); ++i) name.push_back(char(path[i]));
    return name;
}

}  // namespace

bool HeldBefore(const Doc& doc, size_t column, const std::vector<uint8_t>& held, uint32_t frame) {
    return StartsStretch(doc, frame) ? StartHeld(doc, column, frame) : held[frame - 1] != 0;
}

Token ParseToken(const std::string& text) {
    Token t;
    t.text = text;
    std::vector<std::string> parts = SplitSpaces(text);
    if (parts.empty() || parts[0].size() != 1) return t;
    t.kind = parts[0][0];
    size_t extras = parts.size();
    if (t.kind == 'K' && parts.size() >= 3) {
        t.name = parts[1];
        for (int i = 0; i < 4; ++i) {
            if (SameText(parts[2], kEventNames[i])) t.event = i;
        }
        extras = 3;
    } else if (t.kind == 'A' && parts.size() >= 4) {
        t.name = parts[1];
        extras = 4;
    } else if (t.kind == 'C' && parts.size() >= 2) {
        extras = 2;
    }
    t.plain = true;
    for (size_t i = extras; i < parts.size(); ++i) {
        if (StartsWith(parts[i], "c=") || parts[i] == "g") t.plain = false;  // a controller or gamepad
    }
    return t;
}

bool IsMouseButton(const std::string& key) {
    return key == "LeftMouseButton" || key == "RightMouseButton" || key == "MiddleMouseButton" ||
           key == "ThumbMouseButton" || key == "ThumbMouseButton2";
}

bool Load(const std::wstring& path, Doc& doc, std::string& error) {
    doc = Doc{};
    doc.path = path;
    doc.sourceName = NameOf(path);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") || !f) {
        error = "can't open " + doc.sourceName;
        return false;
    }
    std::string content;
    char buffer[65536];
    for (size_t got; (got = fread(buffer, 1, sizeof(buffer), f)) > 0;) content.append(buffer, got);
    fclose(f);
    doc.crlf = content.find("\r\n") != std::string::npos;

    bool inHeader = true, inTrailer = false;
    int64_t lastFrame = -1;
    uint32_t endFrames = 0;
    int lineNumber = 0;
    for (size_t start = 0; start < content.size();) {
        size_t end = content.find('\n', start);
        if (end == std::string::npos) end = content.size();
        std::string line = content.substr(start, end - start);
        start = end + 1;
        ++lineNumber;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (inTrailer) {
            doc.trailer.push_back(line);
            continue;
        }
        if (StartsWith(line, "end=")) {
            inTrailer = true;
            endFrames = uint32_t(std::strtoul(line.c_str() + 4, nullptr, 10));
            doc.trailer.push_back(line);
            continue;
        }
        // "<frame> ...", or "check|keys|cursor|fps|load <frame> ...": a frame's line.
        const char* words[] = {"check ", "keys ", "cursor ", "fps ", "load "};
        int word = -1;
        size_t numberAt = 0;
        if (!line.empty() && std::isdigit(static_cast<unsigned char>(line[0]))) {
            word = 5;
        } else {
            for (int i = 0; i < 5 && word < 0; ++i) {
                if (StartsWith(line, words[i])) {
                    word = i;
                    numberAt = std::strlen(words[i]);
                }
            }
        }
        if (word < 0) {  // a header line, or a line this file doesn't know
            if (inHeader || lastFrame < 0) {
                doc.header.push_back(line);
            } else {
                doc.frames[size_t(lastFrame)].extra.push_back(line);
            }
            continue;
        }
        char* rest = nullptr;
        uint32_t frame = uint32_t(std::strtoul(line.c_str() + numberAt, &rest, 10));
        if (frame >= kMaxFrames) {
            error = doc.sourceName + " line " + std::to_string(lineNumber) + ": frame number too large";
            return false;
        }
        inHeader = false;
        lastFrame = frame;
        if (doc.frames.size() <= frame) doc.frames.resize(frame + 1);
        Frame& fr = doc.frames[frame];
        std::string text = rest;
        switch (word) {
            case 0: fr.check = text; break;
            case 1: fr.keys = text; break;
            case 2: fr.cursor = text; break;
            case 3: fr.fps = text; break;
            case 4: fr.load = text; break;
            default:
                for (size_t from = 0; from <= text.size();) {
                    size_t bar = text.find('|', from);
                    std::string one = Trim(text.substr(from, bar == std::string::npos ? std::string::npos : bar - from));
                    if (!one.empty()) fr.events.push_back(ParseToken(one));
                    if (bar == std::string::npos) break;
                    from = bar + 1;
                }
        }
    }
    if (doc.frames.size() < endFrames) doc.frames.resize(endFrames);
    if (doc.frames.empty()) {
        error = doc.sourceName + ": no frames";
        return false;
    }
    Rebuild(doc);
    return true;
}

std::string Serialize(const Doc& doc) {
    std::string out;
    const char* newline = doc.crlf ? "\r\n" : "\n";
    auto line = [&](const std::string& text) {
        out += text;
        out += newline;
    };
    bool edited = doc.firstEdited >= 0;
    // An edited file says what it was made from (older builds skip the line). It goes before the
    // header's comments, after the other header lines.
    std::string editLine = "edit=" + doc.sourceName + " " + std::to_string(doc.firstEdited);
    bool editWritten = false;
    for (const std::string& h : doc.header) {
        if (edited && StartsWith(h, "edit=")) continue;  // an edit of an edit: replaced
        if (edited && !editWritten && StartsWith(h, "#")) {
            line(editLine);
            editWritten = true;
        }
        line(h);
    }
    if (edited && !editWritten) line(editLine);
    for (size_t f = 0; f < doc.frames.size(); ++f) {
        const Frame& fr = doc.frames[f];
        std::string n = std::to_string(f);
        if (fr.load) line("load " + n + *fr.load);  // the recorder writes it before the frame's other lines
        if (fr.fps) line("fps " + n + *fr.fps);
        // An edit changes what happens from its frame on, so the checkpoints there are dropped.
        if (fr.check && (!edited || int32_t(f) < doc.firstEdited)) line("check " + n + *fr.check);
        if (!fr.events.empty()) {
            std::string events = n;
            for (size_t i = 0; i < fr.events.size(); ++i) {
                events += i == 0 ? " " : " | ";
                events += fr.events[i].text;
            }
            line(events);
        }
        if (fr.keys) line("keys " + n + *fr.keys);
        if (fr.cursor) line("cursor " + n + *fr.cursor);
        for (const std::string& extra : fr.extra) line(extra);
    }
    std::string endLine = "end=" + std::to_string(doc.frames.size());
    bool endWritten = false;
    for (const std::string& t : doc.trailer) {
        if (edited && StartsWith(t, "end=")) {
            line(endLine);
            endWritten = true;
        } else {
            line(t);
        }
    }
    if (edited && !endWritten) line(endLine);
    return out;
}

bool Save(const std::wstring& path, const Doc& doc, std::string& error) {
    std::string text = Serialize(doc);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") || !f) {
        error = "can't write " + NameOf(path);
        return false;
    }
    bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    ok = fclose(f) == 0 && ok;
    if (!ok) error = "writing " + NameOf(path) + " failed";
    return ok;
}

void Rebuild(Doc& doc) {
    size_t n = doc.frames.size();
    std::unordered_map<std::string, int> index;
    for (size_t c = 0; c < doc.columns.size(); ++c) index[doc.columns[c]] = int(c);
    // Every key the file presses or releases is a column (the wheel isn't: it only clicks).
    for (const Frame& fr : doc.frames) {
        for (const Token& t : fr.events) {
            if (t.kind == 'K' && t.plain && (t.event == 0 || t.event == 1) && !IsWheel(t.name) && !index.count(t.name)) {
                index[t.name] = int(doc.columns.size());
                doc.columns.push_back(t.name);
            }
        }
    }
    size_t columns = doc.columns.size();
    // Held after each frame's events. Frame 0 and the first frame after each loading screen
    // start from what was already held then (StartHeld).
    doc.held.assign(columns, std::vector<uint8_t>(n, 0));
    std::vector<uint8_t> state(columns, 0);
    for (size_t f = 0; f < n; ++f) {
        if (StartsStretch(doc, uint32_t(f))) {
            for (size_t c = 0; c < columns; ++c) state[c] = StartHeld(doc, c, uint32_t(f));
        }
        for (const Token& t : doc.frames[f].events) {
            if (t.kind != 'K' || !t.plain || (t.event != 0 && t.event != 1)) continue;
            if (auto found = index.find(t.name); found != index.end()) state[size_t(found->second)] = t.event == 0;
        }
        for (size_t c = 0; c < columns; ++c) doc.held[c][f] = state[c];
    }
    // Game time: each frame lasts 1/fps of the fps in force (the header's until an fps line).
    float fps = 60.0f;
    for (const std::string& h : doc.header) {
        if (StartsWith(h, "fps=")) fps = std::strtof(h.c_str() + 4, nullptr);
    }
    doc.fpsAt.resize(n);
    doc.timeAt.resize(n);
    double time = 0.0;
    for (size_t f = 0; f < n; ++f) {
        if (doc.frames[f].fps) fps = std::strtof(doc.frames[f].fps->c_str(), nullptr);
        doc.fpsAt[f] = fps;
        doc.timeAt[f] = time;
        if (fps > 0.0f) time += 1.0 / double(fps);
    }
}

int AddColumn(Doc& doc, const std::string& key) {
    auto found = std::find(doc.columns.begin(), doc.columns.end(), key);
    if (found != doc.columns.end()) return int(found - doc.columns.begin());
    doc.columns.push_back(key);
    Rebuild(doc);
    return int(doc.columns.size()) - 1;
}

void SetHeld(Doc& doc, int column, uint32_t from, uint32_t to, bool held) {
    if (column < 0 || size_t(column) >= doc.columns.size() || doc.frames.empty()) return;
    uint32_t last = uint32_t(doc.frames.size()) - 1;
    to = std::min(to, last);
    if (from > to) return;
    std::vector<uint8_t> desired = doc.held[size_t(column)];
    std::fill(desired.begin() + from, desired.begin() + to + 1, uint8_t(held));
    if (desired == doc.held[size_t(column)]) return;
    // The frame after the range changes too (its press or release is relative to this one).
    Apply(doc, column, desired, from, std::min(to + 1, last), FileKeyOf(doc, size_t(column), doc.held[size_t(column)], from));
    MarkEdited(doc, from);
    Rebuild(doc);
}

float MouseAxis(const Doc& doc, uint32_t frame, const char* axis) {
    if (frame >= doc.frames.size()) return 0.0f;
    for (const Token& t : doc.frames[frame].events) {
        if (IsAxis(t, axis)) return AxisValue(t);
    }
    return 0.0f;
}

void SetMouseAxis(Doc& doc, uint32_t frame, const char* axis, float value) {
    if (frame >= doc.frames.size()) return;
    std::vector<Token>& events = doc.frames[frame].events;
    auto found = std::find_if(events.begin(), events.end(), [&](const Token& t) { return IsAxis(t, axis); });
    if (found != events.end()) {
        if (AxisValue(*found) == value) return;
        if (value == 0.0f) {
            events.erase(found);  // the engine only sends movement that isn't zero
        } else {
            std::vector<std::string> parts = SplitSpaces(found->text);
            parts[2] = FormatFloat(value);
            std::string text;
            for (const std::string& part : parts) text += (text.empty() ? "" : " ") + part;
            *found = ParseToken(text);
        }
    } else {
        if (value == 0.0f) return;
        // The engine passes the frame time along with the movement.
        float frameTime = doc.fpsAt[frame] > 0.0f ? float(1.0 / double(doc.fpsAt[frame])) : 0.0f;
        Token token = ParseToken(std::string("A ") + axis + " " + FormatFloat(value) + " " + FormatFloat(frameTime));
        // Where the engine puts it: X before Y, both after the key messages and before the mouse
        // button repeats.
        bool isX = std::string(axis) == "MouseX";
        auto at = events.end();
        for (auto it = events.begin(); it != events.end(); ++it) {
            if ((isX && IsAxis(*it, "MouseY")) || IsButtonRepeat(*it)) {
                at = it;
                break;
            }
        }
        events.insert(at, std::move(token));
    }
    MarkEdited(doc, frame);
}

void InsertFrames(Doc& doc, uint32_t at, uint32_t count) {
    at = std::min<uint32_t>(at, uint32_t(doc.frames.size()));
    if (count == 0 || doc.frames.size() + count > kMaxFrames) return;
    // Every key stays as it was on the frame before.
    std::vector<std::vector<uint8_t>> desired = doc.held;
    for (size_t c = 0; c < desired.size(); ++c) {
        uint8_t value = at > 0 ? desired[c][at - 1] : uint8_t(StartHeld(doc, c, 0));
        desired[c].insert(desired[c].begin() + at, count, value);
    }
    doc.frames.insert(doc.frames.begin() + at, count, Frame{});
    if (at == 0) {  // no frame before: the new first frame starts the way frame 0 did
        Frame& first = doc.frames[0];
        const Frame& old = doc.frames[count];
        first.fps = old.fps;
        first.keys = old.keys;
        first.cursor = old.cursor;
    }
    uint32_t last = std::min<uint32_t>(at + count, uint32_t(doc.frames.size()) - 1);
    for (size_t c = 0; c < desired.size(); ++c) {
        // Nothing is pressed or released differently: the reads carry on as they are.
        Apply(doc, int(c), desired[c], at, last, FileKeyOf(doc, c, desired[c], at));
    }
    MarkEdited(doc, at);
    Rebuild(doc);
}

bool DeleteFrames(Doc& doc, uint32_t at, uint32_t count) {
    size_t n = doc.frames.size();
    if (at >= n || count == 0) return false;
    count = std::min<uint32_t>(count, uint32_t(n - at));
    if (count == n) return false;  // a recording needs at least one frame
    for (uint32_t f = at; f < at + count; ++f) {
        if (doc.frames[f].load) return false;  // a loading screen: before and after it are different maps
    }
    std::vector<std::vector<uint8_t>> desired = doc.held;
    for (auto& column : desired) column.erase(column.begin() + at, column.begin() + at + count);
    // The reads after the cut are the file's from after the deleted frames, which were recorded
    // with the deleted frames' presses too: on the first frame after the cut, those count
    // together with that frame's own press.
    std::vector<FileKey> file(desired.size());
    for (size_t c = 0; c < desired.size() && at + count < n; ++c) {
        FileKey original = FileKeyOf(doc, c, doc.held[c], at);
        uint8_t first = 0;
        for (uint32_t i = 0; i <= count; ++i) first ^= original.presses[i];
        file[c].presses.push_back(first);
        file[c].presses.insert(file[c].presses.end(), original.presses.begin() + count + 1, original.presses.end());
        file[c].held.assign(original.held.begin() + count, original.held.end());
    }
    // The fps, key reads and cursor set inside the deleted frames still hold after them.
    if (at + count < n) {
        Frame& after = doc.frames[at + count];
        for (size_t f = at + count; f-- > at;) {
            const Frame& gone = doc.frames[f];
            if (!after.fps && gone.fps) after.fps = gone.fps;
            if (!after.keys && gone.keys) after.keys = gone.keys;
            if (!after.cursor && gone.cursor) after.cursor = gone.cursor;
        }
    }
    doc.frames.erase(doc.frames.begin() + at, doc.frames.begin() + at + count);
    if (at < doc.frames.size()) {
        for (size_t c = 0; c < desired.size(); ++c) Apply(doc, int(c), desired[c], at, at, file[c]);
    }
    MarkEdited(doc, std::min<uint32_t>(at, uint32_t(doc.frames.size()) - 1));
    Rebuild(doc);
    return true;
}

std::string LoadsInto(const Doc& doc, uint32_t frame) {
    if (frame >= doc.frames.size() || !doc.frames[frame].load) return {};
    for (const std::string& word : SplitSpaces(*doc.frames[frame].load)) {
        if (StartsWith(word, "map=")) return word.substr(4);
    }
    return "?";
}

int OtherEvents(const Doc& doc, uint32_t frame, std::string* text) {
    if (frame >= doc.frames.size()) return 0;
    int count = 0;
    bool afterColumnKey = false;
    for (const Token& t : doc.frames[frame].events) {
        bool character = t.kind == 'C' && afterColumnKey;  // typed by a column's key
        afterColumnKey = t.kind == 'K' && t.plain && (t.event == 0 || t.event == 2) &&
                         std::find(doc.columns.begin(), doc.columns.end(), t.name) != doc.columns.end();
        bool column = t.kind == 'K' && t.plain && t.event >= 0 && t.event <= 2 &&
                      std::find(doc.columns.begin(), doc.columns.end(), t.name) != doc.columns.end();
        if (column || character || IsAxis(t, "MouseX") || IsAxis(t, "MouseY")) continue;
        ++count;
        if (text) *text += (text->empty() ? "" : " | ") + t.text;
    }
    return count;
}

KeyReadCheck CheckKeyReads(const Doc& doc) {
    KeyReadCheck result;
    int heldReported = 0, jumpsReported = 0;
    char line[160];
    for (size_t c = 0; c < doc.columns.size(); ++c) {
        int vk = keynames::VirtualKeyOf(doc.columns[c]);
        if (!vk) continue;
        KeySet reads;
        uint16_t previous = 0;
        for (uint32_t f = 0; f < doc.frames.size(); ++f) {
            if (doc.frames[f].keys) reads = ParseKeys(*doc.frames[f].keys);
            bool now = doc.held[c][f] != 0;
            bool pressed = now && !HeldBefore(doc, c, doc.held[c], f);
            uint16_t state = StateOf(reads, vk);
            if (((state & 0x8000) != 0) != now) {
                ++result.heldMismatches;
                if (heldReported++ < 5) {
                    snprintf(line, sizeof(line), "    frame %zu %s: reads %04X, events say %s\n", f,
                             doc.columns[c].c_str(), unsigned(state), now ? "held" : "up");
                    result.report += line;
                }
            }
            // After a loading screen the toggle can flip without a recorded press: its presses
            // aren't recorded.
            if (f > 0 && !doc.frames[f].load && ((state ^ previous) & 1) != (pressed ? 1 : 0)) {
                ++result.toggleJumps;
                if (jumpsReported++ < 5) {
                    snprintf(line, sizeof(line), "    frame %zu %s: toggle %u -> %u, %s\n", f, doc.columns[c].c_str(),
                             unsigned(previous & 1), unsigned(state & 1), pressed ? "pressed" : "no press");
                    result.report += line;
                }
            }
            previous = state;
        }
    }
    return result;
}

}  // namespace tas::tasedit
