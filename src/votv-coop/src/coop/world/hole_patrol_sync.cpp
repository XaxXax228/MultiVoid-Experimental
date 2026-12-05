#include "hole_patrol_sync.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/capsule_overlap.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/engine/world_identity.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace coop::hole_patrol_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace SG = ue_wrap::script_gate;
UE_FACT_FN(kPatrol, "hole_patrol", L"kavotiaPatrolController_C", L"ExecuteUbergraph_kavotiaPatrolController", Declared);
UE_FACT_FN(kIgetis, "hole_patrol", L"igetis_C", L"ExecuteUbergraph_igetis", Declared);
UE_FACT_FN(kCheckVisible, "hole_patrol", L"igetis_C", L"checkVisible", Declared);
UE_FACT_FN(kTryDestroyTimer, "hole_patrol", L"igetis_C", L"tryDestroyTimer", Declared);
constexpr int kPatrolTag = 0x4B415650, kIgetisTag = 0x49474554;
std::vector<ue_wrap::CachedObjRef> mirrors;
net::Session* hostSession = nullptr;
ue_wrap::CachedObjRef montage;
constexpr auto kMontageName = L"igetis1_animhole7_Skeleton_Montage";
void* Member(void* owner, R::InstanceOffset& prop) {
    const int offset = owner && R::IsLive(owner) ? prop.Of(owner) : -1;
    void* value = offset >= 0 ? *reinterpret_cast<void**>(static_cast<char*>(owner)+offset) : nullptr;
    return value && R::IsLive(value) ? value : nullptr;
}
bool FromHolePatrol(void* actor) {
    static R::InstanceOffset parent(L"patreolController"), event(L"eventObject");
    void* patrol = Member(actor,parent);
    if (!patrol || !R::NameEquals(R::NameOf(R::ClassOf(patrol)),L"kavotiaPatrolController_C")) return false;
    void* controller = Member(patrol,event);
    void* world = ue_wrap::world_identity::CurrentWorld();
    return world && controller && R::NameEquals(R::NameOf(R::ClassOf(controller)),L"event_bottomHoleController_C") &&
        ue_wrap::world_identity::WorldOf(actor)==world && ue_wrap::world_identity::WorldOf(patrol)==world &&
        ue_wrap::world_identity::WorldOf(controller)==world;
}

SG::Verdict KeepNearbyPatrol(const SG::Call& call) {
    if (!hostSession || !hostSession->running() || hostSession->role()!=net::Role::Host ||
        !hostSession->AnyWorldReadyPeer() || !FromHolePatrol(call.object)) return SG::Verdict::Run;
    ue_wrap::FVector at{};
    if (!ue_wrap::engine::TryGetActorLocation(call.object,at)) return SG::Verdict::Run;
    auto& registry = players::Registry::Get();
    for (uint8_t slot=1;slot<players::kMaxPeers;++slot) {
        if (!hostSession->IsSlotWorldReady(slot) || registry.LifeOf(slot)!=players::PuppetLife::Alive) continue;
        auto* remote=registry.Puppet(slot);
        void* pawn=remote && remote->HasPose() ? remote->GetActor() : nullptr;
        ue_wrap::FVector guest{};
        if (!pawn || !R::IsLive(pawn) || ue_wrap::world_identity::WorldOf(pawn)!=ue_wrap::world_identity::CurrentWorld() ||
            !ue_wrap::engine::TryGetActorLocation(pawn,guest)) continue;
        const float dx=guest.X-at.X, dy=guest.Y-at.Y;
        // Both stock callbacks only tryDelete beyond this XY radius from camera 0.
        if (dx*dx+dy*dy<=10000.f*10000.f) return SG::Verdict::Cancel;
    }
    return SG::Verdict::Run;
}
SG::Verdict Gate(const SG::Call& call) {
    if (std::none_of(mirrors.begin(), mirrors.end(), [&](auto& m) { return m.Is(call.object); }))
        return SG::Verdict::Run;
    if (call.tag == kIgetisTag) {
        // Stock BeginPlay initializes the three translucent beam materials to zero opacity.
        // Its timer delegates enter this same graph later and are parked along with overlaps.
        static R::ParamOffset entry(L"EntryPoint");
        const int offset = entry.Of(call.function);
        int32_t value = -1;
        if (offset >= 0 && call.locals) std::memcpy(&value, call.locals + offset, sizeof(value));
        if (value == 6883) return SG::Verdict::Run;
    }
    return SG::Verdict::Cancel;
}
void* Anim(void* actor) {
    static R::InstanceOffset meshProp(L"igetis1_animhole7");
    const int offset = meshProp.Of(actor);
    auto* mesh = offset >= 0 ? *reinterpret_cast<void**>(static_cast<char*>(actor) + offset) : nullptr;
    if (!mesh || !R::IsLive(mesh)) return nullptr;
    ue_wrap::ParamFrame get(R::FindDispatchFunctionCached(R::ClassOf(mesh),L"GetAnimInstance"));
    return ue_wrap::Call(mesh,get) ? get.Get<void*>(L"ReturnValue") : nullptr;
}
void* Active(void* anim) {
    ue_wrap::ParamFrame get(R::FindDispatchFunctionCached(R::ClassOf(anim), L"GetCurrentActiveMontage"));
    if (!ue_wrap::Call(anim,get)) return nullptr;
    void* asset = get.Get<void*>(L"ReturnValue");
    return asset && R::IsLive(asset) && R::NameEquals(R::NameOf(asset),kMontageName) ? asset : nullptr;
}
float Position(void* anim, void* asset) {
    ue_wrap::ParamFrame get(R::FindDispatchFunctionCached(R::ClassOf(anim), L"Montage_GetPosition"));
    return get.Set<void*>(L"Montage",asset) && ue_wrap::Call(anim,get) ? get.Get<float>(L"ReturnValue") : -1.f;
}
}
bool PrepareMirror(void* actor, bool igetis) {
    auto graph = ue_wrap::facts::ResolveOn(igetis ? kIgetis : kPatrol, R::ClassOf(actor));
    if (!graph || !SG::Watch(graph, igetis ? kIgetisTag : kPatrolTag, Gate, nullptr)) return false;
    std::erase_if(mirrors, [](auto& ref) { return !ref.Get(); });
    mirrors.emplace_back().Set(actor);
    return true;
}
void EndSession() { mirrors.clear(); hostSession=nullptr; }
void VisitSpheres(void* actor, net::Session& host, uint8_t& entered) {
    if (!FromHolePatrol(actor)) return;
    hostSession = &host;
    static const bool watchVisible=SG::WatchName(kCheckVisible,0x484F5631,KeepNearbyPatrol,nullptr);
    static const bool watchTimer=SG::WatchName(kTryDestroyTimer,0x484F5431,KeepNearbyPatrol,nullptr);
    (void)watchVisible; (void)watchTimer;
    static R::InstanceOffset capsuleProp(L"CapsuleComponent");
    struct Sphere {
        R::InstanceOffset field;
        const wchar_t* consumed;
        const wchar_t* overlap;
    };
    static Sphere spheres[] = {
        {R::InstanceOffset(L"Sphere"), L"visited",
         L"BndEvt__igetis_Sphere_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature"},
        {R::InstanceOffset(L"Sphere1"), L"anim",
         L"BndEvt__igetis_Sphere1_K2Node_ComponentBoundEvent_1_ComponentBeginOverlapSignature__DelegateSignature"}
    };
    auto& registry = players::Registry::Get();
    for (unsigned i=0; i<std::size(spheres); ++i) {
        auto& row=spheres[i];
        const uint8_t bit = static_cast<uint8_t>(1u << i);
        uint8_t mask; int32_t offset;
        if (!R::FindBoolProperty(R::ClassOf(actor),row.consumed,offset,mask) ||
            (static_cast<const uint8_t*>(actor)[offset]&mask)) continue;
        void* sphere = Member(actor,row.field);
        const int mode = ue_wrap::engine::GetComponentCollisionEnabled(sphere);
        bool occupied=false;
        if (mode==1 || mode==3) for (uint8_t slot=1;slot<players::kMaxPeers;++slot) {
            if (!host.IsSlotWorldReady(slot) || registry.LifeOf(slot)!=players::PuppetLife::Alive) continue;
            auto* remote=registry.Puppet(slot);
            void* pawn=remote && remote->HasPose() ? remote->GetActor() : nullptr;
            void* capsule=Member(pawn,capsuleProp);
            if (!ue_wrap::engine::PlayerTouchesSphere(capsule,sphere).value_or(false)) continue;
            occupied=true;
            if (!(entered&bit)) {
                ue_wrap::ParamFrame call(R::FindDispatchFunctionCached(R::ClassOf(actor),row.overlap));
                if (call.Set<void*>(L"OverlappedComponent",sphere) && call.Set<void*>(L"OtherActor",pawn) &&
                    call.Set<void*>(L"OtherComp",capsule) && ue_wrap::Call(actor,call)) entered |= bit;
            }
            break;
        }
        if (!occupied) entered &= ~bit;
    }
}
bool ReadMontage(void* actor, float (&state)[3]) {
    void* anim = Anim(actor);
    if (!anim) return false;
    void* asset = Active(anim);
    state[0] = asset ? Position(anim,asset) : 0.f;
    state[1] = asset != nullptr;
    return std::isfinite(state[0]) && state[0] >= 0.f && state[0] <= 3600.f;
}
void ApplyMontage(void* actor, const float (&state)[3]) {
    if (!(state[0] >= 0.f && state[0] <= 3600.f) || state[2]!=0.f) return;
    void* anim = Anim(actor);
    if (!anim) return;
    void* active = Active(anim);
    void* cls = R::ClassOf(anim);
    if (!state[1]) {
        if (active) {
            ue_wrap::ParamFrame stop(R::FindDispatchFunctionCached(cls,L"Montage_Stop"));
            if (stop.Set<void*>(L"Montage",active)) ue_wrap::Call(anim,stop);
        }
    } else if (active) {
        if (std::abs(Position(anim,active)-state[0]) > .3f) {
            ue_wrap::ParamFrame seek(R::FindDispatchFunctionCached(cls,L"Montage_SetPosition"));
            if (seek.Set<void*>(L"Montage",active) && seek.Set<float>(L"NewPosition",state[0])) ue_wrap::Call(anim,seek);
        }
    } else {
        if (!montage.Get()) montage.Set(ue_wrap::asset_load::LoadObjectByPath(
            L"/Game/meshes/igetis/igetis1_animhole7_Skeleton_Montage.igetis1_animhole7_Skeleton_Montage"));
        void* asset = montage.Get();
        ue_wrap::ParamFrame play(R::FindDispatchFunctionCached(cls,L"Montage_Play"));
        if (asset && play.Set<void*>(L"MontageToPlay",asset) && play.Set<float>(L"InPlayRate",1.f) &&
            play.Set<float>(L"InTimeToStartMontageAt",state[0])) ue_wrap::Call(anim,play);
    }
}
}
