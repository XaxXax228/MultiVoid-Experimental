#include "placed_prank_sync.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/devices/lightswitch.h"
#include "ue_wrap/devices/door.h"
#include "ue_wrap/devices/passwordlock.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_nav.h"
#include "ue_wrap/engine/capsule_overlap.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/keyed_objects.h"
#include "ue_wrap/world/world_singleton.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/core/ufunction_hook.h"
#include "ue_wrap/facts/function_row.h"
#include <algorithm>
#include <chrono>
#include <vector>
#include <string_view>

namespace coop::placed_prank_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
using V = ue_wrap::FVector;
using Clock = std::chrono::steady_clock;

// The shared boxes in untitled_1 check the pawn class and consume N. Their
// targets receive the box as owner, never the pawn that crossed the volume.
struct Box {
    const wchar_t* key;
    const wchar_t* sourceField;
    const wchar_t* levelName = nullptr;
    ue_wrap::CachedObjRef actor;
    bool entered = false;
};
Box boxes[] = {
    {L"W2WXwPpbfvLwGKmNCkXqqQ", L"event_mann"},
    {nullptr, L"event_paperGray", L"TB_event_paperGray"},
    {nullptr, L"event_bigmRoar", L"TB_event_bigmRoar"},
    {L"qLzaH2CdVorCz_svWcBLGg", L"event_falseEnter"},
    {L"Oof1XAC3HfwbtXRDpEd6Qw", L"event_crys"},
    {L"MLwSz1DSragDOyZcyI-KVw", L"event_arirEgg"},
    {L"kMxjLNqm7YMxx09NRHq5yA", L"event_susArir"},
    {L"U9Y96DWXBqngB5l-8Gr_4Q", L"event_vent"},
    {L"Q2xDdqXx9tw1OHuD5nn6fg", L"event_fakeGrays"},
    {L"EdWLFGnN6HE46ywMb29mSw", nullptr}, // Second stage has its own activator.
    {L"WNiBumKjpfrbzai1osr4LA", L"event_cookier"},
    {L"GKdnjdj1EhEDjzErjar31Q", L"event_wisps"},
    {L"JdVNPoywzckNBIiyQ9QEuQ", L"event_piramid"},
    {L"zJLy7BrtTtDMA8tdWvpGCg", L"event_toeStab"},
    {L"Qq7kBcfAC7lwu3eckjDH3g", nullptr}, // The shack's native one-shot howl.
    {L"nhA49gckUfCSX00yY2UQqA", L"event_arirShip"},
    {L"_-2GwHTh7vyi7zr6Qn6CgA", L"event_obelisk"},
};
Clock::time_point next{};
uint32_t world = 0;
net::Session* session = nullptr;
bool watching = false;
UE_FACT_FN(kSharedOverlap, "placed_prank", L"trigger_box_N_C",
           L"BndEvt__Box_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature", Declared);
UE_FACT_FN(kBoxArm, "placed_prank", L"trigger_TBoxActivator_C", L"runTrigger", Declared);

namespace sg=ue_wrap::script_gate;
namespace UH=ue_wrap::ufunction_hook;
UE_FACT_FN(kFollowerSpawner,"placed_prank",L"trigger_spawnFollowingArir_C",L"runTrigger",Declared);
UE_FACT_FN(kFollowerTransform,"placed_prank",L"Actor",L"GetTransform",Declared);
UE_FACT_FN(kFollowerBegin,"placed_prank",L"npc_arirFollower_C",L"ReceiveBeginPlay",Declared);
constexpr int kSpawnerTag=0x53555352,kBirthTag=0x5355424e;
void* spawning=nullptr;
void* followerTransformFn=nullptr;
V followerSpawnLocation{};
uint8_t trapEntrant = 0;
struct FollowerTarget {
    ue_wrap::CachedObjRef follower, pawn;
    uint8_t slot;
    int offset;
};
std::vector<FollowerTarget> assignedTargets;

uint8_t UniqueFollowerBoxOccupant();

void TargetEntrant(void* actor) {
    // getTarget() in 0.9.0n returns specificTarget if present, else player 0.
    // Keep the native AI, including its own targets for other encounter types.
    if (!actor || !session) return;
    const auto entrant = trapEntrant ? trapEntrant : UniqueFollowerBoxOccupant();
    if (!entrant || !session->IsSlotWorldReady(entrant)) return;
    auto* remote = coop::players::Registry::Get().Puppet(entrant);
    void* pawn = remote ? remote->GetActor() : nullptr;
    static R::InstanceOffset target(L"specificTarget");
    const int offset = target.Of(actor);
    if (offset < 0 || !pawn || !R::IsLive(pawn) ||
        ue_wrap::world_identity::WorldOf(pawn) != ue_wrap::world_identity::WorldOf(actor)) return;
    const auto existing = *reinterpret_cast<void**>(static_cast<uint8_t*>(actor)+offset);
    if (existing && R::IsLive(existing)) return;
    auto& assigned = assignedTargets.emplace_back();
    assigned.follower.Set(actor);
    assigned.pawn.Set(pawn);
    assigned.offset = offset;
    assigned.slot = entrant;
    E::WriteObjectField(actor,offset,pawn);
    UE_LOGI("placed-prank: native follower target is triggering guest slot %u",entrant);
}

void ReleaseTargets(net::Session* live) {
    std::erase_if(assignedTargets,[live](const FollowerTarget& target) {
        void* actor = target.follower.Get();
        if (!actor) return true;
        void* current = *reinterpret_cast<void**>(static_cast<uint8_t*>(actor)+target.offset);
        if (current != target.pawn.Raw()) return true; // native AI chose another target
        if (live && live->IsSlotWorldReady(target.slot) && target.pawn.Get()) {
            auto* remote = coop::players::Registry::Get().Puppet(target.slot);
            if (remote && remote->GetActor()==current) return false;
        }
        E::WriteObjectField(actor,target.offset,nullptr);
        return true;
    });
}
void OnFollowerTransform(void* context,void* source,void*) {
    if (!spawning || source!=spawning || context!=spawning) return;
    const auto frame=UH::CurrentCallerFrame();
    if (frame.codeOffset<0 || !frame.function ||
        !R::NameEquals(R::NameOf(frame.function),L"ExecuteUbergraph_trigger_spawnFollowingArir")) return;
    if (auto* result=static_cast<ue_wrap::FTransform*>(UH::CurrentResult())) {
        result->TX=followerSpawnLocation.X;
        result->TY=followerSpawnLocation.Y;
        result->TZ=followerSpawnLocation.Z;
    }
}

sg::Verdict OnFollowerBirth(const sg::Call& call) {
    if (spawning && ue_wrap::world_identity::WorldOf(call.object)==ue_wrap::world_identity::CurrentWorld())
        TargetEntrant(call.object);
    return sg::Verdict::Run;
}
sg::Verdict OnBeforeFollower(const sg::Call& call) {
    if (!session || !session->running() || session->role()!=net::Role::Host || spawning ||
        call.object!=ue_wrap::keyed_objects::Resolve(L"HZISJaWoCOPPPk0-fTx7fQ") ||
        ue_wrap::world_identity::WorldOf(call.object)!=ue_wrap::world_identity::CurrentWorld())
        return sg::Verdict::Run;

    // This graph reads its own transform twice, for BeginDeferred and Finish.
    // Move both native arguments to the same valid floor point before allocation.
    // Retrying after Finish left an uninitialised native character at the origin.
    spawning=call.object;
    V origin{}, floor{};
    void* cdo=R::FindClassDefaultObject(L"npc_arirFollower_C");
    const float height=cdo ? E::GetActorCharacterHalfHeight(cdo) : 0.f;
    if (followerTransformFn && height>0.f && height<=300.f &&
        E::TryGetActorLocation(call.object,origin) &&
        E::ProjectToNav(call.object,origin,{350.f,350.f,700.f},&floor)) {
        floor.Z+=height+2.f;
        followerSpawnLocation=floor;
        if (UH::SetArmed(followerTransformFn,&OnFollowerTransform,true))
            UE_LOGI("placed-prank: native susArir spawn directed to %.1f %.1f %.1f",floor.X,floor.Y,floor.Z);
    }
    return sg::Verdict::Run;
}
void OnAfterFollower(const sg::Call& call) {
    if (!spawning || call.object!=spawning) return;
    if (followerTransformFn) UH::SetArmed(followerTransformFn,&OnFollowerTransform,false);
    spawning=nullptr;
}
void* Member(void* owner,const wchar_t* name) {
    if (!owner) return nullptr;
    const int off=R::FindPropertyOffset(R::ClassOf(owner),name);
    if (off<0) return nullptr;
    void* obj=*reinterpret_cast<void**>(static_cast<uint8_t*>(owner)+off);
    return obj && R::IsLive(obj) ? obj : nullptr;
}

void* FindNamedBox(const wchar_t* name) {
    struct Search { const wchar_t* name; void* world; void* actor = nullptr; };
    Search match{name, ue_wrap::world_identity::CurrentWorld()};
    void* cls = ue_wrap::object_index::ClassByName(L"trigger_box_N_C");
    if (!cls || !match.world) return nullptr;
    ue_wrap::object_index::ForEachInstance(cls, [](void* context, void* actor, int32_t) {
        auto& match = *static_cast<Search*>(context);
        if (R::NameEquals(R::NameOf(actor), match.name) && ue_wrap::world_identity::WorldOf(actor) == match.world)
            match.actor = actor;
    }, &match);
    return match.actor;
}

void* ResolveBox(Box& row) {
    void* actor=row.actor.Get();
    if (!actor) {
        if (row.levelName) {
            actor=FindNamedBox(row.levelName);
        } else if (row.sourceField) {
            void* eventer=Member(ue_wrap::world_singleton::Gamemode(),L"eventer");
            actor=Member(Member(eventer,row.sourceField),L"triggerBox");
        }
        if (!actor && row.key)
            actor=ue_wrap::keyed_objects::Resolve(row.key);
        if (!actor || ue_wrap::world_identity::WorldOf(actor)!=ue_wrap::world_identity::CurrentWorld() ||
            !R::NameEquals(R::NameOf(R::ClassOf(actor)),L"trigger_box_N_C")) return nullptr;
        row.actor.Set(actor);
    }
    return actor;
}

sg::Verdict OnBoxArm(const sg::Call& call) {
    if (!session || !session->running() || session->role() != net::Role::Host ||
        ue_wrap::world_identity::WorldOf(call.object) != ue_wrap::world_identity::CurrentWorld()) return sg::Verdict::Run;
    // The two activators have the same key in untitled_1. makeKeys binds both to the first
    // object under that key. Point each at its own placed box before the native arm runs.
    void* eventer = Member(ue_wrap::world_singleton::Gamemode(), L"eventer");
    for (Box& row : boxes) {
        if (!row.levelName || call.object != Member(eventer, row.sourceField)) continue;
        static R::InstanceOffset triggerBox(L"triggerBox");
        const int offset = triggerBox.Of(call.object);
        void* expected = ResolveBox(row);
        if (offset >= 0 && expected && Member(call.object, L"triggerBox") != expected) {
            E::WriteObjectField(call.object, offset, expected);
            UE_LOGI("placed-prank: %ls bound to %ls", row.sourceField, row.levelName);
        }
        break;
    }
    return sg::Verdict::Run;
}

ue_wrap::script_gate::Verdict OnSharedOverlap(const ue_wrap::script_gate::Call& call) {
    using Verdict = ue_wrap::script_gate::Verdict;
    if (!session || session->role()!=net::Role::Client || !session->running() ||
        !ue_wrap::game_thread::IsGameThread() || ue_wrap::world_identity::WorldOf(call.object)!=ue_wrap::world_identity::CurrentWorld())
        return Verdict::Run;
    for (Box& row : boxes)
        if (ResolveBox(row)==call.object) return Verdict::Cancel;
    return Verdict::Run;
}

// triggerBase may run its target after the native overlap has returned.
// Attribute only the exact placed trap and only its unique current witness.
uint8_t UniqueFollowerBoxOccupant() {
    auto* zone=ue_wrap::keyed_objects::Resolve(L"kMxjLNqm7YMxx09NRHq5yA");
    auto& players=coop::players::Registry::Get();
    void* box = Member(zone, L"Box");
    if (!box || E::PlayerTouchesBox(E::RootComponentOf(players.Local()), box).value_or(true)) return 0;
    uint8_t winner=0;
    for (uint8_t slot=1;slot<net::kMaxPeers;++slot) {
        if (!session->IsSlotWorldReady(slot) || players.LifeOf(slot)!=coop::players::PuppetLife::Alive) continue;
        auto* remote=players.Puppet(slot);
        if (!remote || !remote->HasPose() ||
            !E::PlayerTouchesBox(E::RootComponentOf(remote->GetActor()), box).value_or(false)) continue;
        if (winner) return 0;
        winner=slot;
    }
    return winner;
}

// These controllers are born by runSpecialEvent at runtime. The fixed-map box
// registry above cannot name them. Only the host executes an overlap on them.
UE_FACT_FN(kVaccineVisit,"placed_prank",L"event_vaccine_C",L"BndEvt__event_funnyGascans_Box_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature",Declared);
UE_FACT_FN(kGascansVisit,"placed_prank",L"event_funnyGascans_C",L"BndEvt__event_funnyGascans_Box_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature",Declared);
UE_FACT_FN(kPilesVisit,"placed_prank",L"event_trashPiles_C",L"BndEvt__event_funnyGascans_Box_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature",Declared);
UE_FACT_FN(kLightVisit,"placed_prank",L"event_lightsTurnoffer_C",L"BndEvt__lightsTurnoffer_Box_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature",Declared);
struct VisitClass {
    const wchar_t* name;
    const ue_wrap::facts::Function& overlap;
    bool light;
};
const VisitClass visits[] = {
    {L"event_vaccine_C",kVaccineVisit,false}, {L"event_funnyGascans_C",kGascansVisit,false},
    {L"event_trashPiles_C",kPilesVisit,false}, {L"event_lightsTurnoffer_C",kLightVisit,true},
};
struct VisitorVolume {
    ue_wrap::CachedObjRef actor;
    bool armed=false, fired=false;
};
std::vector<VisitorVolume> visitorVolumes;

VisitorVolume& GetVisitorVolume(void* actor) {
    auto it=std::find_if(visitorVolumes.begin(),visitorVolumes.end(),[actor](const VisitorVolume& v){return v.actor.Is(actor);});
    if (it!=visitorVolumes.end()) return *it;
    auto& added=visitorVolumes.emplace_back();
    added.actor.Set(actor);
    return added;
}

sg::Verdict OnLootVolume(const sg::Call& call) {
    if (!session || !session->running() || !ue_wrap::game_thread::IsGameThread() ||
        ue_wrap::world_identity::WorldOf(call.object)!=ue_wrap::world_identity::CurrentWorld())
        return sg::Verdict::Run;
    if (session->role()==net::Role::Client) return sg::Verdict::Cancel;
    if (session->role()!=net::Role::Host) return sg::Verdict::Run;
    auto& state=GetVisitorVolume(call.object);
    if (state.fired) return sg::Verdict::Cancel;
    state.fired=true;
    return sg::Verdict::Run;
}

void InstallVisitWatches() {
    static bool installed[std::size(visits)]{};
    for (size_t i=0;i<std::size(visits);++i) {
        if (!installed[i]) installed[i]=sg::WatchName(visits[i].overlap,0x56495349,&OnLootVolume,nullptr);
    }
}

// 0.9.0n still looks up four keys from the old base. Preserve existing
// bindings if a map supplies them. On the stock map use the real entrance,
// garage keypad/door and the first lobby light group controlled by sec2.
bool ArmBaseLights(void* actor,void* box) {
    if (!Member(actor,L"gamemode")) return false; // native initialization has not run
    struct Binding { const wchar_t* field; const wchar_t* key; bool (*is)(void*); };
    constexpr Binding bindings[] = {
        {L"lightswitch",L"lightswitch_sec2",&ue_wrap::lightswitch::IsLightSwitch},
        {L"door",L"basedoor_entrance",&ue_wrap::door::IsDoor},
        {L"passlock",L"passlockIn_garage",&ue_wrap::passwordlock::IsPasswordLock},
        {L"door2",L"basedoor_garage",&ue_wrap::door::IsDoor},
    };
    int offsets[4]{};
    void* objects[4]{};
    bool missing=false;
    for (int i=0;i<4;++i) {
        offsets[i]=R::FindPropertyOffset(R::ClassOf(actor),bindings[i].field);
        if (offsets[i]<0) return false;
        objects[i]=Member(actor,bindings[i].field);
        if (!objects[i]) { missing=true; objects[i]=ue_wrap::keyed_objects::Resolve(bindings[i].key); }
        if (!objects[i] || !bindings[i].is(objects[i]) ||
            ue_wrap::world_identity::WorldOf(objects[i])!=ue_wrap::world_identity::WorldOf(actor)) return false;
    }
    if (!missing && E::GetComponentCollisionEnabled(box)!=0) return true;
    for (int i=0;i<4;++i) E::WriteObjectField(actor,offsets[i],objects[i]);
    return E::SetComponentCollisionEnabled(box,1);
}

void VisitDynamicBoxes(net::Session& s) {
    std::erase_if(visitorVolumes,[](const VisitorVolume& v){return !v.actor.Get();});
    void* world=ue_wrap::world_identity::CurrentWorld();
    for (const auto& kind:visits) {
        void* cls=ue_wrap::object_index::ClassByName(kind.name);
        if (!cls) continue;
        // Do not call an event Blueprint while its class index is being iterated.
        std::vector<ue_wrap::CachedObjRef> instances;
        ue_wrap::object_index::ForEachInstance(cls,[](void* ctx,void* actor,int32_t) {
            if (!R::NameStartsWith(R::NameOf(actor),L"Default__") &&
                ue_wrap::world_identity::WorldOf(actor)==ue_wrap::world_identity::CurrentWorld())
                static_cast<std::vector<ue_wrap::CachedObjRef>*>(ctx)->emplace_back().Set(actor);
        },&instances);
        for (auto& ref:instances) {
            void* actor=ref.Get();
            if (!actor || ue_wrap::world_identity::WorldOf(actor)!=world) continue;
            auto& state=GetVisitorVolume(actor);
            if (state.fired) continue;
            void* box=Member(actor,L"Box");
            if (!box) continue;
            if (kind.light && !state.armed) {
                const bool armed=ArmBaseLights(actor,box);
                if (!ref.Get() || !armed) continue;
                GetVisitorVolume(actor).armed=true;
            }
            const int mode=E::GetComponentCollisionEnabled(box);
            if (mode!=1 && mode!=3) continue;
            auto& players=coop::players::Registry::Get();
            // Enabling an overlap can synchronously run/despawn the controller.
            if (!ref.Get() || GetVisitorVolume(actor).fired || !sg::NameWatchLive(kind.overlap,0x56495349)) continue;
            for (uint8_t slot=1;slot<net::kMaxPeers;++slot) {
                if (!s.IsSlotWorldReady(slot) || players.LifeOf(slot)!=coop::players::PuppetLife::Alive) continue;
                auto* remote=players.Puppet(slot);
                void* pawn=remote ? remote->GetActor() : nullptr;
                void* capsule=Member(pawn,L"CapsuleComponent");
                if (!capsule || !E::PlayerTouchesBox(capsule,box).value_or(false)) continue;
                ue_wrap::ParamFrame call(ue_wrap::facts::Resolve(kind.overlap).Fn());
                if (call.valid() && call.Set<void*>(L"OverlappedComponent",box) &&
                    call.Set<void*>(L"OtherActor",pawn) && call.Set<void*>(L"OtherComp",capsule))
                    ue_wrap::Call(actor,call); // OnLootVolume consumes the native or synthetic edge once
                break;
            }
        }
    }
}
void Inspect(Box& row,net::Session& s) {
    void* actor=ResolveBox(row);
    if (!actor) return;
    static R::InstanceOffset count(L"N"),box(L"Box");
    static int activeOff=-1;
    static uint8_t activeMask=0;
    if (activeOff<0 && !R::FindBoolProperty(R::ClassOf(actor),L"IsActive",activeOff,activeMask)) return;
    const int n=count.Of(actor), b=box.Of(actor);
    if (n<0 || b<0) return;
    auto* bytes=static_cast<uint8_t*>(actor);
    if (!(bytes[activeOff]&activeMask) || *reinterpret_cast<int32_t*>(bytes+n)<=0) {
        row.entered=false; return;
    }
    void* part=*reinterpret_cast<void**>(bytes+b);
    if (!part || !R::IsLive(part)) return;
    const int collision=E::GetComponentCollisionEnabled(part);
    if (collision!=1 && collision!=3) {row.entered=false; return;}
    auto& players=coop::players::Registry::Get();
    uint8_t entrant=0;
    for (uint8_t slot=1;slot<net::kMaxPeers;++slot) {
        if (!s.IsSlotWorldReady(slot) || players.LifeOf(slot)!=coop::players::PuppetLife::Alive) continue;
        auto* remote=players.Puppet(slot);
        void* puppet=remote && remote->HasPose() ? remote->GetActor() : nullptr;
        if (E::PlayerTouchesBox(E::RootComponentOf(puppet), part).value_or(false)) {
            entrant=slot; break;
        }
    }
    if (!entrant) {row.entered=false; return;}
    if (row.entered) return;
    void* pawn=players.Local();
    constexpr auto overlap=L"BndEvt__Box_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature";
    ue_wrap::ParamFrame f(R::FindDispatchFunctionCached(R::ClassOf(actor),overlap));
    if (!pawn || !f.valid() || !f.Set<void*>(L"OverlappedComponent",part) || !f.Set<void*>(L"OtherActor",pawn)) return;
    // The host's native handler checks the actor class, consumes N and changes
    // collision, just as for the local player. A simultaneous host overlap
    // therefore cannot create a second set of props.
    const auto previousEntrant=trapEntrant;
    trapEntrant=row.sourceField && std::wstring_view(row.sourceField)==L"event_susArir" ? entrant : 0;
    row.entered=ue_wrap::Call(actor,f);
    trapEntrant=previousEntrant;
    if (row.entered) UE_LOGI("placed-prank: remote entry dispatched to the host's %ls",row.sourceField ? row.sourceField : row.key);
}
}
void OnFollowerAllocation(void* source,void* actor) {
    if (!spawning || source!=spawning) return;
    if (actor && R::NameEquals(R::NameOf(R::ClassOf(actor)),L"npc_arirFollower_C")) TargetEntrant(actor);
}
void Reset() {
    if (spawning && followerTransformFn)
        UH::SetArmed(followerTransformFn,&OnFollowerTransform,false);
    visitorVolumes.clear();
    for (Box& row : boxes) {row.actor.Reset(); row.entered=false;}
    next={};
    spawning=nullptr;
    trapEntrant=0;
    ReleaseTargets(nullptr);
    session=nullptr;
}
void Tick(net::Session* s) {
    if (!ue_wrap::game_thread::IsGameThread()) return;
    (void)ue_wrap::world_identity::CurrentWorld();
    if (world!=ue_wrap::world_identity::Generation()) {Reset();world=ue_wrap::world_identity::Generation();}
    session=s;
    if (!s || !s->running()) return;
    InstallVisitWatches();
    static bool birthWatch=false,spawnerWatch=false,armWatch=false;
    if (s->role()==net::Role::Host) {
        if (!armWatch) armWatch=sg::WatchName(kBoxArm,0x50424152,&OnBoxArm,nullptr);
        if (!followerTransformFn) {
            const auto transform=ue_wrap::facts::Resolve(kFollowerTransform);
            if (transform && R::FindParamSize(transform.Fn(),L"ReturnValue")==sizeof(ue_wrap::FTransform) &&
                UH::InstallPostHook(transform,&OnFollowerTransform,false)) followerTransformFn=transform.Fn();
        }
        if (!birthWatch) birthWatch=sg::WatchName(kFollowerBegin,kBirthTag,&OnFollowerBirth,nullptr);
        if (!spawnerWatch) spawnerWatch=sg::WatchName(kFollowerSpawner,kSpawnerTag,&OnBeforeFollower,&OnAfterFollower);
    }
    if (!watching) watching=ue_wrap::script_gate::WatchName(kSharedOverlap,0x50424f58,&OnSharedOverlap,nullptr);
    if (s->role()!=net::Role::Host || Clock::now()<next) return;
    next=Clock::now()+std::chrono::milliseconds(150);
    ReleaseTargets(s);
    if (ue_wrap::world_identity::CurrentWorldKind()!=ue_wrap::world_identity::WorldKind::Gameplay) return;
    VisitDynamicBoxes(*s);
    if (!s->AnyWorldReadyPeer()) return;
    for (Box& row:boxes) Inspect(row,*s);
}
}
