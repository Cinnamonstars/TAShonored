#include "trail.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <vector>

#include "log.h"
#include "overlay.h"
#include "paths.h"
#include "savefiles.h"
#include "settings.h"
#include "time_control.h"

namespace tas::trail {
namespace {

// Everything here runs on the render thread, except the request flags, which any
// thread may set and Update() picks up.
struct Point {
    game::Vec3 position;  // feet
    float time;           // run time: seconds into the attempt (game time, loading excluded)
    float speed;
    uint16_t map;         // index into Track::maps
    bool startsSegment;   // don't connect to the previous point (teleport, load)
    // The camera, so a replay can show what you saw: where it was, where it looked
    // (Unreal rotation units, 65536 = 360 degrees; yaw isn't wrapped to one turn) and its
    // horizontal FOV. fov 0 = not recorded (ghost files from before the camera was saved).
    game::Vec3 camera;
    game::Rotator view;
    float fov;
};

// One blink: where it started and where it put you (feet).
struct Blink {
    game::Vec3 start, end;
    float time;    // run time when it started
    uint16_t map;  // index into Track::maps
};

// A stretch of consecutive points in one map. Entering a map starts a new run.
struct Run {
    uint16_t map;
    size_t begin, end;  // point indices [begin, end)
    float startTime;
};

// Up to 256 consecutive points of one run, with the box around them. Drawing skips a whole chunk
// when its box is out of range, instead of checking every point (a 30-minute attempt has 108,000).
struct Chunk {
    uint16_t map;
    bool startsRun;     // its first point has no line from a previous one
    size_t begin, end;  // point indices [begin, end)
    game::Vec3 low, high;
};
constexpr size_t kChunkPoints = 256;

void Grow(Chunk& c, const game::Vec3& p) {
    c.low = {std::min(c.low.x, p.x), std::min(c.low.y, p.y), std::min(c.low.z, p.z)};
    c.high = {std::max(c.high.x, p.x), std::max(c.high.y, p.y), std::max(c.high.z, p.z)};
}

struct Track {
    std::vector<std::string> maps;
    std::vector<Point> points;
    std::vector<Run> runs;
    std::vector<Chunk> chunks;
    std::vector<Blink> blinks;
    std::string label;        // ghost files: the file name
    std::wstring file;        // the file it was loaded from or saved to ("" if none)
    bool imported = false;
    float finishTime = -1.f;  // run time when the mission stats screen opened; < 0 = not completed
    int32_t mission = -1;     // the mission it was recorded in (game::CurrentMission); its ghosts folder

    float Seconds() const { return points.empty() ? 0.f : points.back().time; }
    bool Completed() const { return finishTime >= 0.f; }
    std::string StartMap() const { return points.empty() ? std::string() : maps[points.front().map]; }
    std::string FinishMap() const { return points.empty() ? std::string() : maps[points.back().map]; }
    game::Vec3 StartPos() const { return points.empty() ? game::Vec3{} : points.front().position; }
    bool HasMap(const std::string& m) const { return std::find(maps.begin(), maps.end(), m) != maps.end(); }
    uint16_t MapIndex(const std::string& m) {
        auto it = std::find(maps.begin(), maps.end(), m);
        if (it != maps.end()) return uint16_t(it - maps.begin());
        maps.push_back(m);
        return uint16_t(maps.size() - 1);
    }
    void Add(const Point& p) {
        bool newRun = runs.empty() || runs.back().map != p.map;
        if (newRun) runs.push_back({p.map, points.size(), points.size(), p.time});
        if (newRun || chunks.empty() || chunks.back().end - chunks.back().begin >= kChunkPoints) {
            Chunk c{p.map, newRun, points.size(), points.size(), p.position, p.position};
            // The line from the run's previous point ends in this chunk, so its box covers that point.
            if (!newRun) Grow(c, points.back().position);
            chunks.push_back(c);
        }
        points.push_back(p);
        runs.back().end = points.size();
        chunks.back().end = points.size();
        Grow(chunks.back(), p.position);
    }
    void RebuildRuns() {
        std::vector<Point> all;
        all.swap(points);
        runs.clear();
        chunks.clear();
        for (const Point& p : all) Add(p);
    }
    // Run time when this track entered `map` for the n-th time (n = 1, 2, ...); < 0 if never.
    float EntryTime(const std::string& map, int n) const {
        int seen = 0;
        for (const Run& r : runs) {
            if (maps[r.map] == map && ++seen == n) return r.startTime;
        }
        return -1.f;
    }
};

constexpr double kSampleInterval = 1.0 / 60.0;  // 60 points per game second
constexpr size_t kMaxPoints = 60 * 60 * 30;     // up to 30 minutes per attempt
constexpr size_t kMaxBlinks = 5000;
constexpr size_t kMaxFinished = 16;             // finished attempts kept (one per starting map)
constexpr float kTeleportDistance = 600.0f;     // a jump this big between samples isn't movement
constexpr float kDrawDistance = 8000.0f;        // only draw trail within 80 m of the camera
constexpr float kResetRadius = 150.0f;          // fallback: a load back to the attempt start = reset
constexpr float kSameStartRadius = 200.0f;      // runs starting within 2 m of each other start "the same way"
constexpr double kSaveReadWindow = 20.0;        // a save read this soon before the loading screen (real s) belongs to the load
constexpr double kTrickWindow = 8.0;            // loading a save this soon after making it = part of the run
constexpr float kBlinkStartRing = 12.0f;        // ring radius where a blink started
constexpr float kBlinkEndRing = 24.0f;          // ring radius where it put you
constexpr float kBlinkArrowHead = 40.0f;
constexpr const char* kFileHeaderV1 = "TAShonored ghost v1";
constexpr const char* kFileHeaderV2 = "TAShonored ghost v2";

// Colors. A blink's takeoff and landing differ, so a route that crosses itself stays
// readable. The ghost's blinks use the same two colors, fainter and thinner.
constexpr ImU32 kTakeoffColor = IM_COL32(90, 255, 140, 240);  // green: where a blink started
constexpr ImU32 kLandingColor = IM_COL32(255, 170, 50, 240);  // orange: where it put you
constexpr ImU32 kGhostTakeoffColor = IM_COL32(90, 255, 140, 140);
constexpr ImU32 kGhostLandingColor = IM_COL32(255, 170, 50, 140);
// The ghost's trail fades from pale at its start to pink at its end (your own trail is
// colored by speed, blue to red, so these stay apart from it).
constexpr ImU32 kGhostEarlyColor = IM_COL32(225, 215, 255, 150);
constexpr ImU32 kGhostLateColor = IM_COL32(255, 60, 190, 150);
constexpr ImU32 kGhostDotColor = IM_COL32(200, 150, 255, 220);

Track g_current;
// Your finished attempts, newest first: the last one from each starting map. shared_ptr lets
// several places (this list, the ghost) hold the same track; it's freed when none needs it.
std::vector<std::shared_ptr<const Track>> g_finished;
std::vector<std::shared_ptr<const Track>> g_best;  // your best completed run from each starting point
std::set<std::string> g_bestFilesRead;             // "<mission>/<start map>" whose best files are loaded

// Which ghost to race. See trail.h for the rules.
enum class GhostMode { Auto, LastAttempt, File };
GhostMode g_ghostMode = GhostMode::Auto;
std::shared_ptr<const Track> g_chosenFile;  // File mode: the ghost file you picked
std::vector<std::wstring> g_ghostFiles;     // ghost files through this map, from the last scan
std::shared_ptr<const Track> g_ghost;       // the ghost you're racing now (or none)
std::string g_ghostLabel;                   // "best run", "last attempt" or the file name

double g_lastGameSeconds = -1.0;
double g_attemptTime = 0.0;
double g_nextSampleTime = 0.0;
bool g_attemptRunning = false;
bool g_breakNext = true;
uintptr_t g_lastPawn = 0;
std::string g_lastMap;       // last known map (also while loading)
std::string g_runMap;        // map of the current run
std::string g_attemptStartMap;
game::Vec3 g_attemptStartPos{};  // feet
std::string g_lastSplit;
bool g_statsWasOpen = false;  // mission stats screen, last frame

// Save files, for telling resets from save/load tricks.
std::map<std::string, double> g_savesWrittenThisAttempt;  // file -> run time when written
std::string g_lastSaveRead;
double g_lastSaveReadAt = -1e9;  // real seconds
double g_loadScreenAt = -1e9;    // real seconds when the last loading screen appeared
bool g_pendingLoadDecision = false;

// Blink detection: checked every frame, because a blink lasts only a few frames.
bool g_blinkWasUnderway = false;  // last frame: blink moving or just arrived
bool g_blinkMoving = false;       // a recorded blink has started and not arrived yet
bool g_havePreviousFeet = false;
game::Vec3 g_previousFeet{};
Blink g_blink{};                  // the blink in progress
game::Vec3 g_blinkOrigin{};       // the game's m_OriginalActorLocation when it started (for the log)

// Display toggles and settings ([Trail] in settings.ini, read by LoadSettings, saved on change).
std::atomic<bool> g_visible{true};
std::atomic<bool> g_showBlinks{true};
std::atomic<bool> g_pauseWithMenu{true};  // run time stops while the Esc menu is open
std::atomic<bool> g_newAttemptRequested{false};
std::atomic<bool> g_freshRequested{false};
std::atomic<bool> g_exportRequested{false};
std::atomic<bool> g_nextGhostRequested{false};

float DistanceSquared(const game::Vec3& a, const game::Vec3& b) {
    float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return dx * dx + dy * dy + dz * dz;
}

// Don't connect the next point to the last one, and forget a half-seen blink.
void BreakTrail() {
    g_breakNext = true;
    g_blinkMoving = false;
    g_havePreviousFeet = false;
}

// --- Ghost files ---
// Ghosts are kept per mission: ghosts\<mission>\, best runs in ghosts\<mission>\best\ (paths.h).
// The folders are created when a file is written into them.
std::wstring GhostDir(int32_t mission) { return paths::GhostsDir(mission); }
std::wstring BestDir(int32_t mission) { return paths::GhostsDir(mission) + L"\\best"; }

std::string Narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) s.push_back(c < 128 ? char(c) : '_');
    return s;
}

std::string FileName(const std::wstring& path) {
    size_t slash = path.find_last_of(L'\\');
    return Narrow(slash == std::wstring::npos ? path : path.substr(slash + 1));
}

// File format (text): the header line, map= lines, an optional finish= line (mission time),
// points= and one line per point, then one blink= line per blink. Columns are listed in the
// file's comment lines. Readers skip lines they don't know and columns past the ones they
// expect, so older and newer builds can read each other's files.
bool WriteGhostFile(const std::wstring& path, const Track& track) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"w") || !f) return false;
    fprintf(f, "%s\n", kFileHeaderV2);
    for (const std::string& m : track.maps) fprintf(f, "map=%s\n", m.c_str());
    if (track.Completed()) fprintf(f, "finish=%.4f\n", track.finishTime);
    fprintf(f, "points=%zu\n# time x y z speed newSegment mapIndex camX camY camZ pitch yaw roll fov\n",
            track.points.size());
    for (const Point& p : track.points) {
        fprintf(f, "%.4f %.2f %.2f %.2f %.1f %d %d %.2f %.2f %.2f %d %d %d %.2f\n", p.time, p.position.x,
                p.position.y, p.position.z, p.speed, p.startsSegment ? 1 : 0, int(p.map), p.camera.x, p.camera.y,
                p.camera.z, int(p.view.pitch), int(p.view.yaw), int(p.view.roll), p.fov);
    }
    fprintf(f, "# blink= time startX startY startZ endX endY endZ mapIndex\n");
    for (const Blink& b : track.blinks) {
        fprintf(f, "blink=%.4f %.2f %.2f %.2f %.2f %.2f %.2f %d\n", b.time, b.start.x, b.start.y, b.start.z,
                b.end.x, b.end.y, b.end.z, int(b.map));
    }
    fclose(f);
    return true;
}

// Reads v1 (single map) and v2 (multi-map) ghost files. With `headerOnly`, stops after the maps.
bool ReadGhostFile(const std::wstring& path, Track& out, bool headerOnly) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"r") || !f) return false;
    out = Track{};
    char line[300];
    bool v1 = false, ok = false;
    if (fgets(line, sizeof(line), f)) {
        v1 = strncmp(line, kFileHeaderV1, strlen(kFileHeaderV1)) == 0;
        ok = v1 || strncmp(line, kFileHeaderV2, strlen(kFileHeaderV2)) == 0;
    }
    while (ok && fgets(line, sizeof(line), f)) {
        if (strncmp(line, "map=", 4) == 0) {
            std::string m = line + 4;
            while (!m.empty() && (m.back() == '\n' || m.back() == '\r')) m.pop_back();
            out.maps.push_back(m);
            continue;
        }
        if (strncmp(line, "finish=", 7) == 0) {
            out.finishTime = float(atof(line + 7));
            continue;
        }
        if (headerOnly) {
            if (strncmp(line, "points=", 7) == 0) break;
            continue;
        }
        if (strncmp(line, "blink=", 6) == 0) {
            Blink b{};
            int map = 0;
            if (sscanf_s(line + 6, "%f %f %f %f %f %f %f %d", &b.time, &b.start.x, &b.start.y, &b.start.z, &b.end.x,
                         &b.end.y, &b.end.z, &map) == 8 &&
                map >= 0 && size_t(map) < out.maps.size()) {
                b.map = uint16_t(map);
                out.blinks.push_back(b);
            }
            continue;
        }
        Point p{};
        int segment = 0, map = 0;
        int fields = sscanf_s(line, "%f %f %f %f %f %d %d %f %f %f %d %d %d %f", &p.time, &p.position.x,
                              &p.position.y, &p.position.z, &p.speed, &segment, &map, &p.camera.x, &p.camera.y,
                              &p.camera.z, &p.view.pitch, &p.view.yaw, &p.view.roll, &p.fov);
        if (fields >= 6) {
            p.startsSegment = segment != 0;
            p.map = uint16_t(v1 || fields < 7 ? 0 : map);
            if (fields < 14) {  // older file: no camera
                p.camera = {};
                p.view = {};
                p.fov = 0.f;
            }
            if (p.map < out.maps.size()) out.points.push_back(p);
        }
    }
    fclose(f);
    if (ok && !headerOnly) out.RebuildRuns();
    return ok && !out.maps.empty();
}

// Full paths of the *.ghost files in `dir` that pass through `map` (or, with `asStart`,
// start there), sorted by name. Only the headers are read.
std::vector<std::wstring> FindGhostFiles(const std::wstring& dir, const std::string& map, bool asStart) {
    std::vector<std::wstring> files;
    WIN32_FIND_DATAW found;
    HANDLE search = FindFirstFileW((dir + L"\\*.ghost").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            std::wstring path = dir + L"\\" + found.cFileName;
            Track header;
            if (ReadGhostFile(path, header, true) && (asStart ? header.maps.front() == map : header.HasMap(map))) {
                files.push_back(path);
            }
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
    std::sort(files.begin(), files.end());
    return files;
}

// --- Best runs ---
bool SameStart(const Track& t, const std::string& map, const game::Vec3& feet) {
    return !t.points.empty() && t.StartMap() == map &&
           DistanceSquared(t.StartPos(), feet) < kSameStartRadius * kSameStartRadius;
}

// Reads the mission's best-run files that start in `startMap`, once per session.
void LoadBestFiles(int32_t mission, const std::string& startMap) {
    if (startMap.empty() || !g_bestFilesRead.insert(std::to_string(mission) + "/" + startMap).second) return;
    for (const std::wstring& path : FindGhostFiles(BestDir(mission), startMap, true)) {
        auto track = std::make_shared<Track>();
        if (ReadGhostFile(path, *track, false) && track->Completed() && !track->points.empty()) {
            track->file = path;
            track->mission = mission;
            g_best.push_back(std::move(track));
        }
    }
}

// Your fastest completed run of `mission` from this starting point (and, if given, ending in
// `finishMap`).
std::shared_ptr<const Track> FindBest(int32_t mission, const std::string& startMap, const game::Vec3& startFeet,
                                      const std::string& finishMap) {
    LoadBestFiles(mission, startMap);
    std::shared_ptr<const Track> best;
    for (const auto& t : g_best) {
        if (t->mission != mission || !SameStart(*t, startMap, startFeet) ||
            (!finishMap.empty() && t->FinishMap() != finishMap)) {
            continue;
        }
        if (!best || t->finishTime < best->finishTime) best = t;
    }
    return best;
}

// The run just completed beats `previous` (or there wasn't one): keep it, and save it to
// ghosts\best\ right away, so it survives a crash during the next loading screen.
void SaveBest(const std::shared_ptr<const Track>& previous) {
    auto best = std::make_shared<Track>(g_current);  // a copy: g_current is kept until the next load
    game::Vec3 s = best->StartPos();
    wchar_t name[200];
    swprintf_s(name, L"%hs_%d_%d_to_%hs.ghost", best->StartMap().c_str(), int(s.x / 100.0f), int(s.y / 100.0f),
               best->FinishMap().c_str());
    paths::EnsureDir(BestDir(best->mission));
    best->file = BestDir(best->mission) + L"\\" + name;
    if (previous) {
        std::erase(g_best, previous);
        if (!previous->file.empty() && previous->file != best->file) DeleteFileW(previous->file.c_str());
    }
    if (WriteGhostFile(best->file, *best)) {
        LOG("Best run saved: %ls", best->file.c_str());
    } else {
        LOG("Couldn't save the best run to %ls", best->file.c_str());
    }
    g_best.push_back(std::move(best));
}

// --- Ghost choice ---
// Picks the ghost for an attempt that starts in `map` at `startFeet` (see trail.h for the rules).
void ChooseGhost(const std::string& map, const game::Vec3& startFeet) {
    g_ghost.reset();
    g_ghostLabel.clear();
    if (g_ghostMode == GhostMode::File && g_chosenFile && g_chosenFile->HasMap(map)) {
        g_ghost = g_chosenFile;
        g_ghostLabel = g_chosenFile->label;
        return;
    }
    if (g_ghostMode != GhostMode::LastAttempt) {
        if (auto best = FindBest(g_current.mission, map, startFeet, "")) {
            g_ghost = best;
            g_ghostLabel = "best run";
            return;
        }
    }
    for (const auto& t : g_finished) {
        if (t->StartMap() == map) {
            g_ghost = t;
            g_ghostLabel = "last attempt";
            return;
        }
    }
    for (const auto& t : g_finished) {
        if (t->HasMap(map)) {
            g_ghost = t;
            g_ghostLabel = "last attempt";
            return;
        }
    }
}

void ChooseGhostNow() { ChooseGhost(g_attemptRunning ? g_attemptStartMap : g_lastMap, g_attemptStartPos); }

void ScanGhostFiles() { g_ghostFiles = FindGhostFiles(GhostDir(game::CurrentMission()), g_lastMap, false); }

int CurrentChoice() {
    if (g_ghostMode == GhostMode::Auto) return 0;
    if (g_ghostMode == GhostMode::LastAttempt) return 1;
    for (size_t i = 0; i < g_ghostFiles.size(); ++i) {
        if (g_chosenFile && g_ghostFiles[i] == g_chosenFile->file) return int(i) + 2;
    }
    return -1;  // the chosen file doesn't pass through this map
}

std::vector<std::string> ChoiceNames() {
    std::vector<std::string> names{"Auto: best run, else last attempt", "Last attempt"};
    for (const std::wstring& path : g_ghostFiles) names.push_back(FileName(path));
    return names;
}

void Choose(int index) {
    if (index <= 0) {
        g_ghostMode = GhostMode::Auto;
        g_chosenFile.reset();
    } else if (index == 1) {
        g_ghostMode = GhostMode::LastAttempt;
        g_chosenFile.reset();
    } else if (size_t(index - 2) < g_ghostFiles.size()) {
        const std::wstring& path = g_ghostFiles[index - 2];
        auto track = std::make_shared<Track>();
        if (!ReadGhostFile(path, *track, false) || track->points.empty()) {
            overlay::Toast("Couldn't read the ghost file");
            return;
        }
        track->label = FileName(path);
        track->file = path;
        track->imported = true;
        g_chosenFile = std::move(track);
        g_ghostMode = GhostMode::File;
    }
    ChooseGhostNow();
    if (g_ghostMode == GhostMode::File) {  // you picked it: show it even if this attempt started elsewhere
        g_ghost = g_chosenFile;
        g_ghostLabel = g_chosenFile->label;
    }
}

// --- Attempts ---
void ResetAttempt() {
    g_current = Track{};
    g_attemptRunning = false;
    g_savesWrittenThisAttempt.clear();
    g_lastSplit.clear();
    BreakTrail();
}

void StartAttempt(const char* reason) {
    // Keep the finished attempt (unless it was just a blip) as the last one from its starting
    // map. Keeping one per map means finishing a mission and briefly entering the next one
    // doesn't throw away the mission you just completed.
    if (g_current.Seconds() > 0.5f) {
        auto finished = std::make_shared<Track>(std::move(g_current));
        std::string start = finished->StartMap();
        std::erase_if(g_finished, [&](const auto& t) { return t->StartMap() == start; });
        g_finished.insert(g_finished.begin(), std::move(finished));
        if (g_finished.size() > kMaxFinished) g_finished.pop_back();
    }
    ResetAttempt();
    LOG("New attempt (%s)", reason);
}

// A save was loaded (new player object). Part of the run, or a reset?
bool LoadIsReset(const game::PlayerSnapshot& p, const std::string& map) {
    // The game reads the save just before its loading screen (through Steam, devlog section 21),
    // and the loading screen then waits for a key as long as you like. So the read's age is taken
    // at the loading screen, or now if the read came after it (or the screen was missed).
    double readAge = (g_loadScreenAt > g_lastSaveReadAt ? g_loadScreenAt : timectl::RealSeconds()) - g_lastSaveReadAt;
    if (readAge < kSaveReadWindow && !g_lastSaveRead.empty()) {
        auto it = g_savesWrittenThisAttempt.find(g_lastSaveRead);
        if (it == g_savesWrittenThisAttempt.end()) {
            LOG("Load of %s: older than this attempt -> new attempt", g_lastSaveRead.c_str());
            return true;
        }
        // Saved during this attempt. Loaded right after saving = a trick that's part of the
        // route (QS/QL, autosave load); loaded much later = retrying from that save.
        double sinceSave = g_attemptTime - it->second;
        bool trick = sinceSave <= kTrickWindow;
        LOG("Load of %s, saved %.1f s ago in this attempt: %s", g_lastSaveRead.c_str(), sinceSave,
            trick ? "part of the run -> attempt continues" : "retry -> new attempt");
        return !trick;
    }
    // No save read seen: a load back to where the attempt started is a reset.
    bool backAtStart = map == g_attemptStartMap &&
                       DistanceSquared(p.Feet(), g_attemptStartPos) < kResetRadius * kResetRadius;
    LOG("Load (save file unknown): %s", backAtStart ? "back at attempt start -> new attempt" : "attempt continues");
    return backAtStart;
}

void OnMapEntered(const std::string& map) {
    // Split: compare with the ghost's entry into the same map (same occurrence).
    if (!g_ghost) return;
    int occurrence = 1;
    for (const Run& r : g_current.runs) {
        if (g_current.maps[r.map] == map) ++occurrence;
    }
    float ghostEntry = g_ghost->EntryTime(map, occurrence);
    if (ghostEntry < 0.f) return;
    float delta = float(g_attemptTime) - ghostEntry;
    char text[128];
    snprintf(text, sizeof(text), "%s  %+.2f s (%s)", map.c_str(), delta, delta <= 0.f ? "ahead" : "behind");
    g_lastSplit = text;
    overlay::Toast(text);
}

// The mission stats screen opened: the attempt's time stops here.
void CompleteMission() {
    g_current.finishTime = float(g_attemptTime);
    char text[200];
    int n = snprintf(text, sizeof(text), "Mission complete  %.2f s", g_current.finishTime);
    auto room = [&] { return n > 0 && size_t(n) < sizeof(text); };
    // Compare with the ghost only if it completed the same stretch: same start and final map.
    if (room() && g_ghost && g_ghost->Completed() && g_ghost->StartMap() == g_current.StartMap() &&
        g_ghost->FinishMap() == g_current.FinishMap()) {
        float delta = g_current.finishTime - g_ghost->finishTime;
        n += snprintf(text + n, sizeof(text) - n, "  %+.2f s (%s)", delta, delta <= 0.f ? "ahead" : "behind");
    }
    // Your best from this starting point?
    if (!g_current.points.empty()) {
        auto previous = FindBest(g_current.mission, g_current.StartMap(), g_current.StartPos(), g_current.FinishMap());
        if (!previous || g_current.finishTime < previous->finishTime) {
            SaveBest(previous);
            if (room()) n += snprintf(text + n, sizeof(text) - n, "  NEW BEST");
        }
    }
    g_lastSplit = text;
    overlay::Toast(text);
    LOG("%s, %zu blinks", text, g_current.blinks.size());
}

void LogBlink(const game::PlayerSnapshot& p) {
    const Blink& b = g_blink;
    float dx = b.end.x - b.start.x, dy = b.end.y - b.start.y, dz = b.end.z - b.start.z;
    // Research: is the game's m_OriginalActorLocation (pawn center) the same start point we measured?
    game::Vec3 startCenter{b.start.x, b.start.y, b.start.z + p.collisionHeight};
    LOG("Blink %zu: %.0f units (horizontal %.0f, height %+.0f), %.3f s, %d steps; "
        "m_OriginalActorLocation is %.0f units from our start",
        g_current.blinks.size(), std::sqrt(dx * dx + dy * dy + dz * dz), std::sqrt(dx * dx + dy * dy), dz,
        float(g_attemptTime) - b.time, p.blinkSteps, std::sqrt(DistanceSquared(startCenter, g_blinkOrigin)));
}

// Called every frame while recording.
void TrackBlink(const game::PlayerSnapshot& p, uint16_t map) {
    game::Vec3 feet = p.Feet();
    bool moving = p.blinkActive && p.blinkMode == game::kBlinkMove;
    // Underway: released and on the way, or just arrived. Mode 3 (cooldown after a
    // cancelled aim) isn't a blink.
    bool underway = moving || (p.blinkActive && p.blinkMode == game::kBlinkCooldown);
    if (underway && !g_blinkWasUnderway && g_havePreviousFeet && !g_blinkMoving) {
        // It starts where you stood last frame: by now the game may already have taken the first step.
        g_blinkMoving = true;
        g_blink = {g_previousFeet, {}, float(g_attemptTime), map};
        g_blinkOrigin = p.blinkOrigin;
    }
    if (g_blinkMoving && !moving) {
        // Arrived. If the whole move fit in one frame, that's the same frame it started.
        g_blinkMoving = false;
        g_blink.end = feet;
        if (g_current.blinks.size() < kMaxBlinks) g_current.blinks.push_back(g_blink);
        LogBlink(p);
    }
    g_blinkWasUnderway = underway;
    g_previousFeet = feet;
    g_havePreviousFeet = true;
}

void Export() {
    // Which attempt: on the stats screen, the one you just completed; otherwise the last one
    // you finished (e.g. the mission you completed before this one); if there's none yet, the
    // one in progress.
    const Track* track = nullptr;
    if (g_current.Completed() && !g_current.points.empty()) {
        track = &g_current;
    } else if (!g_finished.empty()) {
        track = g_finished.front().get();
    } else if (!g_current.points.empty()) {
        track = &g_current;
    } else {
        overlay::Toast("Nothing to export yet");
        return;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[200];
    swprintf_s(name, L"%hs_%04d%02d%02d-%02d%02d%02d_%.1fs%hs.ghost", track->StartMap().c_str(), t.wYear,
               t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
               track->Completed() ? track->finishTime : track->Seconds(), track->Completed() ? "_complete" : "");
    paths::EnsureDir(GhostDir(track->mission));
    std::wstring path = GhostDir(track->mission) + L"\\" + name;
    if (!WriteGhostFile(path, *track)) {
        overlay::Toast("Couldn't write the ghost file");
        return;
    }
    LOG("Ghost exported: %ls", path.c_str());
    overlay::Toast(("Ghost saved: " + Narrow(name)).c_str());
}

// --- Drawing ---
// Blue when slow, through green and yellow, to red at 2000 units/s and above.
ImU32 SpeedColor(float speed) {
    float t = std::clamp(speed / 2000.0f, 0.0f, 1.0f);
    float r, g, b;
    ImGui::ColorConvertHSVtoRGB(0.66f * (1.0f - t), 0.85f, 1.0f, r, g, b);
    return IM_COL32(int(r * 255), int(g * 255), int(b * 255), 230);
}

// A color between `a` (t = 0) and `b` (t = 1), mixing each channel (red, green, blue, alpha).
ImU32 Mix(ImU32 a, ImU32 b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    ImU32 out = 0;
    for (int shift : {IM_COL32_R_SHIFT, IM_COL32_G_SHIFT, IM_COL32_B_SHIFT, IM_COL32_A_SHIFT}) {
        float ca = float((a >> shift) & 0xFF), cb = float((b >> shift) & 0xFF);
        out |= ImU32(ca + (cb - ca) * t + 0.5f) << shift;
    }
    return out;
}

// The ghost's point at run time `time` (interpolated within a run).
const Point* GhostPointAt(const Track& ghost, float time, game::Vec3& position) {
    const auto& pts = ghost.points;
    if (pts.empty() || time > pts.back().time) return nullptr;
    auto it = std::lower_bound(pts.begin(), pts.end(), time, [](const Point& p, float t) { return p.time < t; });
    if (it == pts.begin() || it->startsSegment || (it - 1)->map != it->map) {
        position = it->position;
        return &*it;
    }
    const Point& b = *it;
    const Point& a = *(it - 1);
    float f = (b.time > a.time) ? (time - a.time) / (b.time - a.time) : 0.0f;
    position = {a.position.x + (b.position.x - a.position.x) * f, a.position.y + (b.position.y - a.position.y) * f,
                a.position.z + (b.position.z - a.position.z) * f};
    return &b;
}

template <class ColorFn>
void DrawTrack(ImDrawList* draw, const world::Camera& cam, const game::Vec3& viewer, const Track& track,
               const std::string& map, ColorFn color, float thickness) {
    const float maxDistance2 = kDrawDistance * kDrawDistance;
    constexpr float kMinScreenStep = 3.0f;  // pixels
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    auto mapIt = std::find(track.maps.begin(), track.maps.end(), map);
    if (mapIt == track.maps.end()) return;
    uint16_t mapIndex = uint16_t(mapIt - track.maps.begin());
    for (const Chunk& chunk : track.chunks) {
        if (chunk.map != mapIndex) continue;
        // How far the viewer is from the chunk's box (0 inside it).
        float dx = std::max({chunk.low.x - viewer.x, 0.0f, viewer.x - chunk.high.x});
        float dy = std::max({chunk.low.y - viewer.y, 0.0f, viewer.y - chunk.high.y});
        float dz = std::max({chunk.low.z - viewer.z, 0.0f, viewer.z - chunk.high.z});
        if (dx * dx + dy * dy + dz * dz > maxDistance2) continue;
        // The whole box behind the camera? Its farthest point along the view direction is the
        // center's distance plus the half sizes weighted by how much each axis points forward.
        game::Vec3 center{(chunk.low.x + chunk.high.x) * 0.5f, (chunk.low.y + chunk.high.y) * 0.5f,
                          (chunk.low.z + chunk.high.z) * 0.5f};
        float ahead = (center.x - cam.location.x) * cam.forward.x + (center.y - cam.location.y) * cam.forward.y +
                      (center.z - cam.location.z) * cam.forward.z +
                      (chunk.high.x - chunk.low.x) * 0.5f * std::fabs(cam.forward.x) +
                      (chunk.high.y - chunk.low.y) * 0.5f * std::fabs(cam.forward.y) +
                      (chunk.high.z - chunk.low.z) * 0.5f * std::fabs(cam.forward.z);
        if (ahead < 1.0f) continue;
        // Points 1/60 s apart are often only a pixel or two apart on screen, and each line costs
        // ImGui the same however short it is. So a line goes from the last point drawn (the
        // anchor) to the first point at least kMinScreenStep pixels away from it; the points in
        // between are passed over. Lines entirely off one side of the screen are skipped.
        const Point* anchor = nullptr;
        ImVec2 anchorScreen;
        bool anchorInFront = false;
        for (size_t i = chunk.begin + (chunk.startsRun ? 1 : 0); i < chunk.end; ++i) {
            const Point& a = track.points[i - 1];
            const Point& b = track.points[i];
            if (b.startsSegment || (DistanceSquared(a.position, viewer) > maxDistance2 &&
                                    DistanceSquared(b.position, viewer) > maxDistance2)) {
                anchor = nullptr;  // no line here: start over at the next point
                continue;
            }
            if (!anchor) {
                anchor = &a;
                anchorInFront = world::Project(cam, a.position, anchorScreen);
            }
            ImVec2 screen;
            bool inFront = world::Project(cam, b.position, screen);
            if (anchorInFront && inFront) {
                float sx = screen.x - anchorScreen.x, sy = screen.y - anchorScreen.y;
                if (sx * sx + sy * sy < kMinScreenStep * kMinScreenStep && i + 1 < chunk.end) continue;
                bool offScreen = (screen.x < 0 && anchorScreen.x < 0) || (screen.y < 0 && anchorScreen.y < 0) ||
                                 (screen.x > display.x && anchorScreen.x > display.x) ||
                                 (screen.y > display.y && anchorScreen.y > display.y);
                if (!offScreen) draw->AddLine(anchorScreen, screen, color(b), thickness);
            } else if (anchorInFront || inFront) {
                // One end is behind the camera: world::Line cuts the line at the camera's near plane.
                world::Line(draw, cam, anchor->position, b.position, color(b), thickness);
            }  // both ends behind the camera: nothing to see
            anchor = &b;
            anchorScreen = screen;
            anchorInFront = inFront;
        }
    }
}

// Each blink: a small takeoff ring, a bigger landing ring, and an arrow from one to the other.
void DrawBlinks(ImDrawList* draw, const world::Camera& cam, const game::Vec3& viewer, const Track& track,
                const std::string& map, ImU32 takeoff, ImU32 landing, float thickness) {
    const float maxDistance2 = kDrawDistance * kDrawDistance;
    for (const Blink& b : track.blinks) {
        if (track.maps[b.map] != map) continue;
        if (DistanceSquared(b.start, viewer) > maxDistance2 && DistanceSquared(b.end, viewer) > maxDistance2) {
            continue;
        }
        world::GroundCircle(draw, cam, b.start, kBlinkStartRing, takeoff, thickness);
        world::GroundCircle(draw, cam, b.end, kBlinkEndRing, landing, thickness);
        world::Arrow(draw, cam, b.start, b.end, landing, thickness, kBlinkArrowHead);
    }
}

ImVec4 TextColor(ImU32 color) {
    ImVec4 c = ImGui::ColorConvertU32ToFloat4(color);
    c.w = 1.0f;  // full opacity, so the legend is readable
    return c;
}

}  // namespace

void Update(const game::PlayerSnapshot& p, const std::string& map, const Screens& screens, double gameSeconds) {
    double dt = g_lastGameSeconds < 0.0 ? 0.0 : gameSeconds - g_lastGameSeconds;
    g_lastGameSeconds = gameSeconds;
    if (dt < 0.0 || dt > 1.0) dt = 0.0;  // ignore odd jumps (e.g. after unloading slow motion)
    if (screens.pauseMenu && g_pauseWithMenu) dt = 0.0;  // the game is paused: so is run time

    // Save file activity since the last frame. A save written between attempts (e.g. an
    // autosave while the next mission loads) counts as made at the start of the next one.
    static std::vector<savefiles::Event> events;
    savefiles::TakeEvents(events);
    for (const auto& e : events) {
        if (e.write) {
            g_savesWrittenThisAttempt[e.file] = g_attemptRunning ? g_attemptTime : 0.0;
        } else {
            g_lastSaveRead = e.file;
            g_lastSaveReadAt = timectl::RealSeconds();
        }
    }

    if (!screens.loading && !map.empty()) g_lastMap = map;
    if (g_freshRequested.exchange(false)) {
        ResetAttempt();
        std::erase_if(g_finished, [](const auto& t) { return t->HasMap(g_lastMap); });
        ChooseGhostNow();
    }
    if (g_newAttemptRequested.exchange(false)) StartAttempt("requested");
    if (g_exportRequested.exchange(false)) Export();
    if (g_nextGhostRequested.exchange(false)) {
        ScanGhostFiles();
        int next = (CurrentChoice() + 1) % int(2 + g_ghostFiles.size());
        Choose(next);
        overlay::Toast(("Ghost: " + ChoiceNames()[size_t(next)]).c_str());
    }

    // Mission end. LiveSplit.Dishonored splits the moment the stats screen opens, so that's
    // where the attempt's time stops. The attempt is closed when the next mission starts
    // loading, and the next mission gets a new one.
    if (screens.missionStats != g_statsWasOpen) {
        LOG("Mission stats screen %s", screens.missionStats ? "opened" : "closed");
        if (screens.missionStats && g_attemptRunning && !g_current.Completed()) CompleteMission();
        g_statsWasOpen = screens.missionStats;
    }
    if (screens.loading && g_current.Completed()) StartAttempt("mission complete");

    static bool wasLoading = false;
    if (screens.loading && !wasLoading) g_loadScreenAt = timectl::RealSeconds();
    wasLoading = screens.loading;
    if (!p.valid || screens.loading) {
        BreakTrail();
        return;
    }
    // A new player object means a save was loaded (a map transition keeps the same one).
    if (g_lastPawn != 0 && p.pawn != g_lastPawn) g_pendingLoadDecision = true;
    g_lastPawn = p.pawn;
    if (g_pendingLoadDecision) {
        g_pendingLoadDecision = false;
        BreakTrail();  // if the attempt continues, don't draw a line across the jump
        if (g_attemptRunning) {
            if (g_current.Completed()) {
                StartAttempt("mission complete");  // in case the loading screen went unseen
            } else if (LoadIsReset(p, map)) {
                StartAttempt("save loaded");
            }
        }
        g_lastSaveRead.clear();
    }

    if (!g_attemptRunning) {
        g_attemptRunning = true;
        g_attemptTime = 0.0;
        g_nextSampleTime = 0.0;
        g_attemptStartMap = map;
        g_attemptStartPos = p.Feet();
        g_current.mission = game::CurrentMission();  // which ghosts folder this attempt belongs to
        g_runMap.clear();
        ChooseGhost(map, g_attemptStartPos);
        dt = 0.0;
    }
    if (g_current.Completed()) return;  // the mission is over: time stays at the finish
    g_attemptTime += dt;

    if (map != g_runMap) {
        if (!g_runMap.empty()) OnMapEntered(map);
        g_runMap = map;
        g_breakNext = true;
        g_nextSampleTime = g_attemptTime;  // sample the entry point right away
    }
    uint16_t mapIndex = g_current.MapIndex(map);
    TrackBlink(p, mapIndex);

    if (g_attemptTime < g_nextSampleTime) return;
    g_nextSampleTime = g_attemptTime + kSampleInterval;
    if (g_current.points.size() >= kMaxPoints) return;

    Point point{};
    point.position = p.Feet();
    point.time = float(g_attemptTime);
    point.speed = std::sqrt(p.velocity.x * p.velocity.x + p.velocity.y * p.velocity.y + p.velocity.z * p.velocity.z);
    point.map = mapIndex;
    point.startsSegment = g_breakNext;
    point.camera = p.view.location;
    point.view = p.view.rotation;
    point.fov = p.view.valid ? p.view.fov : 0.f;
    if (!g_current.points.empty() && g_current.points.back().map == point.map &&
        DistanceSquared(point.position, g_current.points.back().position) > kTeleportDistance * kTeleportDistance) {
        point.startsSegment = true;
    }
    g_current.Add(point);
    g_breakNext = false;
}

void Draw(ImDrawList* draw, const world::Camera& cam, const game::Vec3& viewer, const std::string& map) {
    if (!cam.valid) return;
    // Two separate switches: the trail (path lines and the ghost dot) and the blink markers.
    bool lines = g_visible, blinks = g_showBlinks;
    if (g_ghost) {
        const Track& ghost = *g_ghost;
        float total = std::max(ghost.Seconds(), 0.001f);
        if (lines) {
            DrawTrack(draw, cam, viewer, ghost, map,
                      [total](const Point& p) { return Mix(kGhostEarlyColor, kGhostLateColor, p.time / total); },
                      2.0f);
        }
        if (blinks) DrawBlinks(draw, cam, viewer, ghost, map, kGhostTakeoffColor, kGhostLandingColor, 1.5f);
    }
    if (lines) DrawTrack(draw, cam, viewer, g_current, map, [](const Point& p) { return SpeedColor(p.speed); }, 3.0f);
    if (blinks) DrawBlinks(draw, cam, viewer, g_current, map, kTakeoffColor, kLandingColor, 2.5f);

    // The ghost dot: where the ghost was at this run time, if that's in this map.
    if (!lines || !g_ghost || !g_attemptRunning) return;
    game::Vec3 ghostNow;
    ImVec2 screen;
    const Point* at = GhostPointAt(*g_ghost, float(g_attemptTime), ghostNow);
    if (at && g_ghost->maps[at->map] == map && world::Project(cam, ghostNow, screen)) {
        draw->AddCircleFilled(screen, 7.0f, kGhostDotColor);
        draw->AddCircle(screen, 7.0f, IM_COL32(0, 0, 0, 200), 0, 2.0f);
        draw->AddText(ImVec2(screen.x + 10.0f, screen.y - 8.0f), IM_COL32(220, 190, 255, 255), "ghost");
    }
}

// Moves the *.ghost files in `from` into the mission folders (plus `sub`), by their start map.
int MoveGhosts(const std::wstring& from, const wchar_t* sub) {
    int moved = 0;
    WIN32_FIND_DATAW found;
    HANDLE search = FindFirstFileW((from + L"\\*.ghost").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return 0;
    do {
        std::wstring file = from + L"\\" + found.cFileName;
        Track header;
        if (!ReadGhostFile(file, header, true)) continue;
        std::wstring dir = paths::GhostsDir(game::MissionOfMap(header.maps.front())) + sub;
        if (paths::EnsureDir(dir) && MoveFileW(file.c_str(), (dir + L"\\" + found.cFileName).c_str())) ++moved;
    } while (FindNextFileW(search, &found));
    FindClose(search);
    return moved;
}

void NewAttempt() { g_newAttemptRequested = true; }
void StartFresh() { g_freshRequested = true; }
void ExportGhost() { g_exportRequested = true; }
void NextGhost() { g_nextGhostRequested = true; }
void MoveOldFiles() {
    // Ghosts from before the mission folders: ghosts\*.ghost and ghosts\best\*.ghost. Their start
    // map decides the mission; hub maps (several missions) go to "Other".
    std::wstring root = paths::DataDir() + L"\\ghosts";
    int moved = MoveGhosts(root, L"") + MoveGhosts(root + L"\\best", L"\\best");
    RemoveDirectoryW((root + L"\\best").c_str());  // only works if it's empty now
    if (moved) LOG("Moved %d ghost files into mission folders", moved);
}

void LoadSettings() {
    g_visible = settings::GetBool(L"Trail", L"Show", true);
    g_showBlinks = settings::GetBool(L"Trail", L"ShowBlinks", true);
    g_pauseWithMenu = settings::GetBool(L"Trail", L"PauseWithMenu", true);
}
// The toggles remember their state for the next time TAShonored is loaded.
void Toggle() {
    g_visible = !g_visible;
    settings::SetBool(L"Trail", L"Show", g_visible);
}
void ToggleBlinks() {
    g_showBlinks = !g_showBlinks;
    settings::SetBool(L"Trail", L"ShowBlinks", g_showBlinks);
}
bool Visible() { return g_visible; }
bool BlinksVisible() { return g_showBlinks; }
bool PauseWithMenu() { return g_pauseWithMenu; }
void SetPauseWithMenu(bool on) {
    g_pauseWithMenu = on;
    settings::SetBool(L"Trail", L"PauseWithMenu", on);
}
std::string LastSplit() { return g_lastSplit; }

std::vector<std::string> GhostChoices(bool rescan) {
    if (rescan) ScanGhostFiles();
    return ChoiceNames();
}
int SelectedGhostChoice() { return CurrentChoice(); }
void SelectGhostChoice(int index) { Choose(index); }

void DrawLegend() {
    ImGui::TextDisabled("blink");
    ImGui::SameLine();
    ImGui::TextColored(TextColor(kTakeoffColor), "takeoff");
    ImGui::SameLine();
    ImGui::TextColored(TextColor(kLandingColor), "landing");
    ImGui::SameLine();
    ImGui::TextDisabled("  ghost");
    ImGui::SameLine();
    ImGui::TextColored(TextColor(kGhostEarlyColor), "early");
    ImGui::SameLine();
    ImGui::TextDisabled("->");
    ImGui::SameLine();
    ImGui::TextColored(TextColor(kGhostLateColor), "late");
}

AttemptInfo Attempt() {
    AttemptInfo info;
    info.seconds = g_attemptRunning ? float(g_attemptTime) : 0.0f;
    info.blinks = int(g_current.blinks.size());
    info.complete = g_current.Completed();
    return info;
}

GhostInfo Ghost() {
    GhostInfo info;
    if (!g_ghost) return info;
    const Track& ghost = *g_ghost;
    info.present = !ghost.points.empty() && ghost.HasMap(g_lastMap);
    info.imported = ghost.imported;
    info.complete = ghost.Completed();
    info.label = g_ghostLabel;
    info.seconds = ghost.Completed() ? ghost.finishTime : ghost.Seconds();
    game::Vec3 unused;
    if (const Point* at = g_attemptRunning ? GhostPointAt(ghost, float(g_attemptTime), unused) : nullptr) {
        info.mapNow = ghost.maps[at->map];
    } else {
        info.finished = g_attemptRunning && !ghost.points.empty();
    }
    return info;
}

}  // namespace tas::trail
