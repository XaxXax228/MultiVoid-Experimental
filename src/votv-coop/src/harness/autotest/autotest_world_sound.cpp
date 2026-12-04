// harness/autotest/autotest_world_sound.cpp -- TEST-ONLY: the earth teleport's sounds, a faucet's click and the alien
// noises across two peers. A verdict is decided by an event; a bound passing with none is INVALID. A client acts and
// leaves only once its own join is over, and the host's first step waits for that client's slot to be world-ready.
// Armed by the row world_sound_drill on both peers (VOTVCOOP_CAN_DIR). What a peer hears cannot be read back, so each
// term is the OTHER peer's receipt and its play call, from the lane's own counts:
//   1     A faucet each peer spawns under one key is pressed by the client, then by the host: the other peer's copy must
//         flip and its click count rise. The host fires the alien sounds: each peer must have three noisers around it
//         and see them make a noise. Last, the host runs the sky's tp: the client must receive both cues and play both.
//         `rig: VERDICT world-sound PASS|FAIL|INVALID`. Reds: world_sound_earth_off (host), world_sound_faucet_off.
//   join  With the rig's --rejoin. The host fires the alien sounds and, once its noisers are out, the client leaves; at
//         the rejoined client's ready edge the host counts its noisers out, and the rejoined client
//         must have exactly the host's remaining membership, then see each source retire through native despawn.
//         `rig: VERDICT world-sound-join ...`; INVALID when the host has none out at the edge. Red: alien_join_off.

#include "harness/autotest.h"
#include "disc_drills.h"   // co-located private header (src tree, not include/)
#include "harness/autotest/peer_signal.h"
#include "harness/session_runtime.h"

#include "coop/config/config.h"
#include "coop/dev/event_force.h"
#include "coop/config/config_registry.h"
#include "coop/element/registry.h"
#include "coop/interactables/interactable_sync.h"
#include "coop/net/session.h"
#include "coop/net/protocol.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/session/net_pump.h"
#include "coop/session/session_manager.h"
#include "coop/session/rig_verdict.h"
#include "coop/world/event_active_sync.h"
#include "coop/world/event_fire_sync.h"
#include "coop/world/noiser_sync.h"
#include "coop/world/world_sound_sync.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/actors/prop_use.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/component_calls.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/devices/appliance.h"
#include "ue_wrap/engine/capsule_overlap.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/active_events.h"

#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace harness::autotest {
namespace {

namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
namespace A = ue_wrap::appliance;
namespace PS = harness::autotest::peer_signal;
namespace RV = coop::rig_verdict;
namespace WS = coop::world_sound_sync;
using disc_drill::OnGameThread;

constexpr const char* kTag = "world-sound";
constexpr const char* kTagJoin = "world-sound-join";
constexpr uint8_t kActionFaucet = 5;   // the faucet's use action, which its click follows
constexpr size_t kNoisers = 3;         // the alien sounds the host fires
constexpr int kStepSec = 120;
constexpr int kCrossSec = 15;          // INVALID bound: a faucet's state reaching the other peer
constexpr int kFirstSoundSec = 30;     // INVALID bound: the sky playing its first sound after tp
constexpr int kEarthSec = 150;         // INVALID bound: the sky playing its second sound, over a minute after its first
constexpr int kCueSec = 15;            // INVALID bound: a cue the host sent, received here
constexpr int kAlienSec = 60;          // INVALID bound: three noisers out, and one of them making a noise

std::string Arm() { return coop::config::ResolveEnum(coop::config_registry::rows::world_sound_drill); }

// The live noisers here, the most seen at once, and each alien noise their timers started.
struct Noisers {
    size_t most = 0;
    std::unordered_set<void*> noises;
};
// Current-world actors only; teardown during the warm join can leave old UObjects awaiting GC.
// Collect before calling any actor, since its callbacks can change the index.
std::vector<void*> WorldNoisers() {
    std::vector<void*> live;
    auto* world = ue_wrap::world_identity::CurrentWorld();
    if (!world) return live;
    namespace AE = ue_wrap::active_events;
    AE::Senders events{};
    if (AE::EnsureResolved() && AE::ReadSenders(events) && events.num >= 0 && events.num <= 4096 && events.data) {
        for (int i = 0; i < events.num; ++i) {
            void* member = events.data[i];
            if (R::IsLive(member) && R::ClassNameOf(member) == L"noiser_C" && ue_wrap::world_identity::WorldOf(member) == world &&
                std::find(live.begin(), live.end(), member) == live.end()) live.push_back(member);
        }
    }
    auto* cls = ue_wrap::object_index::ClassByName(L"noiser_C");
    if (!cls) return live;
    ue_wrap::object_index::ForEachInstance(cls, [](void* ctx, void* actor, int32_t) {
        auto& members = *static_cast<std::vector<void*>*>(ctx);
        if (R::IsLive(actor) && ue_wrap::world_identity::WorldOf(actor) == ue_wrap::world_identity::CurrentWorld() &&
            std::find(members.begin(), members.end(), actor) == members.end()) members.push_back(actor);
    }, &live);
    return live;
}

bool NoisersGone() {
    bool gone = false;
    OnGameThread([&] {
        namespace AE = ue_wrap::active_events;
        AE::Senders events{};
        if (!WorldNoisers().empty() || !AE::EnsureResolved() || !AE::ReadSenders(events) || events.num < 0 ||
            events.num > 4096 || (events.num && !events.data)) return;
        for (int i = 0; i < events.num; ++i) {
            if (R::IsLive(events.data[i]) && R::ClassNameOf(events.data[i]) == L"noiser_C") return;
        }
        gone = true;
    });
    return gone;
}

void Sample(Noisers& out) {
    OnGameThread([&] {
        out.most = (std::max)(out.most, WorldNoisers().size());
        void* const audio = ue_wrap::object_index::ClassByName(L"AudioComponent");
        const int32_t soundOff = audio ? R::FindPropertyOffset(audio, L"Sound") : -1;
        if (soundOff < 0) return;
        struct Ctx {
            int32_t off;
            std::unordered_set<void*>* seen;
        } ctx{soundOff, &out.noises};
        ue_wrap::object_index::ForEachInstance(
            audio,
            [](void* c, void* comp, int32_t) {
                auto* x = static_cast<Ctx*>(c);
                if (!R::IsLive(comp) || R::ClassNameOf(R::OuterOf(comp)) != L"noiser_C") return;
                void* sound = *reinterpret_cast<void**>(static_cast<uint8_t*>(comp) + x->off);
                if (sound && _wcsicmp(R::ToString(R::NameOf(sound)).c_str(), L"outsideAlien_Cue") == 0) x->seen->insert(comp);
            },
            &ctx);
    });
}

size_t NoisersNow() {
    size_t live = 0;
    OnGameThread([&] { live = WorldNoisers().size(); });
    return live;
}

// One of the noisers heard making a noise: they sound every 5 to 10 s, so a bound passing without one is INVALID. A peer that
// is waiting for another's verdict names the signal that ends its wait (the verdict said), and the wait is left at once.
bool WaitNoise(const char* stopSignal = nullptr) {
    Noisers n;
    return PS::WaitFor("a noiser's noise", kAlienSec, [&] {
        Sample(n);
        std::string unused;
        return !n.noises.empty() || (stopSignal && PS::Peek(stopSignal, unused));
    }, false) && !n.noises.empty();
}

unsigned NoiserBirths() {
    unsigned n = 0;
    OnGameThread([&] { n = coop::noiser_sync::Births(); });
    return n;
}


// The one keyed faucet both peers' sorted keys agree on.
void* FirstFaucet() {
    struct Best {
        void* actor = nullptr;
        std::wstring key;
    } best;
    A::EnsureResolved();
    void* const cls = ue_wrap::object_index::ClassByName(L"faucet_C");
    if (!cls) return nullptr;
    ue_wrap::object_index::ForEachInstance(
        cls,
        [](void* ctx, void* obj, int32_t) {
            auto* b = static_cast<Best*>(ctx);
            const std::wstring key = A::GetKeyString(obj);
            if (R::IsLive(obj) && !key.empty() && key != L"None" && (!b->actor || key < b->key)) {
                b->actor = obj;
                b->key = key;
            }
        },
        &best);
    return best.actor;
}

bool FaucetOn(bool& on) {
    bool read = false;
    OnGameThread([&] { read = A::TryReadState(FirstFaucet(), on); });
    return read;
}

uint32_t Clicks() {
    uint32_t n = 0;
    OnGameThread([&] { n = WS::GetCounts().clicks; });
    return n;
}

// The faucet this peer spawned, listed by the appliance lane: a press before that sends nothing. Waits for the lane's own
// index to hold it; a bound passing without it is INVALID, named.
bool WaitListed(const char* role) {
    const ULONGLONG t0 = GetTickCount64();
    const bool listed = PS::WaitFor("the appliance lane lists the spawned faucet", 30, [] {
        std::wstring key;
        OnGameThread([&] { key = coop::interactable_sync::ApplianceKey(FirstFaucet()); });
        return !key.empty();
    });
    if (listed)
        UE_LOGI("world-sound: %s faucet listed by the appliance lane after %llu ms", role,
                static_cast<unsigned long long>(GetTickCount64() - t0));
    return listed;
}

void PressFaucet(const char* role) {
    UE_LOGI("world-sound: %s presses the faucet", role);
    OnGameThread([&] {
        void* faucet = FirstFaucet();
        void* local = coop::players::Registry::Get().Local();
        ue_wrap::FVector at{};
        if (!faucet || !local || !E::TryGetActorLocation(faucet, at)) {
            UE_LOGW("world-sound: no faucet to press");
            return;
        }
        void* mesh = ue_wrap::prop::GetStaticMesh(faucet);
        ue_wrap::prop_use::CallActionOptionIndex(faucet, local, mesh, at, kActionFaucet, mesh);
    });
}

// This peer's copy takes the other peer's press: "<flip> <click>". The flip is the event (a bound passing without it is
// -1, which is INVALID); the click is played in the same task that applies the flip, so its count is final when the flip
// is seen and the answer is read at once.
std::string Crossed(bool want, uint32_t clicksBefore) {
    const bool flipped = PS::WaitFor("the faucet at the other peer's state", kCrossSec, [want] {
        bool on = !want;
        return FaucetOn(on) && on == want;
    }, false);
    if (!flipped) return "-1 0";
    return std::string("1 ") + (Clicks() > clicksBefore ? "1" : "0");
}

// The save holds no faucet and a spawned one does not cross, so each peer spawns one under the same Key, as a saved faucet
// would have it. Returns the Key.
std::string SpawnFaucet(const std::string& wantKey) {
    std::string out;
    OnGameThread([&] {
        void* cls = ue_wrap::asset_load::LoadObjectByPath(L"/Game/objects/faucet.faucet_C");
        void* local = coop::players::Registry::Get().Local();
        ue_wrap::FVector me{};
        void* made = cls && local && E::TryGetActorLocation(local, me) ? E::SpawnActor(cls, {me.X + 100.f, me.Y, me.Z}) : nullptr;
        if (!made) return;
        if (!wantKey.empty()) {
            const int32_t off = R::FindPropertyOffset(R::ClassOf(made), L"Key");
            const std::wstring wide(wantKey.begin(), wantKey.end());
            const R::FName name = ue_wrap::fname_utils::StringToFName(wide.c_str());
            if (off >= 0) std::memcpy(static_cast<uint8_t*>(made) + off, &name, sizeof(name));
        }
        const std::wstring key = A::GetKeyString(made);
        out.assign(key.begin(), key.end());
    });
    return out;
}

bool Parse2(const std::string& text, int& a, int& b) { return sscanf_s(text.c_str(), "%d %d", &a, &b) == 2; }

// A verdict decided before the later steps ends the run there: the client is told each step is skipped, so it finishes at
// once and says nothing of its own.
void EndNow(RV::Outcome outcome, bool alienDone, const char* what, ...) {
    char text[600];
    va_list args;
    va_start(args, what);
    std::vsnprintf(text, sizeof(text), what, args);
    va_end(args);
    if (!alienDone) PS::Mark("alien_go", "skip");
    PS::Mark("earth_go");
    PS::Mark("earth_final", "0");
    PS::Mark("host_done");
    RV::Say(kTag, outcome, "%s", text);
}

void RunHost() {
    if (!disc_drill::HostWorldUp()) return;
    if (!PS::Await("client_ready", 480)) return;
    if (!PS::WaitFor("the client's slot world-ready", 120, [] {
            bool ready = false;
            OnGameThread([&] { ready = harness::session_runtime::Session().IsSlotWorldReady(1); });
            return ready;
        }))
        return;
    const std::string key = SpawnFaucet("");
    UE_LOGI("world-sound: host faucet key='%hs'", key.c_str());
    if (!WaitListed("HOST")) return;
    PS::Mark("faucet_key", key);
    if (!PS::Await("client_faucet", kStepSec)) return;
    bool start = false;
    if (!PS::WaitFor("the host's faucet readable", 30, [&] { return FaucetOn(start); })) return;

    // The client presses; this peer's copy must flip and click.
    const uint32_t clicks0 = Clicks();
    PS::Mark("f1_go", start ? "1" : "0");
    if (!PS::Await("f1_done", kStepSec)) return;
    int f1Flip = 0, f1Click = 0;
    Parse2(Crossed(!start, clicks0), f1Flip, f1Click);
    UE_LOGI("world-sound: HOST the client's press: flipped=%d clicked=%d", f1Flip, f1Click);
    // A state that crossed with no click played is decided here: the host's press and the later legs are not run.
    if (f1Flip == 1 && !f1Click) {
        PS::Mark("f2_go", "skip");
        EndNow(RV::Outcome::Fail, false, "a faucet's state crossed and no click was played for it here (the client's press: the "
               "host clicked=0)");
        return;
    }

    // The host presses; the client's copy must flip and click. The client takes its click baseline first and says it is
    // armed: a press landing before the baseline would read as no click.
    PS::Mark("f2_go", start ? "1" : "0");
    if (!PS::Await("f2_armed", kStepSec)) return;
    PressFaucet("HOST");
    PS::Mark("f2_pressed");
    std::string f2;
    if (!PS::AwaitText("f2_result", f2, kStepSec)) return;
    int f2Flip = 0, f2Click = 0;
    Parse2(f2, f2Flip, f2Click);
    // A decided FAIL is said before an INVALID of the other press.
    if (f2Flip == 1 && !f2Click) {
        EndNow(RV::Outcome::Fail, false, "a faucet's state crossed and no click was played for it here (the host's press: the "
               "client clicked=0)");
        return;
    }
    if (f1Flip != 1 || f2Flip != 1) {
        EndNow(RV::Outcome::Invalid, false, "a faucet's state did not cross (client's press=%d, host's press=%d): its lane had not "
               "listed it", f1Flip, f2Flip);
        return;
    }

    // The alien sounds: each peer's own noisers. The host's three spawn inside its fire; the client's are counted once the
    // host's event has dispatched there: fewer than three is a failure, decided at that point. A bound passing without the
    // dispatch, or without a noise, is INVALID.
    const bool fired = coop::event_fire_sync::HostFire(coop::event_fire_sync::FireKind::SpecialEvent, L"alienSounds", L"None");
    UE_LOGI("world-sound: the alien sounds fired=%d", fired ? 1 : 0);
    size_t mineMost = 0;
    if (fired) PS::WaitFor("the host's initial noiser group", 10, [&] {
        mineMost = NoisersNow();
        return mineMost >= kNoisers;
    }, false);
    // Fewer than three noisers where the event dispatched is decided there: nothing later brings them, and no noise is
    // waited for first.
    if (fired && mineMost < kNoisers) {
        EndNow(RV::Outcome::Fail, false, "alien: the host's event left %zu noisers on the host (three)", mineMost);
        return;
    }
    PS::Mark("alien_go");
    std::string count;
    if (!PS::AwaitText("alien_count", count, kAlienSec + 60)) return;
    size_t cMost = 0;
    int cApplied = 0;
    sscanf_s(count.c_str(), "most=%zu applied=%d", &cMost, &cApplied);
    if (cApplied && cMost < kNoisers) {
        EndNow(RV::Outcome::Fail, true, "alien: the host's event left %zu noisers on the host and %zu on the client (three each)",
               mineMost, cMost);
        return;
    }
    const bool mineNoise = fired && WaitNoise();
    std::string theirs;
    if (!PS::AwaitText("alien_result", theirs, kAlienSec + 60)) return;
    int cNoise = 0;
    sscanf_s(theirs.c_str(), "noise=%d", &cNoise);

    // The sky's tp, last: two cues to the client. The host's hook sees each sound the sky plays (`matched`) and sends a
    // cue for it (`sent`), so a cue not sent is decided when its sound is played, and the client is told at once.
    PS::Mark("earth_go");
    OnGameThread([&] {
        void* sky = R::FindObjectByClass(L"newsky_C");
        const bool ran = sky && ue_wrap::component_calls::CallParamlessNamed(sky, L"tp");
        UE_LOGI("world-sound: the sky's tp ran=%d", ran ? 1 : 0);
    });
    auto counts = [] {
        WS::Counts c;
        OnGameThread([&] { c = WS::GetCounts(); });
        return c;
    };
    const bool first = PS::WaitFor("the sky's first sound", kFirstSoundSec, [&] { return counts().matched >= 1; }, false);
    WS::Counts c = counts();
    bool secondPlayed = true;
    if (first && c.sent >= c.matched)
        secondPlayed = PS::WaitFor("the sky's second sound", kEarthSec, [&] { return counts().matched >= 2; }, false);
    c = counts();
    const bool cueNotSent = first && c.sent < c.matched;   // decided: a sound was played here and no cue was sent for it
    PS::Mark("earth_final", std::to_string(c.sent));
    int received = 0, played = 0, earthTimeout = 0;
    if (!cueNotSent && first && secondPlayed) {
        std::string earth;
        if (!PS::AwaitText("earth_result", earth, kStepSec)) return;
        sscanf_s(earth.c_str(), "%d %d %d", &received, &played, &earthTimeout);
    }
    PS::Mark("host_done");

    // A cue not sent for a sound played here is decided; so is a cue received and not played (the client's play call runs in
    // the task that receives it). What did not come in its bound is INVALID.
    if (cueNotSent) {
        RV::Say(kTag, RV::Outcome::Fail, "earth: the sky played %u sounds here and the host sent %u cues", c.matched, c.sent);
        return;
    }
    const bool invalid = !fired || !cApplied || !mineNoise || !cNoise || !first || !secondPlayed || earthTimeout;
    if (invalid) {
        RV::Say(kTag, RV::Outcome::Invalid,
                "an event did not come inside its bound: alien fired=%d, dispatched on the client=%d, a noise on the host=%d and on "
                "the client=%d; the sky's sounds played here (first=%d, second=%d); the client's cues received in time=%d",
                fired ? 1 : 0, cApplied, mineNoise ? 1 : 0, cNoise, first ? 1 : 0, secondPlayed ? 1 : 0, earthTimeout ? 0 : 1);
        return;
    }
    const bool pass = c.sent == 2 && received == 2 && played == 2;
    RV::Say(kTag, pass ? RV::Outcome::Pass : RV::Outcome::Fail,
            "faucet: both presses crossed and clicked; alien: three noisers on the host (%zu) and on the client (%zu); earth: "
            "the sky played %u sounds here, the host sent %u cues, the client received %d and played %d",
            mineMost, cMost, c.matched, c.sent, received, played);
    UE_LOGI("world-sound: DONE on host");
}

void RunClient() {
    if (!disc_drill::HostPuppetUp() || !disc_drill::ClientJoined()) return;
    PS::Mark("client_ready");
    std::string key;
    if (!PS::AwaitText("faucet_key", key, kStepSec)) return;
    UE_LOGI("world-sound: client faucet key='%hs'", SpawnFaucet(key).c_str());
    if (!WaitListed("CLIENT")) return;
    PS::Mark("client_faucet");
    std::string start;
    if (!PS::AwaitText("f1_go", start, kStepSec)) return;
    const bool on = start == "1";
    PressFaucet("CLIENT");
    PS::Mark("f1_done");

    // The host presses; this peer's copy must flip and click.
    if (!PS::AwaitText("f2_go", start, kStepSec)) return;
    if (start == "skip") {   // the host decided at the first press
        UE_LOGI("world-sound: DONE on client (the host's verdict is said)");
        return;
    }
    const uint32_t clicks0 = Clicks();
    const unsigned births0 = NoiserBirths();
    PS::Mark("f2_armed");
    if (!PS::Await("f2_pressed", kStepSec)) return;
    PS::Mark("f2_result", Crossed(on, clicks0));

    // The alien sounds: the noisers are counted once the host's event has dispatched here, and a noise is waited for. The
    // host skips this step when a verdict is already decided.
    std::string go;
    if (!PS::AwaitText("alien_go", go, kStepSec)) return;
    if (go != "skip") {
        const bool applied = PS::WaitFor("the host's three noisers here", kAlienSec, [births0] {
            return NoiserBirths() - births0 == kNoisers;
        }, false);
        const size_t most = applied ? NoisersNow() : 0;
        PS::Mark("alien_count", "most=" + std::to_string(most) + " applied=" + (applied ? "1" : "0"));   // the count first: it decides
        const bool noise = applied && WaitNoise("host_done");
        std::string verdictSaid;
        if (!noise && PS::Peek("host_done", verdictSaid)) {   // the host said its verdict at the count: no later leg is run
            UE_LOGI("world-sound: DONE on client (the host's verdict is said)");
            return;
        }
        PS::Mark("alien_result", std::string("noise=") + (noise ? "1" : "0"));
    }

    // The sky's tp: the host says how many cues it sent once its sounds are played (none, in the red, and then nothing can
    // arrive); each cue sent is received here, and a bound passing without it is INVALID (timeout=1). Its play call runs in
    // the task that receives it, so whether it played is final when it is received, and is judged by the host.
    if (!PS::Await("earth_go", kStepSec)) return;
    std::string fin;
    if (!PS::AwaitText("earth_final", fin, kEarthSec + 60)) return;
    const uint32_t sent = static_cast<uint32_t>(std::atoi(fin.c_str()));
    bool arrived = true;
    if (sent > 0)
        arrived = PS::WaitFor("the host's cues received here", kCueSec, [sent] {
            uint32_t received = 0;
            OnGameThread([&] { received = WS::GetCounts().received; });
            return received >= sent;
        }, false);
    WS::Counts c;
    OnGameThread([&] { c = WS::GetCounts(); });
    UE_LOGI("world-sound: CLIENT the sky's sounds: the host sent %u, received=%u played=%u", sent, c.received, c.played);
    PS::Mark("earth_result", std::to_string(c.received) + " " + std::to_string(c.played) + " " + std::to_string(arrived ? 0 : 1));
    PS::Await("host_done", kStepSec);
    UE_LOGI("world-sound: DONE on client");
}

// ---- join: a client that arrives while the host's noisers are out ----

void RunJoinHost() {
    if (!disc_drill::HostWorldUp()) return;
    if (!PS::Await("client_ready", 480)) return;
    const bool fired = coop::event_fire_sync::HostFire(coop::event_fire_sync::FireKind::SpecialEvent, L"alienSounds", L"None");
    UE_LOGI("world-sound: the alien sounds fired=%d", fired ? 1 : 0);
    if (!fired || !PS::WaitFor("the host's initial noiser group", 10, [] { return NoisersNow() >= kNoisers; }, false)) {
        RV::Say(kTagJoin, RV::Outcome::Invalid, "the host's noisers did not come out");
        return;
    }
    // Rejoining an untouched group of three cannot distinguish a restored
    // membership from running the original three-spawn special again.
    bool stopping = false;
    OnGameThread([&] {
        auto members = WorldNoisers();
        if (!members.empty()) {
            stopping = ue_wrap::component_calls::CallParamlessNamed(members.front(), L"despawn");
        }
    });
    if (!stopping || !PS::WaitFor("one noiser to complete its native despawn", 15, [] {
            return NoisersNow() == kNoisers - 1;
        }, false)) {
        RV::Say(kTagJoin, RV::Outcome::Invalid, "could not stage a partially finished noiser group");
        return;
    }
    PS::Mark("alien_out");
    if (!PS::Await("client_done", kStepSec)) return;
    const uint32_t life1Gen = harness::session_runtime::Session().peerGenerationForSlot(1);
    PS::Mark("host_ack");
    if (!PS::WaitFor("the client's life 1 gone from slot 1", 300, [life1Gen] {
            auto& s = harness::session_runtime::Session();
            return !s.IsSlotConnected(1) || s.peerGenerationForSlot(1) != life1Gen;
        }))
        return;
    PS::Mark("life1_gone");
    // The host's counter lives as long as its session, across both of the client's lives: the join's own snapshots are
    // the count at the ready edge less the count when life 1 was gone, before the new life's world was up.
    uint32_t snapshots0 = 0;
    OnGameThread([&] { snapshots0 = coop::event_active_sync::JoinSnapshotsSent("alienSounds"); });
    size_t atEdge = 0;
    uint32_t snapshots = 0;
    if (!PS::WaitFor("the rejoined client's world ready", 400, [life1Gen, snapshots0, &atEdge, &snapshots] {
            bool ready = false;
            OnGameThread([&] {
                auto& s = harness::session_runtime::Session();
                ready = s.IsSlotWorldReady(1) && s.peerGenerationForSlot(1) != life1Gen;
                // The connect replay ran in the edge's own task.
                if (ready) snapshots = coop::event_active_sync::JoinSnapshotsSent("alienSounds") - snapshots0;
            });
            if (ready) atEdge = NoisersNow();
            return ready;
        }))
        return;
    UE_LOGI("world-sound: HOST the rejoined client's world is up; the host has %zu noisers out and sent %u snapshot(s)", atEdge,
            snapshots);
    PS::Mark("replay_decision", std::to_string(snapshots));
    if (atEdge == 0) {
        RV::Say(kTagJoin, RV::Outcome::Invalid, "the host had no noisers out at the client's ready edge: nothing to replay");
        return;
    }
    // The host's decision is made at the edge: noisers out and no event told to the joiner cannot change later.
    if (snapshots == 0) {
        RV::Say(kTagJoin, RV::Outcome::Fail, "the host had %zu noisers out at the client's ready edge and sent the joiner no event",
                atEdge);
        return;
    }
    std::string theirs;
    if (!PS::AwaitText("rejoin_done", theirs, kAlienSec + 60)) return;
    size_t most = 0;
    int timedOut = 0;
    if (sscanf_s(theirs.c_str(), "most=%zu timeout=%d", &most, &timedOut) != 2 || timedOut) {
        RV::Say(kTagJoin, RV::Outcome::Invalid, "the host's event was not dispatched on the rejoined client in time ('%s')",
                theirs.c_str());
        return;
    }
    if (atEdge != snapshots || most != snapshots) {
        RV::Say(kTagJoin, RV::Outcome::Fail, "host=%zu, member snapshots=%u, rejoined client=%zu", atEdge, snapshots, most);
        return;
    }
    size_t retiring = 0;
    OnGameThread([&] {
        for (void* member : WorldNoisers())
            if (ue_wrap::component_calls::CallParamlessNamed(member, L"despawn")) ++retiring;
    });
    UE_LOGI("world-sound: host requested native despawn on %zu remaining noiser(s)", retiring);
    if (!PS::WaitFor("the host's last noiser to finish", 20, &NoisersGone)) return;
    PS::Mark("noisers_gone");
    std::string clean;
    if (!PS::AwaitText("noisers_clean", clean, kStepSec)) return;
    RV::Say(kTagJoin, clean == "yes" ? RV::Outcome::Pass : RV::Outcome::Fail,
            "host=%zu, member snapshots=%u, rejoined client=%zu; every source ended and the client has zero: %s",
            atEdge, snapshots, most, clean.c_str());
    UE_LOGI("world-sound: JOIN DONE on host");
}

void RunRejoin();

void RunJoinClient() {
    if (!disc_drill::HostPuppetUp() || !disc_drill::ClientJoined()) return;
    PS::Mark("client_ready");
    if (!PS::Await("alien_out", kStepSec)) return;
    PS::Mark("client_done");
    PS::Await("host_ack", 60);
    OnGameThread([] {
        auto& s = harness::session_runtime::Session();
        if (s.running()) coop::net_pump::FleeAfterNativeMenuTravel(s, "world sound drill: life 1 leaves for the rejoin");
    });
    if (!PS::WaitFor("this life's session stopped", 15, [] { return !harness::session_runtime::Session().running(); })) return;
    if (coop::config::ReadEnv("VOTVCOOP_ALIEN_WARM_REJOIN") == "1") {
        if (!PS::Await("life1_gone", kStepSec)) return;
        bool enabled = false;
        const auto config = coop::config::ReadNetConfig(enabled);
        const auto address = config.peerIp + ":" + std::to_string(config.port);
        if (!enabled || !coop::session_manager::ConnectDirect(address)) {
            RV::Say(kTagJoin, RV::Outcome::Invalid, "could not queue this client's reconnect");
            return;
        }
        UE_LOGI("world-sound: reconnect queued through the normal direct join");
        RunRejoin();
        return;
    }
    UE_LOGI("world-sound: DONE on client");
}

// Two native calls with a duplicate inserted between them on the same ordered channel.
// The second id fences the client observation, including the duplicate's receive.
void RunKnock() {
    constexpr const char* tag = "vent-knock";
    if (IsClientRole()) {
        if (!disc_drill::HostPuppetUp() || !disc_drill::ClientJoined()) return;
        uint32_t before = 0;
        OnGameThread([&] { before = WS::GetCounts().knocksPlayed; });
        PS::Mark("knock_ready");
        std::string fence;
        if (!PS::AwaitText("knock_fence", fence, kStepSec)) return;
        const uint32_t id = static_cast<uint32_t>(std::strtoul(fence.c_str(), nullptr, 10));
        uint32_t plays = 0;
        const bool reached = id && PS::WaitFor("the second vent knock", kCueSec, [&] {
            WS::Counts counts{};
            OnGameThread([&] { counts = WS::GetCounts(); });
            plays = counts.knocksPlayed - before;
            return counts.knockPlayedId == id;
        }, false);
        PS::Mark("knock_result", reached ? std::to_string(plays) : "missing");
        return;
    }
    if (!disc_drill::HostWorldUp() || !PS::Await("knock_ready", 480)) return;
    if (!coop::event_fire_sync::HostFire(coop::event_fire_sync::FireKind::RunEvent, L"ventKnocker", L"None")) {
        RV::Say(tag, RV::Outcome::Invalid, "could not submit ventKnocker");
        PS::Mark("knock_fence", "0");
        return;
    }
    uint32_t fence = 0;
    bool attempted = false;
    PS::WaitFor("ventKnocker spawned on the host", kStepSec, [&] {
        OnGameThread([&] {
            auto& session = harness::session_runtime::Session();
            if (!session.IsSlotWorldReady(1)) return;
            for (void* knocker : R::FindObjectsByClass(L"kocker_C")) {
                if (!R::IsLive(knocker) || !ue_wrap::world_identity::CurrentWorld() ||
                    ue_wrap::world_identity::WorldOf(knocker) != ue_wrap::world_identity::CurrentWorld()) continue;
                void* fn = R::FindFunction(R::ClassOf(knocker), L"knock");
                ue_wrap::FVector at{};
                if (!fn || !E::TryGetActorLocation(knocker, at)) continue;
                attempted = true;
                const uint32_t before = WS::GetCounts().knockSentId;
                ue_wrap::ParamFrame frame(fn);
                if (!frame.valid() || !ue_wrap::Call(knocker, frame)) break;
                const uint32_t first = WS::GetCounts().knockSentId;
                if (!first || first == before) break;
                const coop::net::EventCuePayload duplicate{WS::kCueVentKnock, at.X, at.Y, at.Z, first};
                if (!session.SendReliable(coop::net::ReliableKind::EventCue, &duplicate, sizeof(duplicate)) ||
                    !ue_wrap::Call(knocker, frame)) break;
                const uint32_t second = WS::GetCounts().knockSentId;
                if (first != second) fence = second;
                break;
            }
        });
        return attempted;
    }, false);
    PS::Mark("knock_fence", std::to_string(fence));
    if (!fence) {
        RV::Say(tag, RV::Outcome::Invalid, "could not produce both native knocks on an armed host");
        return;
    }
    std::string played;
    if (!PS::AwaitText("knock_result", played, kStepSec)) {
        RV::Say(tag, RV::Outcome::Invalid, "no observation from the client");
        return;
    }
    RV::Say(tag, played == "2" ? RV::Outcome::Pass : RV::Outcome::Fail,
            "two native knocks and one repeated packet, client audio dispatches: %s", played.c_str());
}

void* StoryBox(const wchar_t* name) {
    for (void* box : R::FindObjectsByClass(L"trigger_box_N_C")) {
        if (R::IsLive(box) && R::NameEquals(R::NameOf(box), name) &&
            ue_wrap::world_identity::WorldOf(box) == ue_wrap::world_identity::CurrentWorld()) return box;
    }
    return nullptr;
}

void* StoryBoxComponent(void* actor) {
    static R::InstanceOffset boxField(L"Box");
    const int offset = actor ? boxField.Of(actor) : -1;
    return offset >= 0 ? *reinterpret_cast<void**>(static_cast<uint8_t*>(actor) + offset) : nullptr;
}

bool PlaceAtStoryBox(const wchar_t* name, bool inside) {
    void* pawn = coop::players::Registry::Get().Local();
    void* box = StoryBoxComponent(StoryBox(name));
    ue_wrap::FVector position{};
    if (!pawn || !box || !E::TryGetComponentLocation(box, position)) return false;
    if (!inside) {
        ue_wrap::ParamFrame bounds(R::FindDispatchFunctionCached(R::ClassOf(box), L"GetScaledBoxExtent"));
        ue_wrap::ParamFrame axis(R::FindDispatchFunctionCached(R::ClassOf(box), L"GetForwardVector"));
        if (!bounds.valid() || !axis.valid() || !ue_wrap::Call(box, bounds) || !ue_wrap::Call(box, axis)) return false;
        const auto forward = axis.Get<ue_wrap::FVector>(L"ReturnValue");
        const float distance = bounds.Get<ue_wrap::FVector>(L"ReturnValue").X + 650.f;
        position.X += forward.X * distance;
        position.Y += forward.Y * distance;
        position.Z += forward.Z * distance;
    }
    static R::InstanceOffset movementField(L"CharacterMovement");
    const int offset = movementField.Of(pawn);
    void* movement = offset >= 0 ? *reinterpret_cast<void**>(static_cast<uint8_t*>(pawn) + offset) : nullptr;
    if (!movement) return false;
    ue_wrap::ParamFrame stop(R::FindDispatchFunctionCached(R::ClassOf(movement), L"DisableMovement"));
    return stop.valid() && ue_wrap::Call(movement, stop) && E::SetActorLocation(pawn, position);
}

struct EntryOutcome {
    unsigned audio = 0, delayed = 0;
    std::multiset<uint32_t> gun, shrimp;
};

EntryOutcome ReadEntryOutcome(bool host, bool toe) {
    EntryOutcome result;
    OnGameThread([&] {
        const auto counts = WS::GetCounts();
        if (!toe) { result.audio = host ? counts.roarsSent : counts.roarsPlayed; return; }
        const auto& sounds = host ? counts.toeSent : counts.toePlayed;
        result.audio = sounds[0];
        result.delayed = sounds[1];
        auto collect = [](const wchar_t* cls, std::multiset<uint32_t>& out) {
            const auto world = ue_wrap::world_identity::CurrentWorld();
            for (void* actor : R::FindObjectsByClass(cls)) {
                if (R::IsLive(actor) && ue_wrap::world_identity::WorldOf(actor) == world)
                    out.insert(coop::element::Registry::Get().EidForActor(actor));
            }
        };
        collect(L"prop_arirGun_C", result.gun);
        collect(L"prop_food_shrimp_C", result.shrimp);
    });
    return result;
}

bool EntryMatched(const EntryOutcome& before, const EntryOutcome& now, bool toe, std::string& evidence) {
    evidence = std::to_string(now.audio - before.audio);
    if (!toe) return now.audio == before.audio + 1;
    std::vector<uint32_t> gun, shrimp;
    std::set_difference(now.gun.begin(), now.gun.end(), before.gun.begin(), before.gun.end(), std::back_inserter(gun));
    std::set_difference(now.shrimp.begin(), now.shrimp.end(), before.shrimp.begin(), before.shrimp.end(), std::back_inserter(shrimp));
    evidence += "/" + std::to_string(now.delayed - before.delayed);
    for (auto id : gun) evidence += " gun=" + std::to_string(id);
    for (auto id : shrimp) evidence += " shrimp=" + std::to_string(id);
    using EL = coop::element::Registry;
    return now.audio == before.audio + 1 && now.delayed == before.delayed + 1 && gun.size() == 1 && shrimp.size() == 1 &&
        EL::IsAllowedHostAllocatedEid(gun.front()) && EL::IsAllowedHostAllocatedEid(shrimp.front());
}

// This paired fixture arms the real story row and moves actual players into its native volume.
// The fallback variant turns off only the host puppet's incidental overlap callbacks to exercise
// the same incoming pose path when its UE overlap notification is missing.
void RunStoryEntrants(const std::string& entrants) {
    const bool toe = entrants == "toe";
    const char* tag = toe ? "toe-stab" : "call0-roar";
    const wchar_t* boxName = toe ? L"TB_event_arirToe" : L"TB_event_bigmRoar";
    const wchar_t* rowName = toe ? L"toeStab" : L"call0";
    const bool host = !IsClientRole();
    const bool simultaneous = entrants == "simultaneous";
    const bool fallback = entrants == "fallback";
    if (!(host ? disc_drill::HostWorldUp() : disc_drill::ClientJoined())) return;
    const bool outside = PS::WaitFor("local pawn outside the story box", 25, [&] {
        bool placed = false;
        OnGameThread([&] { placed = PlaceAtStoryBox(boxName, false); });
        return placed;
    });
    if (!outside) return;
    const EntryOutcome before = ReadEntryOutcome(host, toe);
    auto peerInBox = [boxName] {
        const auto* peer = coop::players::Registry::Get().Puppet(1);
        return peer && peer->HasPose() && E::PlayerTouchesBox(E::RootComponentOf(peer->GetActor()),
            StoryBoxComponent(StoryBox(boxName))).value_or(false);
    };
    std::string go;
    if (host) {
        if (!PS::Await("roar_outside", 240)) return;
        if (!PS::WaitFor("host received the guest's outside pose", 25, [&] {
            bool ready = false;
            OnGameThread([&] {
                const auto* peer = coop::players::Registry::Get().Puppet(1);
                if (!peer || !peer->HasPose() || peerInBox()) return;
                ready = !fallback || E::SetActorEnableCollision(peer->GetActor(), false);
            });
            return ready;
        })) return;
        if (!coop::event_fire_sync::HostFire(coop::event_fire_sync::FireKind::RunEvent, rowName, L"None")) {
            RV::Say(tag, RV::Outcome::Invalid, "could not arm %ls through runEvent", rowName);
            return;
        }
        if (!PS::WaitFor("the native story box is armed", 20, [&] {
            bool armed = false;
            OnGameThread([&] {
                auto* box = StoryBoxComponent(StoryBox(boxName));
                const int mode = box ? E::GetComponentCollisionEnabled(box) : 0;
                armed = mode == 1 || mode == 3;
            });
            return armed;
        })) return;
        go = std::to_string(::GetTickCount64() + 1500);
        PS::Mark("roar_enter", go);
    } else {
        PS::Mark("roar_outside");
        if (!PS::AwaitText("roar_enter", go, 70)) return;
    }
    if (!host || simultaneous) {
        const uint64_t start = std::strtoull(go.c_str(), nullptr, 10);
        while (::GetTickCount64() < start) ::Sleep(10);
        bool placed = false;
        OnGameThread([&] { placed = PlaceAtStoryBox(boxName, true); });
        if (!placed) { RV::Say(tag, RV::Outcome::Invalid, "could not move local pawn into the story box"); return; }
    }
    if (!host) {
        std::string seen;
        PS::WaitFor("native story sounds and applicable rewards on guest", 15, [&] {
            return EntryMatched(before, ReadEntryOutcome(host, toe), toe, seen);
        }, false);
        ::Sleep(1000);
        EntryMatched(before, ReadEntryOutcome(host, toe), toe, seen);
        PS::Mark("roar_count", seen);
        return;
    }
    if (!PS::WaitFor("guest capsule touching the story box on host", 15, [&] {
        bool touching = false;
        OnGameThread([&] { touching = peerInBox(); });
        return touching;
    })) return;
    std::string guest;
    if (!PS::AwaitText("roar_count", guest, 25)) return;
    int shots = -1;
    OnGameThread([&] {
        static R::InstanceOffset shotsField(L"N");
        void* actor = StoryBox(boxName);
        const int offset = actor ? shotsField.Of(actor) : -1;
        if (offset >= 0) shots = *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(actor) + offset);
    });
    std::string sent;
    const bool matched = EntryMatched(before, ReadEntryOutcome(host, toe), toe, sent) && sent == guest;
    RV::Say(tag, matched && shots == 0 ? RV::Outcome::Pass : RV::Outcome::Fail,
            "%s entry: host=[%s] guest=[%s] remaining shots=%d",
            entrants.c_str(), sent.c_str(), guest.c_str(), shots);
}

// An armed host overlap is consumed once. The listener has not crossed the trigger.
void RunRoar() {
    const std::string entrants = coop::config::ReadEnv("VOTVCOOP_STORY_ROAR_ENTRANTS");
    if (entrants == "guest" || entrants == "simultaneous" || entrants == "fallback") {
        RunStoryEntrants(entrants);
        return;
    }
    constexpr const char* tag = "call0-roar";
    if (IsClientRole()) {
        if (!disc_drill::ClientJoined()) return;
        PS::Mark("roar_ready");
        const bool arrived = PS::WaitFor("the host's roar graph", kStepSec, [] {
            unsigned count = 0;
            OnGameThread([&] { count = WS::GetCounts().roarsPlayed; });
            return count == 1;
        }, false);
        PS::Mark("roar_seen", arrived ? "1" : "0");
        return;
    }
    if (!disc_drill::HostWorldUp() || !PS::Await("roar_ready", 240)) return;
    if (!coop::dev::event_force::ForceNow("call0")) {
        RV::Say(tag, RV::Outcome::Invalid, "could not arm the host's roar volume");
        return;
    }
    std::string seen;
    if (!PS::AwaitText("roar_seen", seen, kStepSec + 20)) return;
    unsigned sent = 0;
    OnGameThread([&] { sent = WS::GetCounts().roarsSent; });
    RV::Say(tag, sent == 1 && seen == "1" ? RV::Outcome::Pass : RV::Outcome::Fail,
            "native overlap on host: %u roar(s); client native graph: %s", sent, seen.c_str());
}

void RunRejoin() {
    if (!disc_drill::HostPuppetUp()) return;
    // The host says at the edge how many events it sent: none, and nothing can arrive, so the noisers are counted at once; some,
    // and its dispatch here is the event, after which the noisers are counted at once (they spawn inside it). A bound passing
    // without the dispatch is INVALID (timeout=1).
    std::string decision;
    if (!PS::AwaitText("replay_decision", decision, kStepSec)) return;
    const unsigned sent = static_cast<unsigned>(std::strtoul(decision.c_str(), nullptr, 10));
    const bool arrived = !sent || PS::WaitFor("the host's active noisers here", kAlienSec, [sent] {
        return NoiserBirths() >= sent;
    }, false);
    const size_t most = NoisersNow();
    UE_LOGI("world-sound: REJOIN the noisers around this player: %zu (the host sent %s)", most, sent ? "an event" : "none");
    PS::Mark("rejoin_done", "most=" + std::to_string(most) + " timeout=" + std::to_string(arrived ? 0 : 1));
    if (!PS::Await("noisers_gone", 45)) return;
    const bool clean = PS::WaitFor("the last restored noiser to retire", 10, [sent] {
        unsigned ends = 0;
        OnGameThread([&] { ends = coop::noiser_sync::Ends(); });
        return ends == sent && NoisersGone();
    }, false);
    PS::Mark("noisers_clean", clean ? "yes" : "no");
    UE_LOGI("world-sound: REJOIN DONE");
}

}  // namespace

DWORD WINAPI WorldSoundThread(LPVOID /*arg*/) {
    const std::string arm = Arm();
    if (!PS::Begin(arm == "knock" ? "vent-knock" : arm == "roar" ? "call0-roar" : arm == "toe" ? "toe-stab" :
                   arm == "join" ? kTagJoin : kTag)) return 0;
    if (arm == "knock") { RunKnock(); return 0; }
    if (arm == "roar") { RunRoar(); return 0; }
    if (arm == "toe") { RunStoryEntrants(arm); return 0; }
    const bool join = arm == "join";
    if (!IsClientRole()) {
        if (join) RunJoinHost();
        else RunHost();
    } else if (!join) {
        RunClient();
    } else if (coop::config::ReadEnv("VOTVCOOP_WORLD_SOUND_DRILL_REJOIN") == "1") {
        RunRejoin();
    } else {
        RunJoinClient();
    }
    return 0;
}

}  // namespace harness::autotest
