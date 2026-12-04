// coop/world/event_fire_policy.cpp -- see coop/world/event_fire_sync.h. The replay policy alone
// lives here so the dupe matrix can grow a row at a time free of the sync logic's size budget.

#include "event_fire_policy.h"

#include <string>

namespace coop::event_fire_sync {

// The replay policy, the dupe matrix: every row's concrete output and which lane already
// carries it. The default is no replay. Replay only rows whose effect is a deterministic
// level, save or cosmetic flip that no existing lane delivers; replaying a lane-covered row
// would double-deliver. Keyed by name only: the few names living in both dispatchers have
// the same verdict either way, and the replay call still uses the received dispatch kind.
const char* const kReplayRows[] = {
    // Cosmetic or sound with no lane (the solar row's lights-dark converges with the light lane,
    // the same resulting state, echo-suppressed by its last-known prime):
    "solar",
};

// Each of these rows only appends to saveSlot.forceObjects. The signal lane sends the host's
// queue in full, so replaying the event independently could re-add an already consumed signal.
const char* const kSignalRows[] = {
    "looker_0-1", "looker_1-1", "looker_2-1", "looker_3-1", "looker_4-1",
    "arirSignal", "arirSpk", "picSignal", "peace",
    "arirSat_0", "arirSat_1", "arirSat_2", "piramid_sig",
};

bool IsSignalQueueAppend(const std::string& name) {
    for (const char* row : kSignalRows)
        if (name == row) return true;
    return false;
}

struct NoReplayRow { const char* name; const char* lane; };
const NoReplayRow kNoReplayRows[] = {
    { "crys", "shared solar effects and five host-spawned crystals" },
    { "vent", "one host-released vent cover" },
    { "falseEnter", "keypad verb on the host and each guest" },
    { "toeStab", "host overlap owns the gun and shrimp; positional sound cues" },
    { "fakeGrays", "one host-owned two-stage trap and dish breakdown" },
    { "susArir", "one follower from the host overlap" },
    { "mann", "one host-owned mannequin and cups; remote entry can consume the native box" },
    { "break_RomeoSierra", "the two placed dish servers use ServerState" },
    { "break_Victor", "the placed Victor server uses ServerState" },
    { "break_Victor2", "the same Victor server uses ServerState after repair" },
    { "arirGraff_0", "host graffiti roster" }, { "arirGraff_1", "host graffiti roster" },
    { "arirGraff_2", "host graffiti roster" }, { "arirGraff_3", "host graffiti roster" },
    { "arirGraff_4", "host graffiti roster" }, { "arirGraff_5", "host graffiti roster" },
    { "arirGraff_6", "host graffiti roster" },
    { "treehouse_0", "treehouse and campfire state; keyed warp arrows on prop lane" },
    { "treehouse_1", "treehouse state and prop lane" }, { "treehouse_2", "treehouse state and prop lane" },
    { "treehouse_3", "treehouse state and prop lane" }, { "treehouse_4", "treehouse state and prop lane" },
    { "treehouse_5", "treehouse state and prop lane" },
    { "call0", "the host's armed overlap sends the native positional roar and viewer shake" },
    { "alienSounds", "per-source noiser lifecycle (personal walking and positional sound)" },
    // Outputs already ride a lane (a replay is a double delivery):
    { "starRain", "event_cue lane (cue 0)" },
    { "arirFollower", "npc lane" },
    // The swarm's wisps ride the npc lane (the source-gated catch in npc_world_enum); a replay
    // would arm the client's own swarm trigger and double-spawn client-local creatures on top of
    // the mirrors:
    { "wisps", "npc lane (EX-catch; event-swarm wisp_C mirrored)" },
    // The pyramid's path is host-random (wander and chase timers), so a replay armed the client's
    // own trigger box and a client walk-in spawned a divergent client-local pyramid with
    // unmirrored wisps. The arrival comes by mirror: the world-actor pose stream, npc-lane wisps
    // and the pyramid sync's brain suppression and gather relay.
    { "piramid", "piramid mirror lane (WA pose + piramid_sync brain/gather)" },
    // The ship: the trigger-box arm's overlap spawns the ship and the alarm lamp (and possibly
    // NPC leaves); replaying the arm would spawn them client-local. Host-only until the ship gets
    // a lane:
    { "arirShip", "actor spawn on armed overlap (no lane)" },
    // The obelisk's graph is not a bare flag flip: obelisk_C spawns prop_C/prop_obelisk_C actors
    // and punches getMainPlayer -- a replay would double-spawn the props client-local and hit the
    // client's own player. Host-only until the scene gets a lane:
    { "obelisk", "obelisk_C prop spawns + getMainPlayer punch (no lane)" },
    // earthTp fires newsky_C.tp: the black hole, sky and ambience flip plus a 2D sound and
    // emails. Mirror sky visibility and black-hole light as state, each sound as a distinct edge.
    { "earthTp", "sky state, 2D cues and the host email feed" },
    { "vehtp", "atv lane" },
    // bedEvent runs trigger_bedEvent -> bedEvent_C, which moves the bed and teleports
    // getMainPlayer on wake; the sleep lane only gates client dreams, it does not carry this:
    { "bedEvent", "host bed move and a targeted wake cue" },
    { "picnic", "prop lane" }, { "destroyPicnic", "prop lane" },
    { "enasus", "prop lane" }, { "enacros", "prop lane" },
    { "cookier", "prop lane (armed prop)" }, { "paperGray", "prop lane (armed prop)" },
    { "arirEgg", "prop lane (armed prop)" },
    { "console", "device lanes" }, { "lightswitch", "device lanes" },
    { "keypadGuess", "device lanes" },
    // atvExplode sets car.trap on the host's own ATV; the ATV lane carries that flag to every copy in the stamp's
    // bit 4, so the event itself stays host-only (a client's car need not be the host's). `zapped` has no lane:
    { "atvExplode", "car.trap rides the ATV lane's stamp (zapped has no lane)" },
    { "agrav", "host owns generator and gravity; ship, camera light and hover use EventCue 52" },
    { "treehouseSleep", "host consumes controller; teleport the waking player" },
    // Creature and save-actor spawns, host-only until mirrored. The crawler, the egger's eggs, the
    // grays and the tentacle balls are mirrored; the eventer's other outputs are not (its catch
    // enrols only what a client's copy is kept inert for, npc_world_enum), so they stay host-only:
    { "ventCrawler", "npc lane (allowlisted; eventer EX-catch)" },
    { "ventKnocker", "host owns the kocker overlap and timers; each positional knock travels as EventCue 103" },
    { "tentacleBalls", "npc lane (follower EX-catch)" },
    { "morningGay", "world-actor spawn (no lane yet: the eventer's catch leaves morningUfo_C out)" },
    { "borgRozital", "world-actor spawn (no lane yet: the eventer's catch leaves rozitBorg_C out)" },
    { "graysforest", "npc lane (controller EX-catch)" },
    { "graystank", "creature spawn (no lane yet)" }, { "arirBuster", "creature spawn (no lane yet)" },
    { "eggvasion", "npc and world-actor lanes (eventer and egger EX-catch)" },
    { "boarwar", "creature spawn (no lane yet)" },
    { "soltoClean", "world-actor spawn (no lane yet: soltomiaCleaning_C plays gameplay on a mirror)" },
    { "salt", "persistent world actor + heart prop" }, { "rozitalHole", "save-actor spawn (no lane)" },
    { "dreambase", "save-actor spawn (no lane)" },
    { "fallbody_0", "dropper spawn (no lane yet: the eventer's catch leaves the droppers out)" },
    { "fallbody_1", "dropper spawn (no lane yet: the eventer's catch leaves the droppers out)" },
    { "fallcar_0", "dropper spawn (no lane yet: the eventer's catch leaves the droppers out)" },
    // The prank layer (host-local RNG; thrown-prop outputs ride the prop lane):
    { "food", "prank special (prop lane)" }, { "drive", "prank special (prop lane)" },
    { "atvFuel", "prank special (prop lane)" }, { "atvFix", "prank special (prop lane)" },
    { "poisonFood", "prank special (prop lane)" }, { "expDrive", "prank special (prop lane)" },
    { "cookiebox", "prank special (prop lane)" }, { "trashPiles", "prank special (prop lane)" },
    { "vaccine", "prank special (prop lane)" }, { "oil", "prank special (prop lane)" },
    { "begos", "prank special (prop lane)" }, { "gascans", "prank special (prop lane)" },
    { "bombBox", "prank special (prop lane)" },
    { "rockThrow", "host rolls and throws keyed rocks on the prop channel" },
    { "hillRoller", "host rolls and pushes keyed props; nail bindings require verification" },
    { "alienJump", "host rolls and pushes keyed props; the positional scare has a separate sound" },
    { "trashBase", "host pushes drive props and garbage clumps" },
};

// The interaction rows: the row's entire effect is the prank special, host-local RNG.
static bool IsPrankRow(const std::string& n) {
    return n.rfind("arirInteraction_", 0) == 0;
}

int ReplayVerdict(const std::string& name, const char** laneOut) {
    if (IsSignalQueueAppend(name)) { *laneOut = "host forced-signal queue"; return 0; }
    for (const char* r : kReplayRows)
        if (name == r) return 1;
    for (const auto& nr : kNoReplayRows)
        if (name == nr.name) { *laneOut = nr.lane; return 0; }
    if (IsPrankRow(name)) { *laneOut = "prank special (host-local RNG)"; return 0; }
    return -1;
}

}  // namespace coop::event_fire_sync
