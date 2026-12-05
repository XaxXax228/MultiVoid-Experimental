// coop/world/ufo_sync.cpp -- see coop/world/ufo_sync.h.
//
// The UFOs' graphs, from their bytecode (0.9.0n). ufo_ballfo_C: set(), run by its construction script and its begin
// play, turns `center` to a random yaw and puts its ends `a` and `b` at random; the tick carries `balls` from where it
// is to `b` and destroys the actor there (its ReceiveDestroyed ends the event). ufo_boofo_C (ufo_boofo_spawn1_C is a
// child with its own points): begin play builds `travelSpline` from its `points`, then gen() fills `flySpline` from
// it, each point turned a random angle round the path; the tick, switched on after 5 s, flies `ufo` along flySpline
// and ends the event and destroys the actor at the end. ufo_pillfo_C and ufo_joel_C fly timelines with no roll and
// end the event themselves before their destroy. midasufotest_C: runTrigger, while not active, sets it active, and
// its tick flies its spline once.

#include "coop/world/ufo_sync.h"
#include "story_ship_scene.h"
#include "hole_patrol_sync.h"
#include "ue_wrap/core/kismet_timer.h"

#include "coop/config/config.h"
#include "coop/config/config_registry.h"
#include "coop/element/registry.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "coop/net/net_clock.h"
#include "coop/world/creature_event_relay.h"
#include "coop/world/world_actor_sync.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/reflection_props.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/core/sdk_profile.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_timeline.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/world/keyed_objects.h"
#include "ue_wrap/world/spline.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

namespace coop::ufo_sync {
namespace {

namespace R  = ue_wrap::reflection;
namespace E  = ue_wrap::engine;
namespace OI = ue_wrap::object_index;
namespace sg = ue_wrap::script_gate;
namespace EL = coop::element;
namespace N  = coop::net;

UE_FACT_FN(kRowMidasRunTrigger, "ufo_sync", L"midasufotest_C", L"runTrigger", Declared);
constexpr int kTagMidas = 0x55464F01;  // 'UFO' 1

coop::net::Session* g_session = nullptr;
bool g_watched = false;
bool g_settled = false;

bool IsHost() { return g_session && g_session->role() == N::Role::Host; }
bool IsClient() { return g_session && g_session->role() == N::Role::Client; }

using N::NowMs;

enum class Kind : uint8_t { None, Ball, Boo, Pill, Joel, Morning, Borg, Igetis };

Kind KindOf(void* actor) {
    if (!actor) return Kind::None;
    const std::wstring n = R::ClassNameOf(actor);
    if (_wcsicmp(n.c_str(), L"ufo_ballfo_C") == 0) return Kind::Ball;
    if (_wcsicmp(n.c_str(), L"ufo_boofo_C") == 0 || _wcsicmp(n.c_str(), L"ufo_boofo_spawn1_C") == 0) return Kind::Boo;
    if (_wcsicmp(n.c_str(), L"ufo_pillfo_C") == 0) return Kind::Pill;
    if (_wcsicmp(n.c_str(), L"ufo_joel_C") == 0) return Kind::Joel;
    if (_wcsicmp(n.c_str(), L"morningUfo_C") == 0) return Kind::Morning;
    if (_wcsicmp(n.c_str(), L"rozitBorg_C") == 0) return Kind::Borg;
    if (_wcsicmp(n.c_str(), L"igetis_C") == 0) return Kind::Igetis;
    return Kind::None;
}

// A component member of `actor`, by its property name.
void* Component(void* actor, const wchar_t* name) {
    const int32_t off = R::FindPropertyOffset(R::ClassOf(actor), name);
    return off >= 0 ? *reinterpret_cast<void**>(static_cast<char*>(actor) + off) : nullptr;
}

ue_wrap::FVector RelLoc(void* comp) {
    return *reinterpret_cast<const ue_wrap::FVector*>(static_cast<const char*>(comp) +
                                                      ue_wrap::profile::off::USceneComponent_RelativeLocation);
}
ue_wrap::FRotator RelRot(void* comp) {
    return *reinterpret_cast<const ue_wrap::FRotator*>(static_cast<const char*>(comp) +
                                                       ue_wrap::profile::off::USceneComponent_RelativeRotation);
}

// The engine classes' own functions: FindFunction reads one class's list, so each is found on the class declaring it.
void* SceneFn(const wchar_t* name) {
    void* sc = R::FindClass(L"SceneComponent");
    return sc ? R::FindFunction(sc, name) : nullptr;
}

// The engine refuses to move a component that is not Movable once construction is over, so the ball's ends and turn
// keep what its construction script rolled (its begin play's own roll is refused the same way). The component is made
// Movable through the engine's own setter, once, before the first write; a UFO's parts end with the UFO.
void SetRelLoc(void* comp, const ue_wrap::FVector& v) {
    ue_wrap::ParamFrame f(SceneFn(L"K2_SetRelativeLocation"));
    if (!f.valid()) return;
    f.Set<ue_wrap::FVector>(L"NewLocation", v);
    f.Set<bool>(L"bTeleport", true);
    ue_wrap::Call(comp, f);
}
void SetRelRot(void* comp, const ue_wrap::FRotator& r) {
    ue_wrap::ParamFrame f(SceneFn(L"K2_SetRelativeRotation"));
    if (!f.valid()) return;
    f.Set<ue_wrap::FRotator>(L"NewRotation", r);
    f.Set<bool>(L"bTeleport", true);
    ue_wrap::Call(comp, f);
}

// ---- the host's paths ------------------------------------------------------------------------------------------
constexpr int32_t kMaxBooPoints = 255;

// What the host's copy rolled: a ball's turn and ends, or a boo's flight spline in its own (local) space.
bool ReadPath(void* ufo, Kind k, std::vector<ue_wrap::FVector>& out) {
    out.clear();
    if (k == Kind::Ball) {
        void* center = Component(ufo, L"center");
        void* a = Component(ufo, L"a");
        void* b = Component(ufo, L"b");
        if (!center || !a || !b) return false;
        const ue_wrap::FRotator r = RelRot(center);
        out.push_back({r.Pitch, r.Yaw, r.Roll});
        out.push_back(RelLoc(a));
        out.push_back(RelLoc(b));
        return true;
    }
    if (k != Kind::Boo) return false;
    return ue_wrap::spline::ReadLocalPoints(Component(ufo, L"flySpline"), kMaxBooPoints, out);  // local, as gen() adds them
}

// [dev red] ufo_path_send_off: the host sends no path, so a client's copy has none.
bool PathSendOff() {
    static const bool off = coop::config::ResolveFlag(coop::config_registry::rows::ufo_path_send_off);
    return off;
}

std::atomic<uint32_t> g_pathsSent{0}, g_pathsReceived{0}, g_pathsApplied{0}, g_midasRuns{0};

void SendPath(uint32_t eid, Kind k, const std::vector<ue_wrap::FVector>& pts, int slot) {
    if (!g_session) return;
    if (PathSendOff()) {
        UE_LOGW("ufo_sync: [dev red] ufo_path_send_off -- eid %u's path is NOT sent", eid);
        return;
    }
    const uint8_t total = static_cast<uint8_t>(pts.size());
    bool ok = true;
    for (size_t first = 0; first < pts.size(); first += N::kUfoEventMaxPoints) {
        N::UfoEventPayload p{};
        p.eid = eid;
        p.op = k == Kind::Ball ? N::kUfoEventBallPath : N::kUfoEventBooPath;
        p.first = static_cast<uint8_t>(first);
        p.count = static_cast<uint8_t>(std::min<size_t>(N::kUfoEventMaxPoints, pts.size() - first));
        p.total = total;
        for (uint8_t i = 0; i < p.count; ++i) {
            p.v[i][0] = pts[first + i].X;
            p.v[i][1] = pts[first + i].Y;
            p.v[i][2] = pts[first + i].Z;
        }
        ok = (slot >= 0 ? g_session->SendReliableToSlot(static_cast<uint8_t>(slot), N::ReliableKind::UfoEvent, &p,
                                                        sizeof(p))
                        : g_session->SendReliable(N::ReliableKind::UfoEvent, &p, sizeof(p))) && ok;
    }
    if (ok) g_pathsSent.fetch_add(1);
    UE_LOGI("ufo_sync: HOST sent %hs eid %u's path, %u point(s), to %hs (ok=%d)", k == Kind::Ball ? "ball" : "boo", eid,
            static_cast<unsigned>(total), slot >= 0 ? "a joiner" : "every client", ok ? 1 : 0);
}

// Read one enrolled UFO's path and send it, to every client (slot -1) or to one slot.
void SendPathOf(void* ufo, uint32_t eid, int slot) {
    const Kind k = KindOf(ufo);
    if (k != Kind::Ball && k != Kind::Boo) return;
    std::vector<ue_wrap::FVector> pts;
    if (!ReadPath(ufo, k, pts)) {
        UE_LOGW("ufo_sync: HOST could not read eid %u's path -- its copies get none (a ball copy stays parked, a boo "
                "copy flies its own roll)", eid);
        return;
    }
    SendPath(eid, k, pts, slot);
}

// Timelines start locally when a mirror materializes. A join in the middle must also
// learn the flight phase. The path stays on the existing ordered stream.
constexpr uint8_t kFlightPhase=4;
struct Flight {
    ue_wrap::CachedObjRef ref;
    uint32_t eid;
    uint64_t sampledAt=0;
    float progress=0.f, speed=0.f;
    bool direction=false;
    uint8_t patrolEntered=0;
    story_ship_scene::MorningSight sight;
};
std::vector<Flight> flights;
uint64_t nextPhase=0,nextLongPhase=0;
uint32_t loggedJoelHost=0,loggedJoelClient=0;
constexpr const wchar_t* joelPoints[]={L"point_a",L"point_b",L"point_a2",L"point_a1"};
void PutPoint(void* component,const float (&xyz)[3]) {
    if (!component) return;
    ue_wrap::ParamFrame move(SceneFn(L"K2_SetWorldLocation"));
    if (move.valid() && move.Set<ue_wrap::FVector>(L"NewLocation",{xyz[0],xyz[1],xyz[2]})) {
        move.Set<bool>(L"bTeleport",true);
        ue_wrap::Call(component,move);
    }
}
struct Phase { N::UfoEventPayload message; uint64_t since; };
std::vector<Phase> pendingPhases;
// Joel's native moveUfo update only moves point_A1 along one of two line
// segments. The flight clock can run at a different rate under load. Sample the
// real anchor on the host, including its switch of segment at mid-flight.
struct JoelMotion {
    ue_wrap::CachedObjRef actor;
    uint32_t eid=0;
    uint64_t at=0;
    float start[3]{}, end[3]{}, anchor[3]{};
    float progress=0.f, speed=0.f, transit=0.f;
    bool playing=false;
};
std::vector<JoelMotion> joels;

// The cooked Joel update applies EaseInOut with exponent 10 to a *linear*
// timeline track (keys at 0, 2, 10 and 15 seconds). Near the end of a leg,
// extrapolating world velocity overshoots badly. Extrapolate the track input
// recovered from the authoritative anchor, then evaluate the same easing.
float JoelEase(float input, float exponent) {
    const float nearEnd=(std::min)(input,1.f-input);
    const float eased=0.5f*std::pow(2.f*nearEnd,exponent);
    return input<0.5f?eased:1.f-eased;
}
void SampleJoel(N::UfoEventPayload& p, bool broadcast) {
    const bool direction=p.v[0][2]==1.f;
    const auto& start=p.v[direction?2:1];
    float length2=0.f, along=0.f;
    for (int i=0;i<3;++i) {
        const float segment=p.v[3][i]-start[i];
        length2+=segment*segment;
        along+=(p.v[4][i]-start[i])*segment;
    }
    const float progress=length2>1.f?std::clamp(along/length2,0.f,1.f):0.f;
    const float track=JoelEase(progress,0.1f);
    p.v[5][0]=track;
    auto flight=std::find_if(flights.begin(),flights.end(),[&](const Flight& f){return f.eid==p.eid;});
    if (flight==flights.end()) return;
    if (broadcast) {
        const uint64_t now=NowMs(), dt=now-flight->sampledAt;
        const bool continuous=flight->sampledAt && dt && dt<=500 && flight->direction==direction && p.v[0][1]==1.f;
        flight->speed=continuous?std::clamp((track-flight->progress)*1000.f/float(dt),-8.f,8.f):0.f;
        flight->sampledAt=now;
        flight->progress=track;
        flight->direction=direction;
    }
    p.v[5][1]=flight->speed;
}
void DriveJoels() {
    const auto now=NowMs();
    for (auto it=joels.begin();it!=joels.end();) {
        void* actor=it->actor.Get();
        if (!actor || EL::Registry::Get().EidForActor(actor)!=it->eid) {it=joels.erase(it);continue;}
        void* timeline=Component(actor,L"moveUfo");
        ue_wrap::engine_timeline::State state;
        if (ue_wrap::engine_timeline::Read(timeline,state) && state.playing) {
            ue_wrap::ParamFrame stop(R::FindDispatchFunctionCached(R::ClassOf(timeline),L"Stop"));
            if (stop.valid()) ue_wrap::Call(timeline,stop);
        }
        // Hold after a gap, and never extrapolate through the native endpoint.
        float xyz[3];
        const float elapsed=(std::min)(0.22f,(now-it->at)*0.001f+it->transit);
        const float track=std::clamp(it->progress+it->speed*elapsed,0.f,1.f);
        const float offset=it->playing?JoelEase(track,10.f)-JoelEase(it->progress,10.f):0.f;
        for (int i=0;i<3;++i) xyz[i]=it->anchor[i]+(it->end[i]-it->start[i])*offset;
        PutPoint(Component(actor,joelPoints[3]),xyz);
        ++it;
    }
}

void Track(void* actor,uint32_t eid) {
    Kind k=KindOf(actor);
    if (k==Kind::None || k==Kind::Ball) return;
    for (auto& f:flights) if (f.ref.Is(actor)) {f.eid=eid;return;}
    flights.push_back({{},eid});
    flights.back().ref.Set(actor);
}
void SendPhase(void* actor,uint32_t eid,int slot) {
    Kind k=KindOf(actor);
    if (k==Kind::None || k==Kind::Ball) return;
    N::UfoEventPayload p{};
    p.eid=eid; p.op=kFlightPhase;
    p.total=p.count=k==Kind::Pill ? 2 : 1;
    if (k==Kind::Morning || k==Kind::Borg) {
        if (!story_ship_scene::Read(actor,k==Kind::Morning,p.v[0])) return;
    } else if (k==Kind::Igetis) {
        if (!hole_patrol_sync::ReadMontage(actor,p.v[0])) return;
    } else if (k==Kind::Boo) {
        int off=R::FindPropertyOffset(R::ClassOf(actor),L"alpha");
        if (off<0) return;
        p.v[0][0]=*reinterpret_cast<float*>(static_cast<char*>(actor)+off);
    } else for (int i=0;i<p.count;++i) {
        void* tl=Component(actor,k==Kind::Joel ? L"moveUfo" : i==0 ? L"a" : L"Timeline_0");
        ue_wrap::engine_timeline::State state;
        if (!ue_wrap::engine_timeline::Read(tl,state)) return;
        p.v[i][0]=state.position; p.v[i][1]=state.playing ? 1.f : 0.f;
    }
    int off=-1; uint8_t mask=0;
    if ((k==Kind::Boo || k==Kind::Joel) && R::FindBoolProperty(R::ClassOf(actor),L"dir",off,mask))
        p.v[0][2]=(static_cast<uint8_t*>(actor)[off]&mask) ? 1.f : 0.f;
    if (k==Kind::Joel) {
        for (int i=0;i<4;++i) {
            ue_wrap::FVector at{};
            auto* component=Component(actor,joelPoints[i]);
            if (!component || !E::TryGetComponentLocation(component,at)) return;
            p.v[i+1][0]=at.X; p.v[i+1][1]=at.Y; p.v[i+1][2]=at.Z;
        }
        p.total=p.count=6;
        SampleJoel(p,slot<0);
        if (loggedJoelHost!=eid && p.v[0][1]==1.f) {
            loggedJoelHost=eid;
            UE_LOGI("ufo_sync: HOST Joel %u flight phase %.3f, anchor %.0f %.0f %.0f",eid,p.v[0][0],p.v[4][0],p.v[4][1],p.v[4][2]);
        }
    }
    if (slot>=0) g_session->SendReliableToSlot(static_cast<uint8_t>(slot),N::ReliableKind::UfoEvent,&p,sizeof(p));
    else g_session->SendReliable(N::ReliableKind::UfoEvent,&p,sizeof(p));
}
void ApplyPhase(const N::UfoEventPayload& p,void* actor,uint64_t receivedMs) {
    Kind k=KindOf(actor);
    if (k==Kind::Igetis) {
        if (p.count==1) hole_patrol_sync::ApplyMontage(actor,p.v[0]);
        return;
    }
    if (k==Kind::Morning || k==Kind::Borg) {
        if (p.count==1) story_ship_scene::Apply(actor,k==Kind::Morning,p.v[0]);
        return;
    }
    if ((k!=Kind::Boo && k!=Kind::Pill && k!=Kind::Joel) || p.count!=(k==Kind::Joel ? 6 : k==Kind::Pill ? 2 : 1)) return;
    int off=-1; uint8_t mask=0;
    if (k!=Kind::Pill && R::FindBoolProperty(R::ClassOf(actor),L"dir",off,mask)) {
        auto& byte=static_cast<uint8_t*>(actor)[off];
        byte=p.v[0][2]==1.f ? byte|mask : byte&~mask;
    }
    if (k==Kind::Boo) {
        off=R::FindPropertyOffset(R::ClassOf(actor),L"alpha");
        if (off>=0) *reinterpret_cast<float*>(static_cast<char*>(actor)+off)=p.v[0][0];
        return;
    }
    if (k==Kind::Joel) {
        for (int i=0;i<3;++i) PutPoint(Component(actor,joelPoints[i]),p.v[i+1]);
        auto pos=std::find_if(joels.begin(),joels.end(),[&](const JoelMotion& m){return m.eid==p.eid;});
        if (pos==joels.end()) {joels.emplace_back();pos=joels.end()-1;}
        pos->actor.Set(actor);pos->eid=p.eid;pos->at=receivedMs;
        pos->playing=p.v[0][1]==1.f;
        const auto& start=p.v[p.v[0][2]==1.f?2:1];
        for (int i=0;i<3;++i) {
            pos->start[i]=start[i];
            pos->end[i]=p.v[3][i];
            pos->anchor[i]=p.v[4][i];
        }
        pos->progress=p.v[5][0];pos->speed=p.v[5][1];
        pos->transit=std::clamp(g_session->rttMsForSlot(0),0,440)*0.0005f;
        if (pos->playing && loggedJoelClient!=p.eid) {
            loggedJoelClient=p.eid;
            UE_LOGI("ufo_sync: CLIENT Joel %u following measured host anchor, progress %.4f transit %.3f",
                p.eid,pos->progress,pos->transit);
        }
        return;
    }
    for (int i=0;i<2;++i) {
        void* tl=Component(actor,i==0 ? L"a" : L"Timeline_0");
        ue_wrap::engine_timeline::State state;
        if (!ue_wrap::engine_timeline::Read(tl,state)) continue;
        const bool playing=p.v[i][1]==1.f;
        const float position=p.v[i][0];
        if (std::abs(state.position-position)>0.15f || state.playing!=playing) {
            ue_wrap::ParamFrame seek(R::FindDispatchFunctionCached(R::ClassOf(tl),L"SetPlaybackPosition"));
            if (seek.valid() && seek.Set<float>(L"NewPosition",position) && seek.Set<bool>(L"bFireEvents",false)
                && seek.Set<bool>(L"bFireUpdate",true)) ue_wrap::Call(tl,seek);
        }
        if (state.playing!=playing) {
            ue_wrap::ParamFrame run(R::FindDispatchFunctionCached(R::ClassOf(tl),playing?L"Play":L"Stop"));
            if (run.valid()) ue_wrap::Call(tl,run);
        }
    }

}
void TickPhases() {
    uint64_t now=NowMs();
    if (IsHost() && now>=nextPhase) {
        nextPhase=now+100;
        const bool longPhase=now>=nextLongPhase;
        if (longPhase) nextLongPhase=now+2000;
        for (auto it=flights.begin();it!=flights.end();) {
            void* actor=it->ref.Get();
            if (!actor || EL::Registry::Get().EidForActor(actor)!=it->eid) {it=flights.erase(it);continue;}
            if (g_session->AnyWorldReadyPeer()) {
                const Kind kind = KindOf(actor);
                if (kind==Kind::Morning) {
                    story_ship_scene::VisitMorningBox(actor,*g_session);
                    story_ship_scene::CheckMorningSight(actor,*g_session,it->sight);
                }
                if (kind==Kind::Igetis) hole_patrol_sync::VisitSpheres(actor,*g_session,it->patrolEntered);
                if (longPhase || kind==Kind::Joel || kind==Kind::Morning || kind==Kind::Borg || kind==Kind::Igetis)
                    SendPhase(actor,it->eid,-1);
            }
            ++it;
        }
    }
    if (!IsClient()) return;
    for (auto it=pendingPhases.begin();it!=pendingPhases.end();) {
        void* actor=EL::LiveActorOfType(it->message.eid,EL::ElementType::WorldActor);
        if (!actor && now-it->since<3000) {++it;continue;}
        if (actor && ue_wrap::world_identity::WorldOf(actor)==ue_wrap::world_identity::CurrentWorld())
            ApplyPhase(it->message,actor,it->since);
        it=pendingPhases.erase(it);
    }
    DriveJoels();
    story_ship_scene::Tick();
}

// A UFO the host never enrolled, or whose element the last client's leave drained (world_actor_sync releases the host's
// elements with the session, and no scan enrols a live actor again), is enrolled now: its spawn goes to every client and
// its rolled path follows in the same call (OnHostSpawnSent), so the joiner meets it. An enrolled one sends its path to
// the joiner alone.
void VisitUfo(void* ctx, void* obj, int32_t) {
    if (!obj || !R::IsLive(obj) || R::NameStartsWith(R::NameOf(obj), L"Default__")) return;
    if (ue_wrap::world_identity::WorldOf(obj)!=ue_wrap::world_identity::CurrentWorld()) return;
    const EL::ElementId eid = EL::Registry::Get().EidForActor(obj);
    if (eid == EL::kInvalidId) {
        const unsigned enrolled = coop::world_actor_sync::HostEnrollExSpawn(obj);
        UE_LOGI("ufo_sync: HOST a %ls flying without an element is enrolled for the joiner (eid %u)", R::ClassNameOf(obj).c_str(),
                enrolled);
        return;
    }
    Track(obj,eid);
    SendPhase(obj,eid,*static_cast<int*>(ctx));
    SendPathOf(obj, static_cast<uint32_t>(eid), *static_cast<const int*>(ctx));
}

// A joiner's snapshot: every UFO still flying. Nothing announces what a joiner missed, so this is a scan, once per
// joiner at its ready edge.
void ScanUfos(int slot) {
    for (const wchar_t* cls : {L"ufo_ballfo_C", L"ufo_boofo_C", L"ufo_boofo_spawn1_C", L"ufo_pillfo_C",
                               L"ufo_joel_C", L"morningUfo_C", L"rozitBorg_C", L"igetis_C", L"kavotiaPatrolController_C"})
        if (void* c = OI::ClassByName(cls)) OI::ForEachInstance(c, &VisitUfo, &slot);
}

// ---- Midas -----------------------------------------------------------------------------------------------------
bool MidasActive(void* midas) {
    int32_t off = -1;
    uint8_t mask = 0;
    return midas && R::FindBoolProperty(R::ClassOf(midas), L"active", off, mask) && off >= 0 &&
           (*(static_cast<uint8_t*>(midas) + off) & mask) != 0;
}

ue_wrap::CachedObjRef midasRef;
bool lastMidasActive=false, hasPendingMidas=false;
N::UfoEventPayload pendingMidas{};
uint64_t midasAt=0, midasRateTime=0;
float midasRatePhase=0.f, midasRate=0.f;
void* MidasActor() {
    void* obj=midasRef.Get();
    if (!obj) {
        obj=ue_wrap::keyed_objects::Resolve(L"midasufo");
        if (obj && R::NameEquals(R::NameOf(R::ClassOf(obj)),L"midasufotest_C")) midasRef.Set(obj);
        else return nullptr;
    }
    return obj;
}
void SendMidas(int slot) {
    void* midas=MidasActor();
    if (!g_session || !midas) return;
    int off=R::FindPropertyOffset(R::ClassOf(midas),L"a");
    if (off<0) return;
    N::UfoEventPayload p{};
    p.op=N::kUfoEventMidasRun;
    p.count=p.total=1;
    p.v[0][0]=MidasActive(midas)?1.f:0.f;
    p.v[0][1]=p.v[0][0]?*reinterpret_cast<float*>(static_cast<char*>(midas)+off):0.f;
    const auto now=NowMs();
    if (!p.v[0][0] || p.v[0][1]<midasRatePhase) {
        midasRate=0.f;
        midasRateTime=0;
    }
    if (slot<0 && now>midasRateTime) {
        if (midasRateTime && p.v[0][0])
            midasRate=std::clamp((p.v[0][1]-midasRatePhase)*1000.f/float(now-midasRateTime),0.f,0.25f);
        midasRateTime=now;
        midasRatePhase=p.v[0][1];
    }
    p.v[0][2]=midasRate;
    if (slot>=0) g_session->SendReliableToSlot(static_cast<uint8_t>(slot),N::ReliableKind::UfoEvent,&p,sizeof(p));
    else g_session->SendReliable(N::ReliableKind::UfoEvent,&p,sizeof(p));
}
sg::Verdict OnMidasPre(const sg::Call&) {return IsClient()?sg::Verdict::Cancel:sg::Verdict::Run;}
void OnMidasPost(const sg::Call& call) {
    if (IsHost() && g_session->AnyWorldReadyPeer() && MidasActive(call.object)) SendMidas(-1);
}

// ---- the client's copies ---------------------------------------------------------------------------------------
struct Pending {
    uint32_t eid = 0;
    uint8_t  op = 0;
    uint8_t  total = 0;
    std::vector<ue_wrap::FVector> pts;
    std::vector<bool> got;
    uint64_t since = 0;
};
std::vector<Pending> g_pending;

bool Complete(const Pending& p) {
    return p.total > 0 && std::all_of(p.got.begin(), p.got.end(), [](bool b) { return b; });
}

void ApplyBall(void* ufo, const Pending& p) {
    void* center = Component(ufo, L"center");
    void* a = Component(ufo, L"a");
    void* b = Component(ufo, L"b");
    constexpr uint8_t kMovable = 2;  // EComponentMobility::Movable
    for (void* comp : {center, a, b})
        if (comp) E::SetComponentMobility(comp, kMovable);
    if (center) SetRelRot(center, {p.pts[0].X, p.pts[0].Y, p.pts[0].Z});
    if (a) SetRelLoc(a, p.pts[1]);
    if (b) SetRelLoc(b, p.pts[2]);
    E::SetActorTickEnabled(ufo, true);  // parked by the lane until this path; now it flies
}

// True when the host's spline was written into the copy's own.
bool ApplyBoo(void* ufo, const Pending& p) {
    void* spline = Component(ufo, L"flySpline");
    if (!spline || !ue_wrap::spline::WriteLocalPoints(spline, p.pts)) return false;
    float length = 0.f;
    const int32_t lenOff = R::FindPropertyOffset(R::ClassOf(ufo), L"length");
    if (lenOff >= 0 && ue_wrap::spline::Length(spline, length))
        *reinterpret_cast<float*>(static_cast<char*>(ufo) + lenOff) = length;
    return true;
}

bool TryApply(const Pending& p) {
    void* ufo = EL::LiveActorOfType(static_cast<EL::ElementId>(p.eid), EL::ElementType::WorldActor);
    if (!ufo) return false;
    const Kind k = KindOf(ufo);
    if ((p.op == N::kUfoEventBallPath && k != Kind::Ball) || (p.op == N::kUfoEventBooPath && k != Kind::Boo) ||
        (p.op == N::kUfoEventBallPath && p.total != 3)) {
        UE_LOGW("ufo_sync: CLIENT eid %u's path does not fit its copy (%ls) -- dropped", p.eid,
                R::ClassNameOf(ufo).c_str());
        return true;
    }
    bool written = true;
    if (k == Kind::Ball) ApplyBall(ufo, p);
    else written = ApplyBoo(ufo, p);
    if (!written) {
        UE_LOGW("ufo_sync: CLIENT eid %u's boo copy has no spline to write the host's path into -- it flies its own", p.eid);
        return true;
    }
    g_pathsApplied.fetch_add(1);
    UE_LOGI("ufo_sync: CLIENT eid %u flies the host's path (%hs, %u point(s))", p.eid, k == Kind::Ball ? "ball" : "boo",
            static_cast<unsigned>(p.total));
    return true;
}

void TickClient() {
    const uint64_t now = NowMs();
    for (size_t i = 0; i < g_pending.size();) {
        const Pending& p = g_pending[i];
        const bool done = Complete(p) && TryApply(p);
        if (done || now - p.since > 10000) {
            if (!done) UE_LOGW("ufo_sync: CLIENT eid %u's path found no copy in 10 s -- dropped", p.eid);
            g_pending.erase(g_pending.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

void TickMidas() {
    if (!g_session || !g_session->running()) return;
    if (IsClient() && hasPendingMidas) {
        void* actor=MidasActor();
        if (!actor) return;
        const bool active=pendingMidas.v[0][0]==1.f;
        int off=R::FindPropertyOffset(R::ClassOf(actor),L"a");
        if (off<0) return;
        if (MidasActive(actor)!=active) {
            ue_wrap::ParamFrame state(R::FindDispatchFunctionCached(R::ClassOf(actor),L"setActive"));
            if (!state.valid() || !state.Set<bool>(L"active",active) || !ue_wrap::Call(actor,state)) return;
            if (active) g_midasRuns.fetch_add(1);
        }
        if (active) {
            const float transit=std::clamp(g_session->rttMsForSlot(0),0,500)*0.0005f;
            *reinterpret_cast<float*>(static_cast<char*>(actor)+off)=
                (std::min)(0.99999f,pendingMidas.v[0][1]+pendingMidas.v[0][2]*transit);
        }
        hasPendingMidas=false;
    } else if (IsHost() && g_session->AnyWorldReadyPeer() && NowMs()>=midasAt) {
        bool active=MidasActive(MidasActor());
        midasAt=NowMs()+(active?150:600);
        if (active || lastMidasActive) SendMidas(-1);
        lastMidasActive=active;
    }
}

}  // namespace

void Install(coop::net::Session* session) {
    g_session = session;
    if (g_watched) return;
    g_watched = true;
    if (!sg::WatchName(kRowMidasRunTrigger, kTagMidas, &OnMidasPre, &OnMidasPost))
        UE_LOGE("ufo_sync: the watch on midasufotest_C::runTrigger was refused -- the Midas run stays the host's alone");
}

void Tick() {
    TickPhases();
    TickMidas();
    if (IsClient()) TickClient();
    if (!g_watched || g_settled) return;
    sg::ResolvePendingNames();
    if (!sg::NameWatchSettled(kRowMidasRunTrigger, kTagMidas)) return;
    g_settled = true;
    if (sg::NameWatchLive(kRowMidasRunTrigger, kTagMidas)) UE_LOGI("ufo_sync: the watch on midasufotest_C::runTrigger is live");
    else UE_LOGE("ufo_sync: the watch on midasufotest_C::runTrigger is dead -- the Midas run stays the host's alone");
}

void SendJoinSnapshotForSlot(int slot) {
    if (!IsHost() || slot < 0) return;
    ScanUfos(slot);
    SendMidas(slot);
}

void OnHostSpawnSent(void* actor, uint32_t eid) {
    if (!IsHost() || !actor) return;
    Track(actor,eid);
    SendPathOf(actor, eid, -1);
    SendPhase(actor,eid,-1);
}

bool DevReadPath(void* ufo, std::vector<ue_wrap::FVector>& out) {
    const Kind k = KindOf(ufo);
    return (k == Kind::Ball || k == Kind::Boo) && ReadPath(ufo, k, out);
}

Counters Read() {
    return {g_pathsSent.load(), g_pathsReceived.load(), g_pathsApplied.load(), g_midasRuns.load()};
}

void OnEvent(const coop::net::UfoEventPayload& p,uint64_t receivedMs) {
    if (!IsClient()) return;
    if (p.op==kFlightPhase) {
        if (!EL::Registry::IsAllowedHostAllocatedEid(p.eid) || p.first!=0 || p.count!=p.total || (p.count!=1 && p.count!=2 && p.count!=6)) return;
        for (int i=0;i<p.count;++i) {
            if (p.count==6 && i==5) {
                if (!std::isfinite(p.v[i][0]) || p.v[i][0]<0.f || p.v[i][0]>1.f ||
                    !std::isfinite(p.v[i][1]) || std::abs(p.v[i][1])>8.f || p.v[i][2]!=0.f) return;
                continue;
            }
            if (p.count==6 && i>0) {
                for(float xyz:p.v[i]) if (!std::isfinite(xyz) || std::abs(xyz)>N::kMaxCoord) return;
                continue;
            }
            if (!std::isfinite(p.v[i][0]) || std::abs(p.v[i][0])>1e6f ||
                (p.v[i][1]!=0.f && p.v[i][1]!=1.f) || (p.v[i][2]!=0.f && p.v[i][2]!=1.f)) return;
        }
        for (auto& phase:pendingPhases) if (phase.message.eid==p.eid) {phase={p,receivedMs};return;}
        if (pendingPhases.size()<64) pendingPhases.push_back({p,receivedMs});
        return;
    }
    if (p.op == N::kUfoEventMidasRun) {
        if (p.eid || p.first || p.count!=1 || p.total!=1 || (p.v[0][0]!=0.f && p.v[0][0]!=1.f) ||
            !std::isfinite(p.v[0][1]) || p.v[0][1]<0.f || p.v[0][1]>1.01f || !std::isfinite(p.v[0][2]) || p.v[0][2]<0.f || p.v[0][2]>0.25f) return;
        pendingMidas=p;
        hasPendingMidas=true;
        TickMidas();
        return;
    }
    if ((p.op != N::kUfoEventBallPath && p.op != N::kUfoEventBooPath) || p.total == 0 || p.count == 0 ||
        p.count > N::kUfoEventMaxPoints || p.first + p.count > p.total) {
        UE_LOGW("ufo_sync: CLIENT eid %u's UfoEvent is malformed (op %u, %u+%u of %u) -- dropped, its copy gets no path",
                p.eid, p.op, p.first, p.count, p.total);
        return;
    }
    Pending* rec = nullptr;
    for (Pending& q : g_pending)
        if (q.eid == p.eid && q.op == p.op && q.total == p.total) rec = &q;
    if (!rec) {
        g_pending.emplace_back();
        rec = &g_pending.back();
        rec->eid = p.eid;
        rec->op = p.op;
        rec->total = p.total;
        rec->pts.assign(p.total, ue_wrap::FVector{});
        rec->got.assign(p.total, false);
        rec->since = NowMs();
    }
    for (uint8_t i = 0; i < p.count; ++i) {
        rec->pts[p.first + i] = {p.v[i][0], p.v[i][1], p.v[i][2]};
        rec->got[p.first + i] = true;
    }
    if (Complete(*rec)) g_pathsReceived.fetch_add(1);
}

void OnMirrorMaterialized(void* actor) {
    const Kind k = KindOf(actor);
    if (k == Kind::Morning) story_ship_scene::ParkMorningMirror(actor);
    if (k == Kind::Igetis) {
        ue_wrap::kismet_timer::Clear(actor,L"checkVisible");
        ue_wrap::kismet_timer::Clear(actor,L"timerDestroy");
    }
    // The pill and Joel fly timelines with nothing rolled; the boo's own begin play switches its tick on after 5 s.
    if (k == Kind::Joel) {
        for (const auto* field : joelPoints)
            if (void* part = Component(actor,field)) E::SetComponentMobility(part,2);
    }
    if (k == Kind::Pill || k == Kind::Joel) E::SetActorTickEnabled(actor, true);
}

void OnMirrorEnding(void* actor) {
    const Kind k = KindOf(actor);
    // A ball ends its event in ReceiveDestroyed; the others only on their own way out, which the host's destroy skips.
    if (k == Kind::Boo || k == Kind::Pill || k == Kind::Joel || k == Kind::Borg) {
        if (coop::creature_event_relay::RetractEntryOf(actor))
            UE_LOGI("ufo_sync: CLIENT the host ended a %ls copy -- its event is ended with it", R::ClassNameOf(actor).c_str());
    }
}

void OnDisconnect() {
    story_ship_scene::Reset();
    hole_patrol_sync::EndSession();
    flights.clear();
    loggedJoelHost=loggedJoelClient=0;
    midasRateTime=0; midasRatePhase=0.f; midasRate=0.f;
    joels.clear();
    pendingPhases.clear();
    nextPhase=nextLongPhase=0;
    midasAt=0; lastMidasActive=false; hasPendingMidas=false; midasRef.Reset();
    g_pending.clear();
}

}  // namespace coop::ufo_sync
