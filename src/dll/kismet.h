#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Kismet is UE3's visual scripting: a level's events (a player touching a trigger, using a door)
// are boxes wired to actions (play a cutscene, load the next map). The wiring is plain objects in
// memory: each event or action is a SequenceOp, and its OutputLinks list the ops it fires next.
//
// This file follows those wires from an actor's own events (Actor.GeneratedEvents) to find out
// whether touching or using it leads to a map change, and to which map. The triggers highlight
// uses it to mark those triggers and interactables (devlog section 16). Render thread only; every
// read is guarded, so a bad pointer just means "no map change".
namespace tas::kismet {

struct MapChange {
    // Where it goes: a map name ("L_PrsnSewer_P"), "mission end", or "map change" when the chain
    // reaches a map change whose target couldn't be read. Several are joined with ", ".
    std::string destination;
    std::vector<uintptr_t> events;  // the actor's events whose chain leads there
};

bool HasEvents(uintptr_t actor);  // the actor has Kismet events at all (cheap)

// Follows the actor's events to a map change. `usedEventsOnly`: only the events of using the
// actor (SeqEvent_Used and Dishonored's interact events) or of a conversation choice, for
// interactables such as doors and the people you talk to; triggers and volumes count every
// event. Results are cached per op until Reset().
std::optional<MapChange> MapChangeOf(uintptr_t actor, bool usedEventsOnly);

// Can it still fire? False if every one of its events is switched off (Kismet can toggle events)
// or used up (it already fired as often as it may). Cheap: a few reads, for every frame.
bool Enabled(const MapChange& change);

// The level's Kismet scripts are found from the actors' events. Call with all actors before
// MapChangeOf, after each actor scan, so remote events in every loaded level are known.
void AddRoots(const std::vector<uintptr_t>& actors);

void LogSummary();  // after a load's first scan: what was found, and how long it took
void Reset();       // a load: every object is new

}  // namespace tas::kismet
