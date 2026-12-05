#include "coop/world/white_door_sync.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/world/spawn_authority.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/capsule_overlap.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/world_singleton.h"

#include <chrono>
#include <cmath>
#include <cstring>

namespace coop::white_door_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
namespace W = ue_wrap::world_identity;
namespace SG = ue_wrap::script_gate;
using Clock = std::chrono::steady_clock;
constexpr uint32_t kDoor = 0x57444F52; // WDOR
// The main map has one TheDoor. Its Blueprint tick drives the mesh and light
// from alpha, moveDir and speed. Only the host chooses a destination or direction.
struct State {
    ue_wrap::FVector location;
    ue_wrap::FRotator rotation;
    float alpha, speed;
    uint8_t opening, light, frame, sphereCollision, innerCollision;
    uint8_t reserved[3];
};
struct Message { net::EventCuePayload cue; State state; };
static_assert(sizeof(Message) == 60);
UE_FACT_FN(kOpen, "white_door", L"TheDoor_C", L"open", Declared);
UE_FACT_FN(kClose, "white_door", L"TheDoor_C", L"close", Declared);
UE_FACT_FN(kTeleport, "white_door", L"TheDoor_C", L"tp", Declared);
// Both overlap delegates enter the close branch directly, bypassing close().
UE_FACT_FN(kOuterOverlap, "white_door", L"TheDoor_C",
           L"BndEvt__TheDoor_Sphere_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature", Declared);
UE_FACT_FN(kInnerOverlap, "white_door", L"TheDoor_C",
           L"BndEvt__TheDoor_Sphere1_K2Node_ComponentBoundEvent_1_ComponentBeginOverlapSignature__DelegateSignature", Declared);
net::Session* session = nullptr;
uint32_t world = 0, sendSeq = 0, receiveSeq = 0;
State sent{}, desired{};
bool haveSent = false, pending = false, applied = false, wasOpening = false;
Clock::time_point poll{}, refresh{};

void CheckWorld() {
    (void)W::CurrentWorld();
    if (world == W::Generation()) return;
    world = W::Generation();
    haveSent = pending = applied = false;
    receiveSeq = 0;
    poll = refresh = {};
}
SG::Verdict Gate(const SG::Call&) {
    return spawn_authority::IsActiveClientSession() ? SG::Verdict::Cancel : SG::Verdict::Run;
}
template<class T> T* Field(void* actor, R::InstanceOffset& property) {
    const int offset = actor ? property.Of(actor) : -1;
    return offset < 0 ? nullptr : reinterpret_cast<T*>(static_cast<uint8_t*>(actor) + offset);
}
void* Part(void* actor, R::InstanceOffset& member) {
    void** p = Field<void*>(actor, member);
    return p && *p && R::IsLive(*p) ? *p : nullptr;
}
struct Bit {
    uint8_t* field{};
    uint8_t mask{};
    Bit(void* object, const wchar_t* name) {
        int32_t offset;
        if (object && R::FindBoolProperty(R::ClassOf(object), name, offset, mask))
            field = static_cast<uint8_t*>(object) + offset;
    }
    bool Read() const { return field && (*field & mask); }
    void Set(bool value) { if (value) *field |= mask; else *field &= ~mask; }
};
R::InstanceOffset alpha(L"alpha"), speed(L"speed"), light(L"RectLight"), frame(L"door2_frame"),
    sphere(L"Sphere"), inner(L"Sphere1"), openSound(L"openSound"), squeak(L"squeakSound");
bool Read(void* actor, State& state) {
    auto* a = Field<float>(actor, alpha);
    auto* v = Field<float>(actor, speed);
    Bit direction(actor, L"moveDir"), lit(Part(actor,light), L"bVisible"), framed(Part(actor,frame), L"bVisible");
    const int outerMode = E::GetComponentCollisionEnabled(Part(actor,sphere));
    const int innerMode = E::GetComponentCollisionEnabled(Part(actor,inner));
    if (!a || !v || !direction.field || !lit.field || !framed.field || outerMode < 0 || innerMode < 0 ||
        !E::TryGetActorLocation(actor,state.location) || !E::TryGetActorRotation(actor,state.rotation)) return false;
    state.alpha = *a;
    state.speed = *v;
    state.opening = direction.Read();
    state.light = lit.Read();
    state.frame = framed.Read();
    state.sphereCollision = static_cast<uint8_t>(outerMode);
    state.innerCollision = static_cast<uint8_t>(innerMode);
    return true;
}
bool CloseForRemotePawn(void* actor, const State& state, net::Session& host) {
    // The outer sphere overlaps Pawn. The inner sphere only responds to physics bodies.
    // A guest's puppet can have its physics collision parked on the host.
    if (!state.opening || (state.sphereCollision != 1 && state.sphereCollision != 3)) return false;
    void* outerSphere = Part(actor, sphere);
    static R::InstanceOffset capsule(L"CapsuleComponent");
    auto& registry = players::Registry::Get();
    for (uint8_t slot = 1; slot < players::kMaxPeers; ++slot) {
        if (!host.IsSlotWorldReady(slot) || registry.LifeOf(slot) != players::PuppetLife::Alive) continue;
        auto* remote = registry.Puppet(slot);
        void* pawn = remote ? remote->GetActor() : nullptr;
        if (!E::PlayerTouchesSphere(Part(pawn, capsule), outerSphere).value_or(false)) continue;
        ue_wrap::ParamFrame close(ue_wrap::facts::Resolve(kClose).Fn());
        return ue_wrap::Call(actor, close);
    }
    return false;
}
void Send(int slot, const State& state) {
    if (++sendSeq == 0) ++sendSeq;
    const Message m{{kDoor, 0, 0, 0, sendSeq}, state};
    if (slot >= 0) {
        session->SendReliableToSlot(slot, net::ReliableKind::EventCue, &m, sizeof(m));
    } else if (session->SendReliable(net::ReliableKind::EventCue, &m, sizeof(m))) {
        sent = state;
        haveSent = true;
        refresh = Clock::now() + std::chrono::seconds(10);
    }
}
bool Apply(void* actor) {
    State local{};
    if (!Read(actor,local)) return false;
    if (std::memcmp(&local.location,&desired.location,sizeof(local.location)) &&
        !E::SetActorLocation(actor,desired.location)) return false;
    if (std::memcmp(&local.rotation,&desired.rotation,sizeof(local.rotation)) &&
        !E::SetActorRotation(actor,desired.rotation)) return false;
    *Field<float>(actor,alpha) = desired.alpha;
    *Field<float>(actor,speed) = desired.speed;
    Bit(actor,L"moveDir").Set(desired.opening != 0);
    if (local.light != desired.light) E::SetComponentVisible(Part(actor,light),desired.light,false);
    if (local.frame != desired.frame) E::SetComponentVisible(Part(actor,frame),desired.frame,false);
    if (local.sphereCollision != desired.sphereCollision)
        E::SetComponentCollisionEnabled(Part(actor,sphere),desired.sphereCollision);
    if (local.innerCollision != desired.innerCollision)
        E::SetComponentCollisionEnabled(Part(actor,inner),desired.innerCollision);
    if (applied && !wasOpening && desired.opening) {
        E::PlayAudioComponent(Part(actor,openSound));
        E::PlayAudioComponent(Part(actor,squeak));
    }
    wasOpening = desired.opening;
    applied = true;
    return true;
}
}
void Tick(net::Session* s) {
    session = s;
    if (!s || !s->running() || !ue_wrap::game_thread::IsGameThread()) return;
    CheckWorld();
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay || Clock::now() < poll) return;
    poll = Clock::now() + std::chrono::milliseconds(200);
    static bool watched = false;
    if (!watched) watched = SG::WatchName(kOpen,kDoor,Gate,nullptr) && SG::WatchName(kClose,kDoor,Gate,nullptr) &&
                            SG::WatchName(kTeleport,kDoor,Gate,nullptr) &&
                            SG::WatchName(kOuterOverlap,kDoor,Gate,nullptr) && SG::WatchName(kInnerOverlap,kDoor,Gate,nullptr);
    if (s->role() == net::Role::Host && s->AnyWorldReadyPeer()) {
        State current{};
        void* actor = ue_wrap::world_singleton::Find(L"TheDoor_C");
        if (!Read(actor,current)) return;
        if (CloseForRemotePawn(actor,current,*s) && !Read(actor,current)) return;
        if (!haveSent || std::memcmp(&sent,&current,sizeof(current)) || Clock::now() >= refresh) Send(-1,current);
    } else if (s->role() == net::Role::Client && pending) {
        if (Apply(ue_wrap::world_singleton::Find(L"TheDoor_C"))) pending = false;
    }
}
void OnJoin(int slot) {
    if (!session || session->role() != net::Role::Host) return;
    CheckWorld();
    State state{};
    if (Read(ue_wrap::world_singleton::Find(L"TheDoor_C"),state)) Send(slot,state);
}
bool Take(const net::EventCuePayload& cue, const void* bytes, size_t length) {
    if (cue.cueId != kDoor) return false;
    if (!session || session->role() != net::Role::Client || !ue_wrap::game_thread::IsGameThread() ||
        length != sizeof(Message) || !cue.occurrence) return true;
    CheckWorld();
    if (receiveSeq && int32_t(cue.occurrence-receiveSeq) <= 0) return true;
    Message m{};
    std::memcpy(&m,bytes,sizeof(m));
    const auto& d = m.state;
    for (float v : {d.location.X,d.location.Y,d.location.Z,d.rotation.Pitch,d.rotation.Yaw,d.rotation.Roll})
        if (!std::isfinite(v) || std::fabs(v) > 1e7f) return true;
    if (!(d.alpha >= 0 && d.alpha <= 1 && d.speed >= 0 && d.speed <= 100) ||
        d.opening > 1 || d.light > 1 || d.frame > 1 || d.sphereCollision > 3 || d.innerCollision > 3) return true;
    desired = d;
    receiveSeq = cue.occurrence;
    pending = true;
    poll = {};
    return true;
}
void Reset() {
    session = nullptr;
    sendSeq = receiveSeq = world = 0;
    haveSent = pending = applied = false;
    poll = refresh = {};
}
}
