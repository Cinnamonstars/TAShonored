#include "kismet.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "game.h"
#include "log.h"
#include "time_control.h"

namespace tas::kismet {
namespace {

// Field offsets (1.2), from the reflection dump:
constexpr uint32_t kGeneratedEvents = 0x230;    // Actor.GeneratedEvents: TArray<SequenceEvent*>
constexpr uint32_t kParentSequence = 0x3C;      // SequenceObject.ParentSequence (the script it's in)
constexpr uint32_t kOutputLinks = 0xAC;         // SequenceOp.OutputLinks: TArray<SeqOpOutputLink>
constexpr uint32_t kOutputLinkSize = 0x38;      // SeqOpOutputLink: Links (TArray) +0, flags +0x18
constexpr uint32_t kOutputLinkFlags = 0x18;     //   bDisabled 0x2: this output never fires
constexpr uint32_t kInputLinkSize = 0x8;        // SeqOpOutputInputLink: LinkedOp +0, InputLinkIdx +4
constexpr uint32_t kSequenceObjects = 0xE4;     // Sequence.SequenceObjects: everything in that script
constexpr uint32_t kTriggerCount = 0xF8;        // SequenceEvent.TriggerCount: how often it fired
constexpr uint32_t kMaxTriggerCount = 0xFC;     // SequenceEvent.MaxTriggerCount (0 = no limit)
constexpr uint32_t kEventFlags = 0x104;         // SequenceEvent: bEnabled 0x1
constexpr uint32_t kMainLevelName = 0x108;      // SeqAct_PrepareMapChange.MainLevelName (FName)
constexpr uint32_t kRemoteActivateName = 0xFC;  // SeqAct_ActivateRemoteEvent.EventName (FName)
constexpr uint32_t kRemoteEventName = 0x110;    // SeqEvent_RemoteEvent.EventName (FName)
constexpr uint32_t kConsoleCommand = 0xF8;      // SeqAct_ConsoleCommand.Command (FString)
constexpr uint32_t kConsoleCommands = 0x104;    // SeqAct_ConsoleCommand.Commands (TArray<FString>)

constexpr int kMaxDepth = 300;           // ops in one chain; deeper is cut off (and the stack stays small)
constexpr size_t kMaxScriptObjects = 300000;
constexpr int kMaxResearchLines = 20;    // per load, for the "not drawn" research lines

// What an op does, as far as map changes are concerned. Found by walking up its class chain.
enum class Op : uint8_t {
    Plain,              // anything else: only its outputs matter
    Sequence,           // a script inside a script: entered through its SequenceActivated events
    PrepareMapChange,   // starts loading a map in the background (MainLevelName)
    CommitMapChange,    // switches to the prepared map
    MissionEnd,         // DisSeqAct_NotifyMissionEnd / DisSeqAct_ShowMissionStats
    RemoteActivate,     // fires every SeqEvent_RemoteEvent with its name, in any loaded level
    RemoteEvent,
    SequenceActivated,  // a script's input
    FinishSequence,     // a script's output: continues in the script's own outputs
    ConsoleCommand,     // runs console commands ("open <map>" would change the map)
    UsedEvent,          // the player used the actor (SeqEvent_Used, DisSeqEvent_Used / _Interact), or
                        // picked a conversation choice (DisSeqEvent_DialogOutputs: Samuel's "let's go")
};

struct ClassInfo {
    Op op = Op::Plain;
    std::string name;  // the class's own name, e.g. "SeqAct_Delay"
};

// What a chain leads to, as short tokens: "M:<map>" PrepareMapChange, "C" CommitMapChange,
// "E" mission end, "O:<map>" a console "open". Sorted, no duplicates.
using Tokens = std::vector<std::string>;

struct Stats {
    uint32_t actors = 0, mapChanges = 0, ops = 0, scripts = 0, remoteEvents = 0;
    double seconds = 0.0;
    std::map<std::string, uint32_t> interesting;  // op classes worth a look (see NoteInteresting)
    int researchLines = 0;
};

// Classes are never unloaded, so this one is kept across loads.
std::unordered_map<uintptr_t, ClassInfo> g_classes;
// Everything below is per load (Reset()):
std::unordered_map<uintptr_t, Tokens> g_memo;   // op -> what its chain leads to
std::unordered_set<uintptr_t> g_onPath;         // ops on the chain being followed right now
std::unordered_map<uintptr_t, std::vector<std::string>> g_rootPrepares;  // root script -> maps it prepares
std::unordered_map<uint64_t, std::vector<uintptr_t>> g_remoteEvents;     // remote event name -> events
std::unordered_set<uintptr_t> g_actorsSeen;     // actors whose script was looked for (AddRoots)
Stats g_stats;

struct Array {
    uintptr_t data = 0;
    int32_t count = 0;
};

// A TArray is (data pointer, count, capacity). False if it can't be read or looks wrong.
bool ReadArray(uintptr_t at, Array& out, int32_t max) {
    return game::ReadMemory(at, &out, sizeof(out)) && out.count >= 0 && out.count <= max && (out.count == 0 || out.data);
}

std::vector<uintptr_t> ReadPointers(uintptr_t at, int32_t max) {
    Array a;
    std::vector<uintptr_t> out;
    if (!ReadArray(at, a, max) || a.count == 0) return out;
    out.resize(size_t(a.count));
    if (!game::ReadMemory(a.data, out.data(), sizeof(uintptr_t) * out.size())) out.clear();
    std::erase(out, uintptr_t(0));
    return out;
}

// An FString is a TArray of wide characters, ending in 0. Non-ASCII characters become '?'.
std::string ReadFString(uintptr_t at) {
    Array a;
    if (!ReadArray(at, a, 1024) || a.count <= 1) return {};
    std::wstring wide(size_t(a.count), L'\0');
    if (!game::ReadMemory(a.data, wide.data(), sizeof(wchar_t) * wide.size())) return {};
    std::string text;
    for (wchar_t c : wide) {
        if (!c) break;
        text.push_back(c < 128 ? char(c) : '?');
    }
    return text;
}

// An FName is (index into the name table, number suffix). As one key for maps.
uint64_t ReadNameKey(uintptr_t at) {
    uint64_t key = 0;
    return game::ReadValue(at, key) ? key : 0;
}

std::string Lower(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

ClassInfo InfoOf(uintptr_t cls) {
    if (!cls) return {};
    if (auto found = g_classes.find(cls); found != g_classes.end()) return found->second;
    ClassInfo info;
    info.name = game::ObjectName(cls);
    static const std::pair<const char*, Op> kKnown[] = {
        {"Sequence", Op::Sequence},
        {"SeqAct_PrepareMapChange", Op::PrepareMapChange},
        {"SeqAct_CommitMapChange", Op::CommitMapChange},
        {"DisSeqAct_NotifyMissionEnd", Op::MissionEnd},
        {"DisSeqAct_ShowMissionStats", Op::MissionEnd},
        {"SeqAct_ActivateRemoteEvent", Op::RemoteActivate},
        {"SeqEvent_RemoteEvent", Op::RemoteEvent},
        {"SeqEvent_SequenceActivated", Op::SequenceActivated},
        {"SeqAct_FinishSequence", Op::FinishSequence},
        {"SeqAct_ConsoleCommand", Op::ConsoleCommand},
        {"SeqEvent_Used", Op::UsedEvent},
        {"DisSeqEvent_Used", Op::UsedEvent},
        {"DisSeqEvent_Interact", Op::UsedEvent},
        {"DisSeqEvent_DialogOutputs", Op::UsedEvent},
    };
    // From the class up through the classes it extends: the first known name decides
    // (a subclass of SeqAct_PrepareMapChange still prepares a map change).
    bool decided = false;
    uintptr_t c = cls;
    for (int depth = 0; c && depth < 32 && !decided; ++depth, c = game::SuperClass(c)) {
        std::string name = game::ObjectName(c);
        if (name == "SequenceOp" || name == "SequenceObject" || name == "Object") break;
        for (const auto& [known, op] : kKnown) {
            if (name == known) {
                info.op = op;
                decided = true;
                break;
            }
        }
    }
    if (g_classes.size() > 4096) g_classes.clear();
    g_classes.emplace(cls, info);
    return info;
}

// Op classes whose names hint at loading or travel, counted for the log: a map change might be
// done by one this file doesn't know yet.
void NoteInteresting(const std::string& className) {
    std::string name = Lower(className);
    for (const char* word : {"map", "level", "travel", "mission", "console", "streaming", "chapter"}) {
        if (name.find(word) != std::string::npos) {
            ++g_stats.interesting[className];
            return;
        }
    }
}

void AddToken(Tokens& tokens, const std::string& token) {
    auto at = std::lower_bound(tokens.begin(), tokens.end(), token);
    if (at == tokens.end() || *at != token) tokens.insert(at, token);
}

// The script an op belongs to, all the way up (each level has one at the top).
uintptr_t RootOf(uintptr_t op) {
    uintptr_t current = op;
    for (int depth = 0; depth < 64; ++depth) {
        uintptr_t parent = 0;
        if (!game::ReadValue(current + kParentSequence, parent) || !parent) return current;
        current = parent;
    }
    return current;
}

// Indexes a level's script: its remote events by name, and the maps it prepares. The script
// and the scripts inside it are walked through SequenceObjects.
void IndexRoot(uintptr_t root) {
    std::vector<std::string>& prepares = g_rootPrepares[root];
    std::vector<uintptr_t> scripts{root};
    std::unordered_set<uintptr_t> seen{root};
    size_t objects = 0;
    while (!scripts.empty() && objects < kMaxScriptObjects) {
        uintptr_t script = scripts.back();
        scripts.pop_back();
        ++g_stats.scripts;
        for (uintptr_t object : ReadPointers(script + kSequenceObjects, 100000)) {
            ++objects;
            switch (InfoOf(game::ObjectClass(object)).op) {
                case Op::Sequence:
                    if (seen.insert(object).second) scripts.push_back(object);
                    break;
                case Op::RemoteEvent:
                    if (uint64_t key = ReadNameKey(object + kRemoteEventName)) {
                        g_remoteEvents[key].push_back(object);
                        ++g_stats.remoteEvents;
                    }
                    break;
                case Op::PrepareMapChange: {
                    int32_t name = -1;
                    std::string map = game::ReadValue(object + kMainLevelName, name) ? game::NameText(name) : "";
                    if (!map.empty() && std::find(prepares.begin(), prepares.end(), map) == prepares.end()) {
                        prepares.push_back(map);
                    }
                    break;
                }
                default: break;
            }
        }
    }
}

// The ops an op's outputs are wired to (outputs switched off in the editor are left out).
void AddOutputTargets(uintptr_t op, std::vector<uintptr_t>& out) {
    Array outputs;
    if (!ReadArray(op + kOutputLinks, outputs, 256)) return;
    for (int32_t i = 0; i < outputs.count; ++i) {
        uintptr_t output = outputs.data + uintptr_t(i) * kOutputLinkSize;
        uint32_t flags = 0;
        if (game::ReadValue(output + kOutputLinkFlags, flags) && (flags & 0x2)) continue;
        Array links;
        if (!ReadArray(output, links, 256)) continue;
        for (int32_t j = 0; j < links.count; ++j) {
            uintptr_t target = 0;
            if (game::ReadValue(links.data + uintptr_t(j) * kInputLinkSize, target) && target) out.push_back(target);
        }
    }
}

// What firing this op can lead to: depth-first through everything it's wired to. The answer is
// kept per op, so ops shared by many chains are only followed once. An op that's already on the
// chain being followed (a loop) counts as leading nowhere; an op reached through a loop may get a
// partial answer that way, which is fine for a highlight.
Tokens Visit(uintptr_t op, int depth) {
    if (!op || depth > kMaxDepth) return {};
    if (auto found = g_memo.find(op); found != g_memo.end()) return found->second;
    if (!g_onPath.insert(op).second) return {};
    ++g_stats.ops;
    ClassInfo info = InfoOf(game::ObjectClass(op));
    NoteInteresting(info.name);
    Tokens tokens;
    std::vector<uintptr_t> next;
    switch (info.op) {
        case Op::PrepareMapChange: {
            int32_t name = -1;
            std::string map = game::ReadValue(op + kMainLevelName, name) ? game::NameText(name) : "";
            AddToken(tokens, "M:" + (map.empty() ? std::string("?") : map));
            break;
        }
        case Op::CommitMapChange: AddToken(tokens, "C"); break;
        case Op::MissionEnd: AddToken(tokens, "E"); break;
        case Op::ConsoleCommand: {
            std::vector<std::string> commands{ReadFString(op + kConsoleCommand)};
            Array list;
            if (ReadArray(op + kConsoleCommands, list, 64)) {
                for (int32_t i = 0; i < list.count; ++i) commands.push_back(ReadFString(list.data + uintptr_t(i) * 12));
            }
            for (const std::string& command : commands) {
                std::string lower = Lower(command);
                for (const char* verb : {"open ", "travel ", "servertravel "}) {
                    if (lower.rfind(verb, 0) == 0) {
                        std::string map = command.substr(std::strlen(verb));
                        map = map.substr(0, map.find_first_of(" ?"));
                        AddToken(tokens, "O:" + map);
                    }
                }
            }
            break;
        }
        case Op::RemoteActivate:
            if (auto found = g_remoteEvents.find(ReadNameKey(op + kRemoteActivateName)); found != g_remoteEvents.end()) {
                next.insert(next.end(), found->second.begin(), found->second.end());
            }
            break;
        case Op::Sequence:
            // Into the script: its inputs are SequenceActivated events. Its own outputs fire when
            // a FinishSequence inside is reached, so they're followed from there.
            for (uintptr_t object : ReadPointers(op + kSequenceObjects, 100000)) {
                if (InfoOf(game::ObjectClass(object)).op == Op::SequenceActivated) next.push_back(object);
            }
            break;
        case Op::FinishSequence: {
            uintptr_t script = 0;
            if (game::ReadValue(op + kParentSequence, script) && script) AddOutputTargets(script, next);
            break;
        }
        default: break;
    }
    if (info.op != Op::Sequence) AddOutputTargets(op, next);
    for (uintptr_t target : next) {
        for (const std::string& token : Visit(target, depth + 1)) AddToken(tokens, token);
    }
    g_onPath.erase(op);
    g_memo[op] = tokens;
    return tokens;
}

// Tokens -> the label: "L_PrsnSewer_P", "mission end, L_Pub_Day_P"... A commit without a
// prepare in the same chain (the map was prepared earlier, e.g. when the level started) takes
// the map its script prepares, if there's exactly one.
std::string Describe(const Tokens& tokens, uintptr_t event) {
    std::vector<std::string> prepared, opened, parts;
    bool commit = false, missionEnd = false;
    for (const std::string& t : tokens) {
        if (t == "C") commit = true;
        else if (t == "E") missionEnd = true;
        else if (t.rfind("M:", 0) == 0) prepared.push_back(t.substr(2));
        else if (t.rfind("O:", 0) == 0) opened.push_back(t.substr(2));
    }
    if (missionEnd) parts.push_back("mission end");
    if (commit) {
        if (prepared.empty()) {
            if (auto found = g_rootPrepares.find(RootOf(event)); found != g_rootPrepares.end() && found->second.size() == 1) {
                prepared = found->second;
            }
        }
        if (prepared.empty()) parts.push_back("map change");
        parts.insert(parts.end(), prepared.begin(), prepared.end());
    } else {
        // Only prepared here: the map starts loading, but the switch happens somewhere else.
        for (const std::string& map : prepared) parts.push_back(map + " (prepared only)");
    }
    parts.insert(parts.end(), opened.begin(), opened.end());
    // The same map can come twice (prepared and opened, or names that differ only in case).
    std::vector<std::string> seen;
    std::string text;
    for (const std::string& part : parts) {
        if (std::find(seen.begin(), seen.end(), Lower(part)) != seen.end()) continue;
        seen.push_back(Lower(part));
        text += (text.empty() ? "" : ", ") + part;
    }
    return text;
}

}  // namespace

bool HasEvents(uintptr_t actor) {
    Array events;
    return actor && ReadArray(actor + kGeneratedEvents, events, 256) && events.count > 0;
}

std::optional<MapChange> MapChangeOf(uintptr_t actor, bool usedEventsOnly) {
    double start = timectl::RealSeconds();
    MapChange change;
    Tokens all;
    std::string eventClass, otherClass;
    Tokens otherTokens;
    uintptr_t otherEvent = 0;
    for (uintptr_t event : ReadPointers(actor + kGeneratedEvents, 256)) {
        Tokens found = Visit(event, 0);
        if (found.empty()) continue;
        ClassInfo info = InfoOf(game::ObjectClass(event));
        if (usedEventsOnly && info.op != Op::UsedEvent) {
            // Leads to a map change, but isn't "using" the actor (e.g. a door's own event, or
            // an NPC's death): logged so the list of event classes can be checked.
            if (otherClass.empty()) {
                otherClass = info.name;
                otherTokens = found;
                otherEvent = event;
            }
            continue;
        }
        change.events.push_back(event);
        if (eventClass.empty()) eventClass = info.name;
        for (const std::string& token : found) AddToken(all, token);
    }
    ++g_stats.actors;
    g_stats.seconds += timectl::RealSeconds() - start;
    std::string actorName = game::ObjectName(actor);
    std::string actorClass = game::ObjectName(game::ObjectClass(actor));
    if (change.events.empty()) {
        if (!otherClass.empty() && g_stats.researchLines < kMaxResearchLines) {
            ++g_stats.researchLines;
            LOG("Kismet: %s (%s) has a %s event that leads to %s (not drawn: only used events count)",
                actorName.c_str(), actorClass.c_str(), otherClass.c_str(), Describe(otherTokens, otherEvent).c_str());
        }
        return std::nullopt;
    }
    change.destination = Describe(all, change.events.front());
    ++g_stats.mapChanges;
    LOG("Kismet: %s (%s): %s -> %s", actorName.c_str(), actorClass.c_str(), eventClass.c_str(),
        change.destination.c_str());
    return change;
}

bool Enabled(const MapChange& change) {
    for (uintptr_t event : change.events) {
        uint32_t flags = 0;
        int32_t count = 0, max = 0;
        if (!game::ReadValue(event + kEventFlags, flags) || !(flags & 0x1)) continue;  // switched off
        game::ReadValue(event + kTriggerCount, count);
        game::ReadValue(event + kMaxTriggerCount, max);
        if (max > 0 && count >= max) continue;  // already fired as often as it may
        return true;
    }
    return false;
}

void AddRoots(const std::vector<uintptr_t>& actors) {
    double start = timectl::RealSeconds();
    bool added = false;
    for (uintptr_t actor : actors) {
        if (!g_actorsSeen.insert(actor).second) continue;
        std::vector<uintptr_t> events = ReadPointers(actor + kGeneratedEvents, 256);
        if (events.empty()) continue;
        uintptr_t root = RootOf(events.front());
        if (g_rootPrepares.count(root)) continue;
        IndexRoot(root);
        added = true;
    }
    // A newly loaded level's remote events can extend chains already followed.
    if (added) g_memo.clear();
    g_stats.seconds += timectl::RealSeconds() - start;
}

void LogSummary() {
    LOG("Kismet: %u actors with events followed, %u map changes; %u remote events in %zu level scripts (%u scripts "
        "in all); %u ops; %.1f ms",
        g_stats.actors, g_stats.mapChanges, g_stats.remoteEvents, g_rootPrepares.size(), g_stats.scripts, g_stats.ops,
        g_stats.seconds * 1000.0);
    if (g_stats.interesting.empty()) return;
    std::string list;
    for (const auto& [name, count] : g_stats.interesting) list += " " + name + " x" + std::to_string(count);
    LOG("Kismet: ops reached whose class may matter:%s", list.c_str());
}

void Reset() {
    g_memo.clear();
    g_onPath.clear();
    g_rootPrepares.clear();
    g_remoteEvents.clear();
    g_actorsSeen.clear();
    g_stats = Stats{};
}

}  // namespace tas::kismet
