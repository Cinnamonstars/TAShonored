// Reading recordings (.tasinputs) and the panel's recordings list. Part of the replay module
// (replay_internal.h).
#include "replay_internal.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "game.h"
#include "keynames.h"
#include "log.h"
#include "replay.h"

namespace tas::replay {
namespace detail {

// The engine's name for a Windows virtual key (keynames.h).
using keynames::UnrealKeyName;

// Turns "K SpaceBar Pressed a=0.5 c=1 g" into an Event. False (with a reason) if it can't.
bool ParseEvent(const std::string& text, Event& e, std::string& error) {
    std::vector<std::string> t;
    for (size_t i = 0; i < text.size();) {
        while (i < text.size() && text[i] == ' ') ++i;
        size_t j = i;
        while (j < text.size() && text[j] != ' ') ++j;
        if (j > i) t.push_back(text.substr(i, j - i));
        i = j;
    }
    if (t.empty()) {
        error = "empty event";
        return false;
    }
    e = Event{t[0].size() == 1 ? t[0][0] : '?', 0, 0, 0, 0, 1.0f, 0.0f, 0.0f, 0, 0};
    size_t extras = 0;
    auto resolveName = [&](const std::string& nameText) {
        std::string base = nameText;
        if (size_t hash = base.find('#'); hash != std::string::npos) {
            e.nameNumber = std::atoi(base.c_str() + hash + 1);
            base.resize(hash);
        }
        e.name = game::FindName(base);
        if (e.name < 0) error = "unknown key name '" + base + "'";
        return e.name >= 0;
    };
    if (e.kind == 'K') {
        if (t.size() < 3) {
            error = "K needs a key and an event";
            return false;
        }
        if (!resolveName(t[1])) return false;
        e.event = -1;
        for (int i = 0; i < 5; ++i) {
            if (_stricmp(t[2].c_str(), kEventNames[i]) == 0) e.event = i;
        }
        if (e.event < 0) {
            error = "unknown event '" + t[2] + "'";
            return false;
        }
        extras = 3;
    } else if (e.kind == 'A') {
        if (t.size() < 4) {
            error = "A needs an axis, an amount and a frame time";
            return false;
        }
        if (!resolveName(t[1])) return false;
        e.event = 4;
        e.delta = std::strtof(t[2].c_str(), nullptr);  // reads %.9g back to the exact float
        e.deltaTime = std::strtof(t[3].c_str(), nullptr);
        extras = 4;
    } else if (e.kind == 'C') {
        if (t.size() < 2) {
            error = "C needs a character code";
            return false;
        }
        e.character = uint32_t(std::strtoul(t[1].c_str(), nullptr, 16));
        extras = 2;
    } else {
        error = "unknown event kind '" + t[0] + "'";
        return false;
    }
    for (size_t i = extras; i < t.size(); ++i) {
        if (t[i].rfind("a=", 0) == 0) {
            e.amount = std::strtof(t[i].c_str() + 2, nullptr);
        } else if (t[i].rfind("c=", 0) == 0) {
            e.controller = std::atoi(t[i].c_str() + 2);
        } else if (t[i] == "g") {
            e.gamepad = 1;
        }
    }
    return true;
}

// Reads a .tasinputs file. Unknown lines are skipped, so files can carry notes. Errors name the
// line, because people will edit these files by hand.
std::shared_ptr<Recording> LoadRecording(const std::wstring& path, std::string& error) {
    std::string file = NameOf(path);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"r") || !f) {
        error = "can't open " + file;
        return nullptr;
    }
    auto rec = std::make_shared<Recording>();
    rec->path = path;
    rec->file = file;
    uint32_t endFrames = 0, maxFrame = 0;
    bool anyFrame = false;
    auto frameSlot = [&](uint32_t frame) {
        if (frame >= 2000000) return false;  // over 9 hours at 60 fps: a typo
        if (rec->events.size() <= frame) rec->events.resize(frame + 1);
        if (rec->checks.size() <= frame) rec->checks.resize(frame + 1);
        maxFrame = std::max(maxFrame, frame);
        anyFrame = true;
        return true;
    };
    // Lines can be long: a frame after a pause gets everything that piled up meanwhile (one
    // had over a thousand mouse-wheel events), so a line is read in as many pieces as it takes.
    char buffer[8192];
    int lineNumber = 0;
    std::string pending;
    while (fgets(buffer, sizeof(buffer), f)) {
        pending += buffer;
        if (pending.back() != '\n' && !feof(f)) continue;  // the rest of this line comes next
        ++lineNumber;
        std::string line;
        line.swap(pending);  // `pending` starts empty for the next line
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        char* rest = nullptr;
        auto fail = [&](const std::string& why) {
            error = file + " line " + std::to_string(lineNumber) + ": " + why;
        };
        if (std::isdigit(static_cast<unsigned char>(line[0]))) {
            // "<frame> <event> | <event> ..."
            uint32_t frame = uint32_t(std::strtoul(line.c_str(), &rest, 10));
            if (!frameSlot(frame)) {
                fail("frame number too large");
                break;
            }
            std::string events = rest;
            size_t start = 0;
            while (start <= events.size()) {
                size_t bar = events.find('|', start);
                std::string one = events.substr(start, bar == std::string::npos ? std::string::npos : bar - start);
                if (one.find_first_not_of(' ') != std::string::npos) {
                    Event e{};
                    std::string why;
                    if (!ParseEvent(one, e, why)) {
                        fail(why);
                        break;
                    }
                    rec->events[frame].push_back(e);
                }
                if (bar == std::string::npos) break;
                start = bar + 1;
            }
            if (!error.empty()) break;
        } else if (line.rfind("check ", 0) == 0) {
            uint32_t frame = uint32_t(std::strtoul(line.c_str() + 6, &rest, 10));
            if (!frameSlot(frame)) continue;
            Checkpoint& c = rec->checks[frame];
            c.present = true;
            float v[6];
            int32_t yaw, pitch;
            unsigned hash;
            if (sscanf_s(rest, "%f %f %f %f %f %f %d %d %X", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &yaw, &pitch,
                         &hash) == 9) {
                c.valid = true;
                std::copy(v, v + 3, c.pos);
                std::copy(v + 3, v + 6, c.vel);
                c.yaw = yaw;
                c.pitch = pitch;
                c.hash = hash;
            }
        } else if (line.rfind("keys ", 0) == 0) {
            uint32_t frame = uint32_t(std::strtoul(line.c_str() + 5, &rest, 10));
            std::vector<std::pair<int, short>> set;
            for (char* p = rest; *p;) {
                while (*p == ' ') ++p;
                if (!*p) break;
                char* end = nullptr;
                int vk = int(std::strtoul(p, &end, 16));
                if (*end != ':') break;
                short state = short(std::strtoul(end + 1, &end, 16));
                set.emplace_back(vk, state);
                p = end;
            }
            rec->keys.emplace_back(frame, std::move(set));
        } else if (line.rfind("cursor ", 0) == 0) {
            uint32_t frame = 0;
            long x = 0, y = 0;
            if (sscanf_s(line.c_str() + 7, "%u %ld %ld", &frame, &x, &y) == 3) {
                rec->cursor.push_back({frame, POINT{x, y}});
            }
        } else if (line.rfind("fps ", 0) == 0) {
            uint32_t frame = 0;
            float fps = 0.0f;
            if (sscanf_s(line.c_str() + 4, "%u %f", &frame, &fps) == 2) rec->fpsChanges.emplace_back(frame, fps);
        } else if (line.rfind("load ", 0) == 0) {
            // "load <frame> map=<map> mission=<n> rng=<calls> <hash> slot=<slot> key=<key>"
            LoadMark mark;
            mark.frame = uint32_t(std::strtoul(line.c_str() + 5, &rest, 10));
            std::vector<std::string> words;
            for (const char* p = rest; *p;) {
                while (*p == ' ') ++p;
                const char* end = p;
                while (*end && *end != ' ') ++end;
                if (end > p) words.emplace_back(p, end);
                p = end;
            }
            for (size_t i = 0; i < words.size(); ++i) {
                const std::string& w = words[i];
                if (w.rfind("map=", 0) == 0) {
                    mark.map = w.substr(4);
                } else if (w.rfind("mission=", 0) == 0) {
                    mark.mission = int32_t(std::strtol(w.c_str() + 8, nullptr, 10));
                } else if (w.rfind("rng=", 0) == 0 && i + 1 < words.size()) {
                    mark.hasRng = true;
                    mark.rngCalls = uint32_t(std::strtoul(w.c_str() + 4, nullptr, 10));
                    mark.rngHash = uint32_t(std::strtoul(words[++i].c_str(), nullptr, 16));
                } else if (w.rfind("key=", 0) == 0) {
                    mark.keyName = w.substr(4);
                }
            }
            // The key a replay sends to get past "press any key": the recording's, else Enter.
            if (!mark.keyName.empty()) mark.key = game::FindName(mark.keyName);
            if (mark.key < 0) mark.key = game::FindName("Enter");
            rec->loads.push_back(std::move(mark));
        } else if (line.rfind("map=", 0) == 0) {
            rec->map = line.substr(4);
        } else if (line == "save=none") {
            rec->fromTransition = true;
        } else if (line.rfind("save=", 0) == 0) {
            char saveFile[64] = {};
            unsigned long long hash = 0;
            if (sscanf_s(line.c_str() + 5, "%d %63s %llX", &rec->saveSlot, saveFile, unsigned(sizeof(saveFile)),
                         &hash) == 3) {
                rec->saveFile = saveFile;
                rec->saveHash = hash;
            } else {
                rec->saveSlot = -1;
            }
        } else if (line.rfind("mission=", 0) == 0) {
            rec->mission = int32_t(std::strtol(line.c_str() + 8, nullptr, 10));
        } else if (line.rfind("start=", 0) == 0) {
            int32_t yaw, pitch;
            rec->hasStart = sscanf_s(line.c_str() + 6, "%f %f %f %d %d", &rec->start[0], &rec->start[1],
                                     &rec->start[2], &yaw, &pitch) >= 3;
        } else if (line.rfind("load=", 0) == 0) {
            rec->hasLoad = sscanf_s(line.c_str() + 5, "%u %X", &rec->loadCalls, &rec->loadHash) == 2;
        } else if (line.rfind("fps=", 0) == 0) {
            sscanf_s(line.c_str() + 4, "%f", &rec->fps);
            if (const char* seed = std::strstr(line.c_str(), "seed=")) rec->seed = uint32_t(std::strtoul(seed + 5, nullptr, 10));
        } else if (line.rfind("settings=", 0) == 0) {
            rec->settings = uint32_t(std::strtoul(line.c_str() + 9, nullptr, 16));
        } else if (line.rfind("end=", 0) == 0) {
            endFrames = uint32_t(std::strtoul(line.c_str() + 4, nullptr, 10));
        }
        // Anything else (tasinputs=, tool=, created=, notes) is skipped.
    }
    fclose(f);
    if (!error.empty()) return nullptr;
    rec->frames = std::max(endFrames, anyFrame ? maxFrame + 1 : 0u);
    if (rec->frames == 0) {
        error = file + ": no frames";
        return nullptr;
    }
    rec->events.resize(rec->frames);
    rec->checks.resize(rec->frames);
    // Hand edits may put change lines out of order; the replay walks them in frame order.
    auto byFrame = [](const auto& a, const auto& b) { return a.first < b.first; };
    std::stable_sort(rec->keys.begin(), rec->keys.end(), byFrame);
    std::stable_sort(rec->cursor.begin(), rec->cursor.end(), byFrame);
    std::stable_sort(rec->fpsChanges.begin(), rec->fpsChanges.end(), byFrame);
    std::stable_sort(rec->loads.begin(), rec->loads.end(),
                     [](const LoadMark& a, const LoadMark& b) { return a.frame < b.frame; });
    // Was the key that got past the loading screen still held after it? Its Pressed came during
    // the load (not recorded), so its first event after the load tells.
    for (size_t i = 0; i < rec->loads.size(); ++i) {
        LoadMark& mark = rec->loads[i];
        uint32_t end = i + 1 < rec->loads.size() ? rec->loads[i + 1].frame : rec->frames;
        bool decided = false;
        for (uint32_t frame = mark.frame; frame < end && frame < rec->frames && !decided; ++frame) {
            for (const Event& e : rec->events[frame]) {
                if (e.kind != 'K' || e.name != mark.key || e.nameNumber != 0 || e.event > 2) continue;
                mark.keyHeld = e.event != 0;  // Released or Repeat: it was down
                decided = true;
                break;
            }
        }
    }

    std::string unknown;
    for (int vk = 1; vk < 255; ++vk) {
        std::string name = UnrealKeyName(vk);
        if (name.empty()) continue;
        int32_t index = game::FindName(name);
        if (index >= 0) {
            rec->keyNames.emplace_back(vk, index);
        } else {
            unknown += " " + name;
        }
    }
    static bool unknownLogged = false;  // hotkey thread only
    if (!unknown.empty() && !unknownLogged) {
        unknownLogged = true;
        LOG("Replay: key names the game doesn't have (left out of the held-key check):%s", unknown.c_str());
    }
    return rec;
}

// The recordings list for the panel: the current mission and map's folder (newest first: the
// names start with the date and time).
std::mutex g_listLock;
std::vector<std::string> g_list;
std::wstring g_listDir;  // the folder g_list came from
int g_selected = 0;

void ScanRecordings() {
    std::wstring dir = CurrentDir();
    std::vector<std::string> names;
    WIN32_FIND_DATAW found;
    HANDLE search = FindFirstFileW((dir + L"\\*.tasinputs").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            std::string name;
            bool ascii = true;
            for (const wchar_t* c = found.cFileName; *c; ++c) {
                if (*c > 127) ascii = false;
                name.push_back(char(*c));
            }
            if (ascii) names.push_back(name);  // our own file names are ASCII; skip others
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
    std::sort(names.rbegin(), names.rend());
    std::lock_guard lock(g_listLock);
    std::string current = g_selected >= 0 && g_selected < int(g_list.size()) ? g_list[g_selected] : std::string();
    g_list = std::move(names);
    g_listDir = dir;
    g_selected = 0;
    for (int i = 0; i < int(g_list.size()); ++i) {
        if (g_list[i] == current) g_selected = i;
    }
}

// The fps the recording used on a frame (from its "fps" lines, else its header).
float FpsAt(const Recording& rec, uint32_t frame) {
    float fps = rec.fps;
    for (const auto& [from, value] : rec.fpsChanges) {
        if (from > frame) break;
        fps = value;
    }
    return fps;
}

// The frame `seconds` of game time before frame `from` (frames can differ in length: fps binds).
uint32_t FramesBack(const Recording& rec, uint32_t from, float seconds) {
    double back = 0.0;
    uint32_t frame = from;
    while (frame > 0 && back < seconds) {
        float fps = FpsAt(rec, frame);
        back += 1.0 / (fps > 0.0f ? fps : 60.0f);
        --frame;
    }
    return frame;
}

std::wstring SelectedRecordingPath() {
    ScanRecordings();
    std::lock_guard lock(g_listLock);
    if (g_selected < 0 || g_selected >= int(g_list.size())) return {};
    return g_listDir + L"\\" + Widen(g_list[g_selected]);
}

void ScanIfFolderChanged() {  // hotkey thread
    static std::wstring listedDir;
    if (std::wstring dir = CurrentDir(); dir != listedDir) {
        listedDir = dir;
        ScanRecordings();
    }
}

}  // namespace detail

using namespace detail;  // the public functions below use the shared state

// The full path of a file from the Recordings() list.
static std::wstring ListedPath(const std::string& file) {
    std::lock_guard lock(g_listLock);
    return g_listDir + L"\\" + Widen(file);
}

std::string StartSaveOf(const std::string& file) {
    // The panel asks every frame: read each file's header once.
    std::wstring path = ListedPath(file);
    static std::mutex lock;
    static std::unordered_map<std::wstring, std::string> known;
    std::lock_guard guard(lock);
    if (auto found = known.find(path); found != known.end()) return found->second;
    std::string result;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"r") || !f) return result;
    char line[256];
    for (int i = 0; i < 30 && fgets(line, sizeof(line), f); ++i) {  // the header is at the top
        if (std::strncmp(line, "save=", 5) != 0) continue;
        char saveFile[64] = {};
        int slot = -1;
        if (std::strncmp(line, "save=none", 9) == 0) {
            result = "none";
        } else if (sscanf_s(line + 5, "%d %63s", &slot, saveFile, unsigned(sizeof(saveFile))) == 2) {
            result = saveFile;
        }
        break;
    }
    fclose(f);
    known[path] = result;
    return result;
}

uint32_t FramesIn(const std::string& file) {
    // The panel asks every frame, so known lengths are kept. A finished recording ends with
    // "end=<frames>" and a "# stopped" line; read just the file's last bytes.
    std::wstring path = ListedPath(file);
    static std::mutex lock;
    static std::unordered_map<std::wstring, uint32_t> known;
    std::lock_guard guard(lock);
    if (auto found = known.find(path); found != known.end()) return found->second;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") || !f) return 0;
    char tail[513] = {};
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, std::max(0L, size - 512), SEEK_SET);
    size_t got = fread(tail, 1, 512, f);
    fclose(f);
    tail[got] = 0;
    uint32_t frames = 0;
    for (const char* p = tail; (p = std::strstr(p, "end=")) != nullptr; p += 4) {
        frames = uint32_t(std::strtoul(p + 4, nullptr, 10));  // the last one counts
    }
    if (frames) known[path] = frames;  // a file without its end line may still be written
    return frames;
}

std::vector<std::string> Recordings(bool rescan) {
    if (rescan) ScanRecordings();
    std::lock_guard lock(g_listLock);
    return g_list;
}
std::wstring RecordingsFolder() {
    std::lock_guard lock(g_listLock);
    return g_listDir;
}
int SelectedRecording() {
    std::lock_guard lock(g_listLock);
    return g_selected;
}
void SelectRecording(int index) {
    std::lock_guard lock(g_listLock);
    if (index >= 0 && index < int(g_list.size())) g_selected = index;
}

}  // namespace tas::replay
