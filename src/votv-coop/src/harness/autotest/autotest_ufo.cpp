// harness/autotest/autotest_ufo.cpp -- TEST-ONLY: the ambient UFOs' rolled paths cross from the host to a client's
// copies. A verdict is decided by an event; a bound passing with none is INVALID. Armed by the row ufo_drill on both
// peers (VOTVCOOP_CAN_DIR).
//   1     The host calls the gamemode's own ufo_ball (once, until a ball is listed) and waits for it to stand enrolled
//         (the route the game takes: its spawn is the EX drain's, where the lane sends the path), then runs the Midas
//         UFO, whose take-off is its own UfoEvent on the same ordered lane. The client waits for the Midas run (the
//         fence): the path sent before it has arrived by then or never will, so the client says FAIL there when none
//         came. Past the fence it waits for the path to be applied and compares the copy's with the host's:
//         `rig: VERDICT ufo PASS|FAIL|INVALID`. Red: ufo_path_send_off (host). The boo is not driven: the gamemode's
//         ufo_boo needs day 21 and a night hour (mainGamemode ufo_boo, timeZ), which a fresh game never has and the
//         gamemode has no setter for; its path sync is unmeasured.
//   join  With the rig's --rejoin. The host holds a ball (its tick off, so it still flies at the joiner's ready edge),
//         the client leaves and comes back; at the ready edge the host must have sent the joiner a path, and the
//         rejoined client (VOTVCOOP_UFO_DRILL_REJOIN=1) must apply it and read the host's path off its copy:
//         `rig: VERDICT ufo-join ...`. Red: ufo_path_send_off (host).

#include "harness/autotest.h"
#include "disc_drills.h"      // co-located private headers (src tree, not include/)
#include "gt_wait.h"
#include "rejoin_steps.h"
#include "harness/autotest/peer_signal.h"
#include "harness/session_runtime.h"
#include "coop/dev/set_clock.h"
#include "coop/player/players_registry.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/engine/world_identity.h"
#include <sstream>
#include <iomanip>

#include "coop/config/config.h"
#include "coop/config/config_registry.h"
#include "coop/element/death_seam.h"
#include "coop/element/registry.h"
#include "coop/session/rig_verdict.h"
#include "coop/world/ufo_sync.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_pawn.h"   // DestroyActor
#include "ue_wrap/world/keyed_objects.h"
#include "ue_wrap/world/world_singleton.h"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace harness::autotest {
namespace {

namespace R  = ue_wrap::reflection;
namespace E  = ue_wrap::engine;
namespace EL = coop::element;
namespace PS = harness::autotest::peer_signal;
namespace RV = coop::rig_verdict;
namespace US = coop::ufo_sync;
using disc_drill::OnGameThread;

constexpr const char* kTag = "ufo";
constexpr const char* kTagJoin = "ufo-join";
constexpr int kStepSec = 120;
constexpr int kSummonSec = 90;  // INVALID bound: the gamemode's own timer rolls a chance, so it is called until a UFO comes

std::string Arm() { return coop::config::ResolveEnum(coop::config_registry::rows::ufo_drill); }

// A path as the two peers compare it: how many points and the sum of each axis.
struct Sum {
    uint32_t n = 0;
    float x = 0.f, y = 0.f, z = 0.f;
};

Sum SumOf(const std::vector<ue_wrap::FVector>& pts) {
    Sum s;
    s.n = static_cast<uint32_t>(pts.size());
    for (const ue_wrap::FVector& v : pts) {
        s.x += v.X;
        s.y += v.Y;
        s.z += v.Z;
    }
    return s;
}

std::string Text(uint32_t eid, const Sum& s) {
    char b[128];
    std::snprintf(b, sizeof(b), "%u %u %.3f %.3f %.3f", eid, s.n, s.x, s.y, s.z);
    return b;
}

bool Parse(const char* text, uint32_t& eid, Sum& s) {
    return sscanf_s(text, "%u %u %f %f %f", &eid, &s.n, &s.x, &s.y, &s.z) == 5;
}

bool Same(const Sum& a, const Sum& b) {
    return a.n == b.n && std::fabs(a.x - b.x) < 1.f && std::fabs(a.y - b.y) < 1.f && std::fabs(a.z - b.z) < 1.f;
}

// The first live UFO of one of the classes; its element id, or kInvalidId while it is not enrolled yet.
void* FirstLive(std::initializer_list<const wchar_t*> classes, uint32_t& eid) {
    struct Ctx { void* found = nullptr; uint32_t eid = EL::kInvalidId; } ctx;
    for (const wchar_t* cls : classes) {
        void* c = ue_wrap::object_index::ClassByName(cls);
        if (!c) continue;
        ue_wrap::object_index::ForEachInstance(c, [](void* p, void* obj, int32_t) {
            auto& x = *static_cast<Ctx*>(p);
            if (x.found || !obj || !R::IsLive(obj) || R::NameStartsWith(R::NameOf(obj), L"Default__")) return;
            x.found = obj;
            x.eid = static_cast<uint32_t>(EL::Registry::Get().EidForActor(obj));
        }, &ctx);
        if (ctx.found) break;
    }
    eid = ctx.eid;
    return ctx.found;
}

bool CallGamemode(const wchar_t* fn) {
    void* gm = ue_wrap::world_singleton::Gamemode();
    void* f = gm ? R::FindFunction(R::ClassOf(gm), fn) : nullptr;
    ue_wrap::ParamFrame frame(f);
    return f && frame.valid() && ue_wrap::Call(gm, frame);
}

// The gamemode's own timer function, called while no UFO of the classes is listed (it rolls a chance, and a fresh
// instance is listed from the next pass), then waited on until the UFO stands enrolled (the drain that enrols it has
// run: the spawn and the path went out in the same task). The path is read off the host's UFO. False when the bound
// passed.
bool Summon(const wchar_t* fn, std::initializer_list<const wchar_t*> classes, uint32_t& eid, Sum& sum, void** actorOut) {
    return PS::WaitFor("the gamemode's UFO enrolled", kSummonSec, [&] {
        bool found = false;
        OnGameThread([&] {
            void* a = FirstLive(classes, eid);
            if (!a) {
                CallGamemode(fn);
                return;
            }
            std::vector<ue_wrap::FVector> pts;
            if (eid != EL::kInvalidId && US::DevReadPath(a, pts)) {
                sum = SumOf(pts);
                if (actorOut) *actorOut = a;
                found = true;
            }
        });
        return found;
    });
}

bool RunMidas() {
    bool ran = false;
    OnGameThread([&] {
        void* midas = ue_wrap::keyed_objects::Resolve(L"midasufo");
        ue_wrap::ParamFrame f(midas ? R::FindFunction(R::ClassOf(midas), L"runTrigger") : nullptr);
        if (f.valid()) {
            f.Set<int32_t>(L"index", 0);
            ran = ue_wrap::Call(midas, f);
        }
    });
    return ran;
}

// This peer's copy of the UFO `eid`: its path summary, once the copy reads one. Game thread.
bool ReadCopySum(uint32_t eid, Sum& out) {
    void* copy = EL::LiveActorOfType(static_cast<EL::ElementId>(eid), EL::ElementType::WorldActor);
    std::vector<ue_wrap::FVector> pts;
    if (!copy || !US::DevReadPath(copy, pts)) return false;
    out = SumOf(pts);
    return true;
}

// The same, from the drill's thread.
bool CopySum(uint32_t eid, Sum& out) {
    bool ok = false;
    OnGameThread([&] { ok = ReadCopySum(eid, out); });
    return ok;
}

// The cause of a world actor's end, as the engine's drain hands it out (the host's and a client's copy alike).
void OnWorldActorEnd(const coop::element::death_seam::Death& d) {
    UE_LOGI("ufo-drill: world actor eid %u ended (mirror=%d, streamed out=%d)", static_cast<unsigned>(d.eid), d.mirror ? 1 : 0,
            d.streamedOut ? 1 : 0);
}

// The copy of the UFO `eid` here, by the registry's own index liveness (LiveActorOfType): no object is read through a
// pointer the engine may have freed. The first time it reads not live after it was, the registry row and the pointer are
// said once, the pointer only printed and its slot asked by index.
// Game thread only (its callers wait through WaitGT, which already runs the check there): an OnGameThread inside it
// would ask the game thread to run a task from the game thread, which RunAndWait answers kTaskFaulted unrun.
bool CopyLive(uint32_t eid) {
    static bool s_wasLive = false, s_said = false;
    const bool live = EL::LiveActorOfType(static_cast<EL::ElementId>(eid), EL::ElementType::WorldActor) != nullptr;
    if (live) {
        s_wasLive = true;
    } else if (s_wasLive && !s_said) {
        s_said = true;
        EL::Element* row = EL::Registry::Get().Get(static_cast<EL::ElementId>(eid));
        void* act = row ? row->GetActor() : nullptr;
        UE_LOGI("ufo-drill: copy eid %u is not live any more: registry row=%d, actor=%p, its slot live=%d", eid, row ? 1 : 0, act,
                row && act && R::IsLiveByIndex(act, row->GetInternalIdx()) ? 1 : 0);
    }
    return live;
}

// ---- 1 ----

void RunHost() {
    if (!disc_drill::HostWorldUp()) return;
    if (!PS::Await("client_ready", 480)) return;
    if (!WaitGT("the client's slot world-ready", 120, [] { return harness::session_runtime::Session().IsSlotWorldReady(1); })) return;
    uint32_t ballEid = 0;
    Sum ball;
    if (!Summon(L"ufo_ball", {L"ufo_ballfo_C"}, ballEid, ball, nullptr)) return;
    UE_LOGI("ufo-drill: HOST ball eid %u, path %hs", ballEid, Text(ballEid, ball).c_str());
    PS::Mark("ufos", Text(ballEid, ball));
    if (!PS::Await("copies", kStepSec)) return;
    // The fence: the Midas take-off is a UfoEvent after the ball's path, on the same ordered lane.
    if (!RunMidas()) {
        RV::Say(kTag, RV::Outcome::Invalid, "the level's Midas UFO could not be run: no fence for the path");
        return;
    }
    UE_LOGI("ufo-drill: HOST ran the Midas UFO after the path -- the fence");
    std::string done;
    if (!PS::AwaitText("client_done", done, kStepSec)) return;
    if (done[0] != 'P') return;  // the client said its FAIL where it was decided
    US::Counters c;
    OnGameThread([&] { c = US::Read(); });
    RV::Say(kTag, RV::Outcome::Pass, "a ball flew the host's path on the client (the host sent %u path(s))", c.pathsSent);
    UE_LOGI("ufo-drill: DONE on host");
}

void RunClient() {
    if (!disc_drill::HostPuppetUp() || !disc_drill::ClientJoined()) return;
    OnGameThread([] { coop::element::death_seam::Subscribe(EL::ElementType::WorldActor, &OnWorldActorEnd); });
    PS::Mark("client_ready");
    std::string text;
    if (!PS::AwaitText("ufos", text, kStepSec)) return;
    uint32_t ballEid = 0;
    Sum ball;
    if (!Parse(text.c_str(), ballEid, ball)) {
        RV::Say(kTag, RV::Outcome::Invalid, "the host's UFO summary '%s' does not parse", text.c_str());
        return;
    }
    if (!WaitGT("the host's ball copy", 60, [&] { return CopyLive(ballEid); })) return;
    PS::Mark("copies");
    // The check latches at the event: the moment the lane has applied the path to the copy, the copy's path is read, there
    // and then (the ball destroys itself about 31 s after it, so a later read would find nothing). The fence is the host's
    // Midas run, sent after the path on the same ordered lane: it arriving with no path received is the FAIL.
    bool have = false;
    Sum mine;
    if (!WaitGT("the ball's path applied to its copy", kStepSec, [&] {
            const US::Counters c = US::Read();
            if (!have && c.pathsApplied >= 1) have = ReadCopySum(ballEid, mine);
            return have || (c.midasRuns >= 1 && c.pathsReceived < 1);
        }))
        return;
    if (!have) {
        RV::Say(kTag, RV::Outcome::Fail, "the host's Midas run arrived and the ball's path, sent before it, had not");
        PS::Mark("client_done", "F");
        return;
    }
    if (!Same(ball, mine)) {
        RV::Say(kTag, RV::Outcome::Fail, "the copy flies another path than the host's: %s vs %s", Text(ballEid, ball).c_str(),
                Text(ballEid, mine).c_str());
        PS::Mark("client_done", "F");
        return;
    }
    PS::Mark("client_done", "P");
    UE_LOGI("ufo-drill: DONE on client");
}

// ---- join ----

void RunJoinHost() {
    if (!disc_drill::HostWorldUp()) return;
    if (!PS::Await("client_ready", 480)) return;
    if (!WaitGT("the client's slot world-ready", 120, [] { return harness::session_runtime::Session().IsSlotWorldReady(1); })) return;
    uint32_t eid = 0;
    Sum ball;
    void* actor = nullptr;
    OnGameThread([] { coop::element::death_seam::Subscribe(EL::ElementType::WorldActor, &OnWorldActorEnd); });
    if (!Summon(L"ufo_ball", {L"ufo_ballfo_C"}, eid, ball, &actor)) return;
    // Held where it is: its tick off, and its lifespan cleared too (the ball carries InitialLifeSpan 60, an engine timer the
    // tick does not stop; zero is no expiry), so it is still flying when the next life's ready edge comes.
    bool lifeCleared = false;
    OnGameThread([&] {
        E::SetActorTickEnabled(actor, false);
        lifeCleared = E::SetActorLifeSpan(actor, 0.f);
    });
    UE_LOGI("ufo-drill: HOST the held ball's lifespan cleared=%d", lifeCleared ? 1 : 0);
    UE_LOGI("ufo-drill: HOST holds ball eid %u, path %hs", eid, Text(eid, ball).c_str());
    PS::Mark("held");
    if (!PS::Await("client_done", kStepSec)) return;
    const uint32_t gen = rejoin::FirstLifeGen();
    PS::Mark("host_ack");
    uint32_t sent0 = 0, sentAtEdge = 0;   // the counter is monotonic, so the delta cannot underflow
    OnGameThread([&] { sent0 = US::Read().pathsSent; });
    if (!rejoin::AwaitNextLifeReady(gen, [&] { sentAtEdge = US::Read().pathsSent - sent0; })) return;
    // The ball itself is asked, not the registry: the last client's leave drained its element, and the joiner's edge enrols it again
    // under a new id, which is the id the joiner's copy carries.
    bool flying = false;
    uint32_t edgeEid = EL::kInvalidId;
    OnGameThread([&] {
        flying = R::IsLive(actor);
        if (flying) edgeEid = static_cast<uint32_t>(EL::Registry::Get().EidForActor(actor));
    });
    UE_LOGI("ufo-drill: HOST the rejoined client's world is up; %u path(s) sent at its edge", sentAtEdge);
    if (!flying) {
        RV::Say(kTagJoin, RV::Outcome::Invalid, "the held ball was gone at the client's ready edge");
        return;
    }
    // Decided at the edge: a UFO still flying and no path told to the joiner cannot change later.
    if (sentAtEdge == 0) {
        RV::Say(kTagJoin, RV::Outcome::Fail, "the host's ball was flying at the client's ready edge and the host sent the joiner no path");
        return;
    }
    PS::Mark("path_sent", Text(edgeEid, ball));
    std::string done;
    if (!PS::AwaitText("rejoin_done", done, kStepSec)) return;
    OnGameThread([&] { E::DestroyActor(actor); });
    if (done[0] == 'P') RV::Say(kTagJoin, RV::Outcome::Pass, "the joiner's ball copy flies the host's path (%u path(s) sent at its edge)", sentAtEdge);
    UE_LOGI("ufo-drill: JOIN DONE on host");
}

void RunJoinClient() {
    if (!disc_drill::HostPuppetUp() || !disc_drill::ClientJoined()) return;
    PS::Mark("client_ready");
    if (!PS::Await("held", kStepSec)) return;
    PS::Mark("client_done");
    PS::Await("host_ack", 60);
    rejoin::LeaveForRejoin("ufo drill: life 1 leaves for the rejoin");
    UE_LOGI("ufo-drill: DONE on client");
}

void RunRejoin() {
    if (!disc_drill::HostPuppetUp()) return;
    OnGameThread([] { coop::element::death_seam::Subscribe(EL::ElementType::WorldActor, &OnWorldActorEnd); });
    std::string text;
    if (!PS::AwaitText("path_sent", text, kStepSec)) return;   // the host's path reached the edge: the joiner's must come
    uint32_t eid = 0;
    Sum host;
    if (!Parse(text.c_str(), eid, host)) {
        PS::Mark("rejoin_done", "F bad text");
        return;
    }
    // Latched at the event, as in the first arm: the path is read the moment the lane has applied it to the copy.
    bool have = false;
    Sum mine;
    if (!WaitGT("the joiner's ball copy", 60, [&] { return CopyLive(eid); }) ||
        !WaitGT("the host's path applied to the copy", kStepSec, [&] {
            if (!have && US::Read().pathsApplied >= 1) have = ReadCopySum(eid, mine);
            return have;
        })) {
        PS::Mark("rejoin_done", "I");
        return;
    }
    const bool same = Same(host, mine);
    UE_LOGI("ufo-drill: REJOIN the copy reads %hs, the host's %hs", Text(eid, mine).c_str(), Text(eid, host).c_str());
    if (!same) RV::Say(kTagJoin, RV::Outcome::Fail, "the joiner's ball copy flies another path than the host's (%s vs %s)", Text(eid, mine).c_str(), Text(eid, host).c_str());
    PS::Mark("rejoin_done", same ? "P" : "F");
    UE_LOGI("ufo-drill: REJOIN DONE");
}

struct FlightCase {const char* name; const wchar_t* verb; const wchar_t* cls; const wchar_t* component; int hour;};
const FlightCase variants[]={
    {"boo",L"ufo_boo",L"ufo_boofo_spawn1_C",L"ufoAnchor",23},
    {"pill",L"ufo_pill",L"ufo_pillfo_C",L"center",23},
    {"joel",L"ufo_joel",L"ufo_joel_C",L"point_a1",10},
};
float FlightGap(ue_wrap::FVector a,ue_wrap::FVector b) {
    float x=a.X-b.X,y=a.Y-b.Y,z=a.Z-b.Z;
    return std::sqrt(x*x+y*y+z*z);
}
bool Visual(uint32_t eid,const FlightCase& row,ue_wrap::FVector& at,uint64_t* sampledAt=nullptr) {
    bool ok=false;
    OnGameThread([&] {
        void* actor=EL::LiveActorOfType(eid,EL::ElementType::WorldActor);
        if (!actor || R::ClassNameOf(actor)!=row.cls) return;
        int off=R::FindPropertyOffset(R::ClassOf(actor),row.component);
        if (off<0) return;
        void* mesh=*reinterpret_cast<void**>(static_cast<char*>(actor)+off);
        ok=mesh && R::IsLive(mesh) && E::TryGetComponentLocation(mesh,at);
        if (sampledAt) *sampledAt=GetTickCount64();
    });
    return ok;
}
bool Variant(const FlightCase& row,bool host) {
    std::string key(row.name);
    auto sig=[&](const char* name){return key+"_"+name;};
    uint32_t eid=EL::kInvalidId;
    std::vector<ue_wrap::FVector> path;
    bool pathOk=true;
    if (host) {
        if (!PS::Await(sig("ready").c_str(),260)) return false;
        if (key=="joel") OnGameThread([] {
            auto member=[](void* object,const wchar_t* field)->void* {
                int off=object?R::FindPropertyOffset(R::ClassOf(object),field):-1;
                auto* value=off<0?nullptr:*reinterpret_cast<void**>(static_cast<char*>(object)+off);
                return value && R::IsLive(value)?value:nullptr;
            };
            auto* pawn=coop::players::Registry::Get().Local();
            auto* tower=member(ue_wrap::world_singleton::Gamemode(),L"radiotower");
            auto* top=member(tower,L"topPoint");
            ue_wrap::FVector at{};
            if (pawn && top && E::TryGetComponentLocation(top,at)) {
                auto* movement=member(pawn,L"CharacterMovement");
                ue_wrap::ParamFrame hold(movement?R::FindDispatchFunctionCached(R::ClassOf(movement),L"DisableMovement"):nullptr);
                if (hold.valid()) ue_wrap::Call(movement,hold);
                E::SetActorLocation(pawn,at);
                UE_LOGI("flight-pair: host at the tower top for Joel's native 400 cm proximity check");
            }
        });
        coop::dev::set_clock::SetClock(24,row.hour,20);
        Sleep(1500);
        bool found=PS::WaitFor("host native UFO timer and enrolled ship",45,[&] {
            bool ok=false;
            OnGameThread([&] {
                void* obj=FirstLive({row.cls},eid);
                if (!obj) {CallGamemode(row.verb); return;}
                if (eid==EL::kInvalidId) return;
                ok=key!="boo" || (US::DevReadPath(obj,path) && !path.empty());
            });return ok;
        },false);
        std::ostringstream out;out<<std::setprecision(9)<<eid<<' '<<path.size();
        for (auto v:path) out<<' '<<v.X<<' '<<v.Y<<' '<<v.Z;
        PS::Mark(sig("born").c_str(),found?out.str():"missing");
        if (!found) return false;
    } else {
        PS::Mark(sig("ready").c_str());
        std::string text;
        if (!PS::AwaitText(sig("born").c_str(),text,75)) return false;
        std::istringstream in(text); unsigned n=0;
        if (!(in>>eid>>n) || n>255) return false;
        path.resize(n);
        for (auto& v:path) if (!(in>>v.X>>v.Y>>v.Z)) return false;
        pathOk=PS::WaitFor("client has same ship and every rolled spline point",15,[&] {
            bool ok=false;
            OnGameThread([&] {
                void* actor=EL::LiveActorOfType(eid,EL::ElementType::WorldActor);
                if (!actor || R::ClassNameOf(actor)!=row.cls) return;
                if (key!="boo") {ok=true;return;}
                std::vector<ue_wrap::FVector> actual;
                if (!US::DevReadPath(actor,actual) || actual.size()!=path.size()) return;
                for (size_t i=0;i<path.size();++i) if (FlightGap(actual[i],path[i])>1.f) return;
                ok=true;
            });return ok;
        },false);
        PS::Mark(sig("copy").c_str(),pathOk?"ok":"missing");
    }
    unsigned long long sampleAt=0;
    if (host) {
        std::string has;
        PS::AwaitText(sig("copy").c_str(),has,42);
        pathOk=has=="ok";
        ue_wrap::FVector start{},current{};
        bool moving=Visual(eid,row,start) && PS::WaitFor("visible native movement",35,[&]{return Visual(eid,row,current) && FlightGap(start,current)>10.f;},false);
        sampleAt=moving?GetTickCount64()+900:0;
        PS::Mark(sig("sample").c_str(),std::to_string(sampleAt));
    } else {
        std::string time;
        if (!PS::AwaitText(sig("sample").c_str(),time,60)) return false;
        std::istringstream(time)>>sampleAt;
    }
    ue_wrap::FVector pose[2]{};
    uint64_t sampledAt[2]{};
    bool read=sampleAt!=0;
    for (int i=0;i<2 && read;++i) {
        auto deadline=sampleAt+700*i;
        while (GetTickCount64()<deadline) Sleep(8);
        read=Visual(eid,row,pose[i],&sampledAt[i]);
    }
    if (!host) {
        std::ostringstream out;out<<std::setprecision(9);
        for (auto v:pose) out<<v.X<<' '<<v.Y<<' '<<v.Z<<' ';
        out<<sampledAt[0]<<' '<<sampledAt[1];
        PS::Mark(sig("position").c_str(),read?out.str():"missing");
        return read && pathOk;
    }
    std::string captured;
    PS::AwaitText(sig("position").c_str(),captured,25);
    std::istringstream in(captured);ue_wrap::FVector guest[2]{};
    for (auto& v:guest) if (!(in>>v.X>>v.Y>>v.Z)) read=false;
    uint64_t peerAt[2]{};
    if (!(in>>peerAt[0]>>peerAt[1])) read=false;
    if (read) UE_LOGI("flight-pair: %s samples game-thread guest-host %lld/%lld ms, host XYZ %.0f %.0f %.0f -> %.0f %.0f %.0f",
        row.name,static_cast<long long>(peerAt[0])-static_cast<long long>(sampledAt[0]),
        static_cast<long long>(peerAt[1])-static_cast<long long>(sampledAt[1]),
        pose[0].X,pose[0].Y,pose[0].Z,pose[1].X,pose[1].Y,pose[1].Z);
    float travel=FlightGap(pose[0],pose[1]),error=(std::max)(FlightGap(pose[0],guest[0]),FlightGap(pose[1],guest[1]));
    bool ok=read && pathOk && travel>5.f && FlightGap(guest[0],guest[1])>5.f && error<30.f+travel*0.5f;
    UE_LOGI("flight-pair: %s %s eid=%u path=%zu pathMatch=%d read=%d travel=%.1f cm/700ms maxGap=%.1f cm",
        row.name,ok?"MATCH":"UNCONFIRMED",eid,path.size(),pathOk,read,travel,error);
    return ok;
}
struct MidasView {bool active=false;float phase=0;ue_wrap::FVector at{};};
bool ReadMidas(MidasView& view) {
    bool ok=false;
    OnGameThread([&] {
        auto* obj=ue_wrap::keyed_objects::Resolve(L"midasufo");
        if (!obj) return;
        auto* cls=R::ClassOf(obj);
        int a=R::FindPropertyOffset(cls,L"a"),f=R::FindPropertyOffset(cls,L"forward"),b=-1;
        uint8_t mask=0;
        if (a<0 || f<0 || !R::FindBoolProperty(cls,L"active",b,mask)) return;
        auto* bytes=static_cast<uint8_t*>(obj);
        auto* part=*reinterpret_cast<void**>(bytes+f);
        if (!part || !R::IsLive(part) || !E::TryGetComponentLocation(part,view.at)) return;
        view.active=(bytes[b]&mask)!=0;
        view.phase=*reinterpret_cast<float*>(bytes+a);
        ok=std::isfinite(view.phase);
    });
    return ok;
}
void CheckMidas(bool host) {
    if (!(host?disc_drill::HostWorldUp():disc_drill::ClientJoined())) return;
    MidasView first,second;
    if (!PS::WaitFor("placed Midas before takeoff",35,[&]{return ReadMidas(first)&&!first.active;},false)) return;
    if (!host) PS::Mark("midas_ready");
    else if (!PS::Await("midas_ready",200) || !RunMidas()) return;
    bool began=PS::WaitFor("visible native Midas in flight",22,[&]{return ReadMidas(first)&&first.active&&first.phase>0;},false);
    if (!host) PS::Mark("midas_seen",began?"yes":"no");
    std::string text;uint64_t deadline=0;
    if (host) {
        if (!PS::AwaitText("midas_seen",text,35)) return;
        began=began&&text=="yes"; deadline=GetTickCount64()+850;
        PS::Mark("midas_time",std::to_string(deadline));
    } else if (PS::AwaitText("midas_time",text,35)) std::istringstream(text)>>deadline;
    while(GetTickCount64()<deadline) Sleep(8);
    bool moved=ReadMidas(second)&&second.active&&second.phase>first.phase&&FlightGap(first.at,second.at)>1.f;
    if (!host) {
        std::ostringstream out;out<<std::setprecision(9)<<moved<<' '<<second.phase<<' '<<second.at.X<<' '<<second.at.Y<<' '<<second.at.Z;
        PS::Mark("midas_sample",out.str());
    } else {
        if (!PS::AwaitText("midas_sample",text,15)) return;
        bool guest=false;float phase=-1;ue_wrap::FVector at{};
        std::istringstream in(text);in>>guest>>phase>>at.X>>at.Y>>at.Z;
        const float gap=FlightGap(second.at,at);
        UE_LOGI("midas-pair: active host=%d guest=%d hostPhase=%.5f guestPhase=%.5f forward gap=%.1f cm",moved,guest,second.phase,phase,gap);
        moved=moved&&guest&&std::abs(phase-second.phase)<0.02f&&gap<2000.f;
        // Only advance the disposable host near the end. The real tick performs the finish.
        OnGameThread([] {
            auto* obj=ue_wrap::keyed_objects::Resolve(L"midasufo");
            int a=obj?R::FindPropertyOffset(R::ClassOf(obj),L"a"):-1;
            if(a>=0) *reinterpret_cast<float*>(static_cast<char*>(obj)+a)=0.9999f;
        });
    }
    bool ended=PS::WaitFor("placed Midas switched off",25,[&]{MidasView view;return ReadMidas(view)&&!view.active;},false);
    if (!host) {PS::Mark("midas_end",ended?"yes":"no"); return;}
    ended=ended&&PS::AwaitText("midas_end",text,35)&&text=="yes";
    RV::Say("midas-flight",began&&moved&&ended?RV::Outcome::Pass:RV::Outcome::Fail,"takeoff=%d moving=%d end=%d",began,moved,ended);
}

void RunVariants(bool host) {
    if (!(host?disc_drill::HostWorldUp():disc_drill::ClientJoined())) return;
    unsigned count=0;
    for (const FlightCase& c:variants) count+=Variant(c,host);
    if (host) RV::Say("ufo-variants",count==3?RV::Outcome::Pass:RV::Outcome::Fail,"%u/3 moving visuals matched",count);
}

}  // namespace

DWORD WINAPI UfoDrillThread(LPVOID /*arg*/) {
    if (coop::config::ReadEnv("VOTVCOOP_UFO_MIDAS")=="1") {
        if (PS::Begin("midas-flight")) CheckMidas(!IsClientRole());
        return 0;
    }
    if (coop::config::ReadEnv("VOTVCOOP_UFO_VARIANTS")=="1") {
        if (PS::Begin("ufo-variants")) RunVariants(!IsClientRole());
        return 0;
    }
    const bool join = Arm() == "join";
    if (!PS::Begin(join ? kTagJoin : kTag)) return 0;
    if (!IsClientRole()) {
        if (join) RunJoinHost();
        else RunHost();
    } else if (!join) {
        RunClient();
    } else if (coop::config::ReadEnv("VOTVCOOP_UFO_DRILL_REJOIN") == "1") {
        RunRejoin();
    } else {
        RunJoinClient();
    }
    return 0;
}

}  // namespace harness::autotest
