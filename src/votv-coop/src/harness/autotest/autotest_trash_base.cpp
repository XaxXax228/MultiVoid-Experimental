#include "harness/autotest.h"
#include "disc_drills.h"
#include "coop/element/registry.h"
#include "coop/items/broom_push.h"
#include "coop/session/rig_verdict.h"
#include "coop/world/event_fire_sync.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_attach.h"

#include <cmath>
#include <iomanip>
#include <map>
#include <sstream>
#include <vector>

namespace harness::autotest {
namespace {
namespace PS = peer_signal;
namespace E = ue_wrap::engine;
namespace EL = coop::element;
namespace RV = coop::rig_verdict;
namespace R = ue_wrap::reflection;
using V = ue_wrap::FVector;
constexpr const char* kTag = "trash-base";
// The eventer creates this controller at the origin. The cooked Box relative transform places it here,
// with extents 1600 x 1700 x 500 cm. The native one-second timer works only outside 5000 cm.
constexpr V kBox{-1016,1541,6560}, kObserver{36655,38870,17550};
float Distance(V a,V b) {
    const float x=a.X-b.X, y=a.Y-b.Y, z=a.Z-b.Z;
    return std::sqrt(x*x+y*y+z*z);
}
bool InArea(V p) {
    return std::fabs(p.X-kBox.X)<2100 && std::fabs(p.Y-kBox.Y)<2200 && std::fabs(p.Z-kBox.Z)<850;
}
void* Actor(unsigned id) {
    auto* e=EL::Registry::Get().Get(id);
    if (!e || e->GetType()!=EL::ElementType::Prop || !R::IsLiveByIndex(e->GetActor(),e->GetInternalIdx())) return nullptr;
    return ue_wrap::world_identity::WorldOf(e->GetActor())==ue_wrap::world_identity::CurrentWorld() ? e->GetActor() : nullptr;
}
struct Hit { unsigned id; V before; };
std::vector<Hit> g_hits;
void OnNativePush(void* obj) {
    if (!ue_wrap::prop::IsDescendantOfProp(obj) || g_hits.size()>=64) return;
    auto id=EL::Registry::Get().EidForActor(obj);
    if (!EL::Registry::IsAllowedHostAllocatedEid(id)) return;
    for (auto& hit:g_hits) if(hit.id==id) return;
    V p{};
    if (E::TryGetActorLocation(obj,p) && InArea(p)) g_hits.push_back({id,p});
}
std::map<unsigned,V> Before() {
    std::map<unsigned,V> seen;
    disc_drill::OnGameThread([&] {
        std::vector<EL::Registry::ActorIdPair> props;
        EL::Registry::Get().SnapshotActorsByType(EL::ElementType::Prop,props);
        for (const auto& row:props) {
            if (!EL::Registry::IsAllowedHostAllocatedEid(row.id) ||
                !R::IsLiveByIndex(row.actor,row.internalIdx) || ue_wrap::world_identity::WorldOf(row.actor)!=ue_wrap::world_identity::CurrentWorld()) continue;
            V p{};
            if (E::TryGetActorLocation(row.actor,p) && InArea(p)) seen.emplace(row.id,p);
        }
    });
    return seen;
}
void Append(std::ostringstream& out,V point) { out << ' ' << point.X << ' ' << point.Y << ' ' << point.Z; }
bool ReadPoint(std::istream& in,V& p) { return bool(in>>p.X>>p.Y>>p.Z); }
std::string StableCandidates() {
    std::string sample;
    disc_drill::OnGameThread([&] {
        std::ostringstream out; out<<std::setprecision(9);
        for (const auto& hit:g_hits) {
            void* actor=Actor(hit.id);
            V pos{},lin{},ang{};
            if (!actor || !E::TryGetActorLocation(actor,pos) || Distance(hit.before,pos)<35.f ||
                !E::GetActorRootPhysicsVelocity(actor,lin,ang) || Distance(lin,{})>10.f) continue;
            out<<hit.id; Append(out,hit.before); Append(out,pos); out<<' ';
        }
        sample=out.str();
    });
    return sample;
}
std::string Match(const std::string& sample,const std::map<unsigned,V>& starting) {
    std::string evidence;
    disc_drill::OnGameThread([&] {
        std::istringstream in(sample);
        unsigned id; V from{},to{};
        while (in>>id && ReadPoint(in,from) && ReadPoint(in,to)) {
            const auto it=starting.find(id);
            void* actor=Actor(id); V pos{};
            if (it==starting.end() || !actor || !E::TryGetActorLocation(actor,pos)) continue;
            const float beforeError=Distance(it->second,from), afterError=Distance(pos,to);
            const float hostTravel=Distance(to,from), clientTravel=Distance(pos,it->second);
            if (beforeError>20 || afterError>20 || clientTravel<35 || hostTravel<35) continue;
            std::ostringstream tag;
            tag<<"eid="<<id<<" hostTravelCm="<<hostTravel<<" clientTravelCm="<<clientTravel
               <<" startErrorCm="<<beforeError<<" finalErrorCm="<<afterError;
            Append(tag,from); Append(tag,to); Append(tag,pos);
            evidence=tag.str(); return;
        }
    });
    return evidence;
}
}
DWORD WINAPI TrashBaseThread(LPVOID) {
    if (!PS::Begin(kTag)) return 0;
    const bool host=!IsClientRole();
    if (!(host ? disc_drill::HostWorldUp() : disc_drill::ClientJoined())) return 0;
    if (!host) {
        const auto before=Before();
        PS::Mark("trash_client_before",std::to_string(before.size()));
        std::string offered;
        if (!PS::AwaitText("trash_after",offered,115)) return 0;
        std::string evidence;
        if (offered!="none") PS::WaitFor("the same real prop moved on both peers",25,[&] {
            evidence=Match(offered,before); return !evidence.empty();
        },false);
        PS::Mark("trash_result",evidence.empty() ? "no matching impulse" : evidence);
        return 0;
    }
    std::string clientCount;
    if (!PS::AwaitText("trash_client_before",clientCount,240)) return 0;
    if (clientCount=="0") {
        RV::Say(kTag,RV::Outcome::Invalid,"no client props in the event volume before firing"); return 0;
    }
    V original{};
    bool positioned=false;
    disc_drill::OnGameThread([&] {
        void* pawn=coop::players::Registry::Get().Local();
        g_hits.clear();
        positioned=pawn && E::TryGetActorLocation(pawn,original) && E::SetActorLocation(pawn,kObserver);
        if (positioned) coop::broom_push::ObserveTrashPush(&OnNativePush);
    });
    if (!positioned) {
        RV::Say(kTag,RV::Outcome::Invalid,"host observer could not move outside the event radius");
        return 0;
    }
    const bool fired=coop::event_fire_sync::HostFire(coop::event_fire_sync::FireKind::SpecialEvent,L"trashBase",L"None");
    unsigned nativeCount=0;
    if (fired) PS::WaitFor("several different native event prop pushes",15,[&] {
        disc_drill::OnGameThread([&] { nativeCount=unsigned(g_hits.size()); }); return nativeCount>=5;
    },false);
    // Returning inside the radius pauses new native throws, so the measured host props can coast to rest.
    disc_drill::OnGameThread([&] {
        coop::broom_push::ObserveTrashPush(nullptr);
        void* pawn=coop::players::Registry::Get().Local();
        if (pawn) E::SetActorLocation(pawn,Distance(original,kBox)<4900 ? original : kBox);
    });
    std::string offered;
    if (nativeCount) PS::WaitFor("a native pushed prop rests away from its original point",30,[&] {
        offered=StableCandidates(); return !offered.empty();
    },false);
    PS::Mark("trash_after",offered.empty() ? "none" : offered);
    std::string peer;
    const bool gotPeer=PS::AwaitText("trash_result",peer,50);
    if (Distance(original,kBox)>=4900) disc_drill::OnGameThread([&] {
        if (void* pawn=coop::players::Registry::Get().Local()) E::SetActorLocation(pawn,original);
    });
    if (!gotPeer) return 0;
    const bool match=peer.rfind("eid=",0)==0;
    RV::Say(kTag,match ? RV::Outcome::Pass : RV::Outcome::Fail,"nativeProps=%u clientCandidates=%s %s",nativeCount,clientCount.c_str(),peer.c_str());
    return 0;
}
}
