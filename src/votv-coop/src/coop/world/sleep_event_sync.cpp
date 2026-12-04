#include "coop/world/sleep_event_sync.h"
#include "coop/net/session.h"
#include "coop/net/wire_key_util.h"
#include "coop/element/registry.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/props/prop_drive_host.h"
#include "coop/session/net_pump.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/actors/prop_flags.h"
#include "ue_wrap/actors/sleep.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/engine/engine_pawn.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/keyed_objects.h"
#include "ue_wrap/world/world_singleton.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/facts/function_row.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace coop::sleep_event_sync {
namespace {
namespace R=ue_wrap::reflection;
namespace E=ue_wrap::engine;
namespace W=ue_wrap::world_identity;
constexpr uint32_t kBedWake=112, kTreeWake=113;
ue_wrap::CachedObjRef beds[net::kMaxPeers];
net::SleepBedRestPayload claimedBeds[net::kMaxPeers]{};
uint32_t sent=0, received=0;
net::Session* connected=nullptr;
namespace SG=ue_wrap::script_gate;
UE_FACT_FN(kBedNativeWake,"sleep_event_sync",L"bedEvent_C",L"woken",Declared);
UE_FACT_FN(kTreeNativeWake,"sleep_event_sync",L"event_arirTreehouseSleep_C",L"wokeup",Declared);
UE_FACT_FN(kBedBegin,"sleep_event_sync",L"bedEvent_C",L"ReceiveBeginPlay",Declared);
UE_FACT_FN(kTreeBegin,"sleep_event_sync",L"event_arirTreehouseSleep_C",L"ReceiveBeginPlay",Declared);
std::vector<ue_wrap::CachedObjRef> newControllers;
SG::Verdict LocalWake(const SG::Call& call) {
    if (connected && connected->running() && connected->role()==net::Role::Client &&
        net_pump::IsInAnnouncedWorld(call.object)) return SG::Verdict::Cancel;
    return SG::Verdict::Run;
}
void RememberController(const SG::Call& call) {
    if (!connected || connected->role()!=net::Role::Host || !connected->running() ||
        !call.object || W::WorldOf(call.object)!=W::CurrentWorld()) return;
    newControllers.erase(std::remove_if(newControllers.begin(),newControllers.end(),
        [](auto& ref){return !ref.Alive();}),newControllers.end());
    for (auto& ref:newControllers) if (ref.Is(call.object)) return;
    newControllers.emplace_back().Set(call.object);
}
void* Member(void* owner,const wchar_t* name) {
    if (!owner) return nullptr;
    const int off=R::FindPropertyOffset(R::ClassOf(owner),name);
    if (off<0) return nullptr;
    void* obj=*reinterpret_cast<void**>(static_cast<char*>(owner)+off);
    return obj && R::IsLive(obj) ? obj : nullptr;
}
bool ValidLocation(const ue_wrap::FVector& p) {
    return std::abs(p.X)<=net::kMaxCoord && std::abs(p.Y)<=net::kMaxCoord && std::abs(p.Z)<=net::kMaxCoord;
}
void Collect(void* context,void* object,int32_t) {
    if (!R::IsLive(object) || R::NameStartsWith(R::NameOf(object),L"Default__") || W::WorldOf(object)!=W::CurrentWorld()) return;
    static_cast<std::vector<ue_wrap::CachedObjRef>*>(context)->emplace_back().Set(object);
}
bool PlaceBed(void* bed,const ue_wrap::FVector& position,const ue_wrap::FRotator& rotation) {
    // Use the same atomic move and teleport-physics flag as bedEvent_C.
    ue_wrap::ParamFrame frame(R::FindDispatchFunctionCached(R::ClassOf(bed),L"K2_SetActorLocationAndRotation"));
    return frame.valid() && frame.Set<ue_wrap::FVector>(L"NewLocation",position) &&
           frame.Set<ue_wrap::FRotator>(L"NewRotation",rotation) && frame.Set<bool>(L"bTeleport",true) &&
           ue_wrap::Call(bed,frame) && frame.Get<bool>(L"ReturnValue");
}
void Deliver(net::Session& session,int slot,void* controller,void* bed,bool tree) {
    ue_wrap::FVector target{};
    ue_wrap::FRotator rotation{};
    if (tree) {
        void* pillow=Member(ue_wrap::keyed_objects::Resolve(L"treehouse"),L"spawnPillow4_5");
        if (!pillow || !E::TryGetComponentLocation(pillow,target)) return;
        target.Z+=100.f;
    } else if (!bed || !E::TryGetActorLocation(controller,target) || !E::TryGetActorRotation(controller,rotation)) return;
    if (!ValidLocation(target)) return;
    const ue_wrap::FVector destination=tree ? target : ue_wrap::FVector{target.X,target.Y-100.f,target.Z+80.f};
    if (!++sent) ++sent;
    const net::EventCuePayload p{tree?kTreeWake:kBedWake,destination.X,destination.Y,destination.Z,sent};
    ue_wrap::FVector previous{};
    ue_wrap::FRotator previousRotation{};
    if (!tree && (!E::TryGetActorLocation(bed,previous) || !E::TryGetActorRotation(bed,previousRotation) ||
                  !PlaceBed(bed,target,rotation))) return;
    if (!session.SendReliableToSlot(static_cast<uint8_t>(slot),net::ReliableKind::EventCue,&p,sizeof(p))) {
        if (!tree && !PlaceBed(bed,previous,previousRotation))
            coop::prop_drive_host::Coast(bed,"bed wake send rollback");
        return;
    }
    if (!tree) {
        ue_wrap::prop::CallSetPropProps(bed,false,false,false,false);
        coop::prop_drive_host::Coast(bed,"bed wake event");
    }
    E::DestroyActor(controller);
    UE_LOGI("sleep-event: host consumed %s for waking slot %d at %.1f %.1f %.1f",tree?"treehouseSleep":"bedEvent",slot,p.x,p.y,p.z);
}
}

void Install(net::Session* session) {
    connected=session;
    static bool bedWake=false,treeWake=false,bedBorn=false,treeBorn=false;
    if (!session) return;
    if (!bedWake) bedWake=SG::WatchName(kBedNativeWake,0x42574b45,&LocalWake,nullptr);
    if (!treeWake) treeWake=SG::WatchName(kTreeNativeWake,0x54574b45,&LocalWake,nullptr);
    if (!bedBorn) bedBorn=SG::WatchName(kBedBegin,0x4242474e,nullptr,&RememberController);
    if (!treeBorn) treeBorn=SG::WatchName(kTreeBegin,0x5442474e,nullptr,&RememberController);
}
void IdentifyBed(net::SleepBedRestPayload& message) {
    void* bed=Member(ue_wrap::world_singleton::Gamemode(),L"bed");
    if (!bed || !ue_wrap::prop::IsDescendantOfProp(bed)) return;
    auto key=ue_wrap::prop::GetKeyString(bed);
    if (!key.empty() && key!=L"None" && key.size()<=sizeof(message.saveKey.data))
        net::WireKeyFromString(key,message.saveKey);
    auto eid=element::Registry::Get().EidForActor(bed);
    if (eid!=element::kInvalidId) message.bedEid=eid;
}

void RecordRest(int slot,const net::SleepBedRestPayload& message) {
    claimedBeds[slot]=message;
    beds[slot].Reset();
    if (message.saveKey.len>sizeof(message.saveKey.data)) return;
    for (unsigned i=0;i<message.saveKey.len;++i) {
        const unsigned char c=message.saveKey.data[i];
        if (!((c>='0' && c<='9') || (c>='a' && c<='z') || (c>='A' && c<='Z') || c=='_' || c=='-')) return;
    }
    void* fromKey=message.saveKey.len ? ue_wrap::keyed_objects::Resolve(net::StringFromWireKey(message.saveKey).c_str()) : nullptr;
    void* fromId=message.bedEid ? element::LivePropActor(message.bedEid) : nullptr;
    if (fromKey && fromId && fromKey!=fromId) return;
    void* bed=fromKey?fromKey:fromId;
    void* base=ue_wrap::object_index::ClassByName(L"bed_C");
    UE_LOGI("sleep-event: rest slot %d bed key=%.*s eid=%u class=%ls byKey=%d byId=%d",slot,
        static_cast<int>(message.saveKey.len),message.saveKey.data,message.bedEid,
        net::StringFromWireKey(message.rest.bed).c_str(),fromKey!=nullptr,fromId!=nullptr);
    if (!bed || !base || W::WorldOf(bed)!=W::CurrentWorld() || !R::IsDescendantOfAny(R::ClassOf(bed),&base,1) ||
        !R::NameEquals(R::NameOf(R::ClassOf(bed)),net::StringFromWireKey(message.rest.bed).c_str())) {
        UE_LOGI("sleep-event: bed validation failed live=%d base=%d world=%d class=%ls",bed!=nullptr,base!=nullptr,
            bed && W::WorldOf(bed)==W::CurrentWorld(),bed?R::ClassNameOf(bed).c_str():L"");
        return;
    }
    auto* player=players::Registry::Get().Puppet(static_cast<uint8_t>(slot));
    ue_wrap::FVector a{},b{};
    if (!player || !E::TryGetActorLocation(player->GetActor(),a) || !E::TryGetActorLocation(bed,b)) return;
    // Allow the normal offset of the sleeper's body. A class name alone cannot identify a bed.
    const float dx=a.X-b.X,dy=a.Y-b.Y,dz=a.Z-b.Z;
    if (dx*dx+dy*dy+dz*dz<=500.f*500.f) beds[slot].Set(bed);
    UE_LOGI("sleep-event: validated bed slot %d distance=%.1f accepted=%d",slot,
        std::sqrt(dx*dx+dy*dy+dz*dz),beds[slot].Alive());
}
void RemoteWoke(net::Session& session,int slot) {
    if (session.role()!=net::Role::Host || !session.IsSlotWorldReady(slot) || players::Registry::Get().LifeOf(slot)!=players::PuppetLife::Alive) return;
    if (!beds[slot].Alive() && claimedBeds[slot].rest.bed.len) RecordRest(slot,claimedBeds[slot]);
    for (bool tree:{false,true}) {
        auto* cls=ue_wrap::object_index::ClassByName(tree?L"event_arirTreehouseSleep_C":L"bedEvent_C");
        std::vector<ue_wrap::CachedObjRef> controllers;
        if (cls) ue_wrap::object_index::ForEachInstance(cls,&Collect,&controllers);
        // BeginPlay can precede the object index sweep. A wake in that interval still owns the new controller.
        for (auto& ref:newControllers) {
            auto* obj=ref.Get();
            if (!obj || R::ClassOf(obj)!=cls || W::WorldOf(obj)!=W::CurrentWorld()) continue;
            if (std::none_of(controllers.begin(),controllers.end(),[obj](auto& item){return item.Is(obj);}))
                controllers.push_back(ref);
        }
        UE_LOGI("sleep-event: wake slot %d has %zu %s controller(s), bed=%d",slot,controllers.size(),tree?"tree":"bed",beds[slot].Alive());
        for (auto& ref:controllers)
            if (void* object=ref.Get()) Deliver(session,slot,object,beds[slot].Get(),tree);
    }
}
void ForgetSlot(int slot) { if (slot>=0 && slot<net::kMaxPeers) {beds[slot].Reset(); claimedBeds[slot]={};} }
void Reset() {
    newControllers.clear();
    for (int i=0;i<net::kMaxPeers;++i) ForgetSlot(i);
    received=0;
}
bool OnCue(const net::EventCuePayload& p) {
    if (p.cueId!=kBedWake && p.cueId!=kTreeWake) return false;
    auto* pawn=players::Registry::Get().Local();
    const ue_wrap::FVector target{p.x,p.y,p.z};
    if (!pawn || !net_pump::IsInAnnouncedWorld(pawn) || !ValidLocation(target) || !p.occurrence ||
        (received && static_cast<int32_t>(p.occurrence-received)<=0)) return true;
    received=p.occurrence;
    if (ue_wrap::sleep::IsSleeping() || ue_wrap::sleep::IsDreaming()) return true;
    ue_wrap::ParamFrame frame(R::FindDispatchFunctionCached(R::ClassOf(pawn),L"teleportWObackrooms"));
    if (frame.valid() && frame.Set<ue_wrap::FTransform>(L"newTransform",ue_wrap::MakeTransform(target)) && ue_wrap::Call(pawn,frame))
        UE_LOGI("sleep-event: guest woke at %.1f %.1f %.1f occurrence=%u",p.x,p.y,p.z,p.occurrence);
    return true;
}
}
