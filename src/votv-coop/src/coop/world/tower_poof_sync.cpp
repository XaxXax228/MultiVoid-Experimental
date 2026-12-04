#include "coop/world/tower_poof_sync.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/world/world_singleton.h"

#include <chrono>

namespace coop::tower_poof_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace W = ue_wrap::world_identity;
namespace E = ue_wrap::engine;
using Clock = std::chrono::steady_clock;
constexpr uint32_t kTowerState = 120;
UE_FACT_FN(kHide, "tower_poof_sync", L"radiotower_C", L"setHidden", Declared);
net::Session* session = nullptr;
uint32_t world = 0, seq = 0, received = 0;
int lastSent = -1, localBefore = -1;
bool desired = false;
Clock::time_point next{};

void CheckWorld() {
    (void)W::CurrentWorld();
    if (world == W::Generation()) return;
    world = W::Generation();
    localBefore = lastSent = -1;
    received = 0;
    next = {};
}
void* Member(void* owner, R::InstanceOffset& property) {
    const int offset = owner ? property.Of(owner) : -1;
    if (offset < 0) return nullptr;
    void* part = *reinterpret_cast<void**>(static_cast<uint8_t*>(owner) + offset);
    return part && R::IsLive(part) ? part : nullptr;
}
void* Tower() {
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay) return nullptr;
    static R::InstanceOffset tower(L"radiotower");
    void* actor = Member(ue_wrap::world_singleton::Gamemode(), tower);
    return actor && W::WorldOf(actor) == W::CurrentWorld() &&
           R::NameEquals(R::NameOf(R::ClassOf(actor)), L"radiotower_C") ? actor : nullptr;
}
bool Read(void* actor, bool& hidden) {
    static R::InstanceOffset top(L"top");
    void* component = Member(actor, top);
    static int offset = -1;
    static uint8_t mask = 0;
    if (!component || (offset < 0 && !R::FindBoolProperty(R::ClassOf(component), L"bHiddenInGame", offset, mask))) return false;
    hidden = (static_cast<uint8_t*>(component)[offset] & mask) != 0;
    return true;
}
bool Apply(void* actor, bool hidden) {
    static R::InstanceOffset west(L"segm_w"), red(L"segm_r"), ladder(L"ladder"), child(L"ChildActor");
    void* w = Member(actor, west);
    void* r = Member(actor, red);
    void* climb = Member(Member(actor, ladder), child);
    ue_wrap::ParamFrame params(ue_wrap::facts::Resolve(kHide).Fn());
    if (!w || !r || !climb || !params.valid() || !params.Set<bool>(L"newHidden", hidden)) return false;
    const uint8_t collision = hidden ? 0 : 3;
    // The original check/reappear graph applies the visibility of all fourteen
    // pieces together and updates both the tower and its child ladder collision.
    return E::SetActorEnableCollision(actor, !hidden) && E::SetActorEnableCollision(climb, !hidden) &&
           E::SetComponentCollisionEnabled(w, collision) && E::SetComponentCollisionEnabled(r, collision) &&
           ue_wrap::Call(actor, params);
}
bool Send(int slot, bool hidden) {
    if (++seq == 0) ++seq;
    const net::EventCuePayload msg{kTowerState, float(hidden), 0.f, 0.f, seq};
    if (slot >= 0) return session->SendReliableToSlot(slot, net::ReliableKind::EventCue, &msg, sizeof(msg));
    return session->SendReliable(net::ReliableKind::EventCue, &msg, sizeof(msg));
}
}
void Install(net::Session* s) {
    session = s;
    if (!session || !session->running() || !ue_wrap::game_thread::IsGameThread()) return;
    CheckWorld();
    const auto now = Clock::now();
    if (now < next) return;
    next = now + std::chrono::milliseconds(100);
    void* tower = Tower();
    bool hidden;
    if (!Read(tower, hidden)) return;
    if (s->role() == net::Role::Host && s->AnyWorldReadyPeer()) {
        if (lastSent != int(hidden) && Send(-1, hidden)) lastSent = int(hidden);
    } else if (s->role() == net::Role::Client && received) {
        if (localBefore < 0) localBefore = int(hidden);
        if (hidden != desired) Apply(tower, desired);
    }
}
void OnJoin(int slot) {
    if (!session || session->role() != net::Role::Host) return;
    CheckWorld();
    bool hidden;
    if (Read(Tower(), hidden)) Send(slot, hidden);
}
bool OnCue(const net::EventCuePayload& msg) {
    if (msg.cueId != kTowerState) return false;
    CheckWorld();
    if (!session || session->role() != net::Role::Client || !msg.occurrence ||
        (received && int32_t(msg.occurrence - received) <= 0) ||
        !(msg.x == 0.f || msg.x == 1.f) || msg.y != 0.f || msg.z != 0.f) return true;
    desired = msg.x == 1.f;
    received = msg.occurrence;
    next = {};
    return true;
}
void Reset() {
    if (ue_wrap::game_thread::IsGameThread()) {
        CheckWorld();
        bool hidden;
        void* tower = localBefore >= 0 ? Tower() : nullptr;
        if (Read(tower, hidden) && hidden != bool(localBefore)) Apply(tower, bool(localBefore));
    }
    localBefore = lastSent = -1;
    seq = received = 0;
    session = nullptr;
    next = {};
}
}
