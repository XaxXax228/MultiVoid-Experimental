#include "coop/items/fishing_line.h"

#include "coop/element/registry.h"
#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/net/wire_key_util.h"
#include "coop/player/hand_item.h"
#include "coop/player/players_registry.h"
#include "coop/props/prop_echo_suppress.h"
#include "coop/props/prop_element_tracker.h"
#include "coop/props/prop_lifecycle.h"
#include "coop/props/prop_synth_key.h"
#include "coop/props/prop_key_index.h"
#include "coop/session/net_pump.h"
#include "ue_wrap/actors/fishing_line.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/actor_end_play.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"

#include <array>
#include <cmath>
#include <cstring>

namespace coop::fishing_line {
namespace {
namespace F = ue_wrap::fishing_line;
namespace E = ue_wrap::engine;
namespace S = ue_wrap::script_gate;
namespace W = ue_wrap::world_identity;
using ue_wrap::CachedObjRef;
UE_FACT_FN(kBegin, "fishing_line", L"fishingRodString_C", L"ReceiveBeginPlay", Declared);
UE_FACT_FN(kTick, "fishing_line", L"fishingRodString_C", L"ReceiveTick", Declared);
UE_FACT_FN(kEnd, "fishing_line", L"fishingRodString_C", L"ReceiveDestroyed", Declared);
constexpr int kTag = 0x464C494E;
struct Frame {
    uint8_t slot = 0, active = 0;
    uint16_t reserved = 0;
    uint32_t cast = 0;
    F::Shape shape{};
    net::WireKey caught{};
};
static_assert(sizeof(Frame) == 80);
struct Slot {
    Frame want{};
    CachedObjRef rod, line;
    uint32_t builtCast = 0;
    bool configured = false;
    uint64_t nextBuild = 0;
};
std::array<Slot, net::kMaxPeers> slots;
struct Sent {
    Frame frame{};
    uint64_t at = 0;
};
// A connection's own cursor keeps a new viewer or a send retry independent of other viewers.
std::array<std::array<Sent, net::kMaxPeers>, net::kMaxPeers> sent;
CachedObjRef localLine;
uint32_t localCast = 0, world = 0;
uint64_t nextTick = 0;
void* stopping = nullptr;
struct SourceCatch {
    CachedObjRef actor, line;
    element::ElementId eid = element::kInvalidId;
    float remaining = -1.f;
};
SourceCatch localCatch;
element::ElementId lost = element::kInvalidId;
void CatchEnded(void* actor, ue_wrap::actor_end_play::Reason reason) {
    // The local guest's hooked object has a host EID, so the general mirror reaper
    // leaves it to the host. AActor's lifespan expiry bypasses K2_DestroyActor.
    // EndPlay runs before kill flags. Record only this native timed removal and let
    // the game-thread pump deliver it on the existing prop-destroy channel.
    if (reason != ue_wrap::actor_end_play::Reason::Destroyed || !localCatch.actor.Is(actor) ||
        localCatch.remaining <= 0.f || localCatch.remaining > 2.f ||
        !element::Registry::IsAllowedHostAllocatedEid(localCatch.eid) ||
        !localCatch.line.Is(F::ActiveLine(hand_item::LocalHandActor())) ||
        prop_echo_suppress::IsIncomingDestroy(actor)) return;
    lost = localCatch.eid;
    UE_LOGI("fishing_line: native hooked actor finished its lifespan eid=%u key='%ls'",
            static_cast<unsigned>(lost),ue_wrap::prop::GetInteractableKeyString(actor).c_str());
    localCatch = {};
}

S::Verdict Passive(const S::Call& call) {
    if (stopping && call.object == stopping) return S::Verdict::Cancel;
    for (const auto& slot : slots)
        if (slot.line.Is(call.object)) return S::Verdict::Cancel;
    return S::Verdict::Run;
}
void Destroy(Slot& slot) {
    if (void* line = slot.line.Get()) {
        F::Unbind(slot.rod.Get(), line);
        F::Hide(line);
        stopping = line;
        E::DestroyActor(line);
        stopping = nullptr;
    } else if (slot.line.Is(slot.line.Raw())) {
        // Travel may already have selected a new UWorld while the old actor's
        // slot and serial are still live. Clear its borrowed object fields
        // without dispatching to the retiring world or leaving the fish in it.
        void* oldRod = slot.rod.Is(slot.rod.Raw()) ? slot.rod.Raw() : nullptr;
        F::Unbind(oldRod, slot.line.Raw());
    }
    slot.line.Reset();
    slot.rod.Reset();
    slot.builtCast = 0;
    slot.configured = false;
}
void CurrentWorld() {
    if (world == W::Generation()) return;
    Reset();
    world = W::Generation();
}
bool Reasonable(const ue_wrap::FVector& p) {
    return std::abs(p.X) <= 10000000.f && std::abs(p.Y) <= 10000000.f && std::abs(p.Z) <= 10000000.f;
}
bool Within(const ue_wrap::FVector& a, const ue_wrap::FVector& b, float maximum) {
    const float x=a.X-b.X, y=a.Y-b.Y, z=a.Z-b.Z;
    return x*x + y*y + z*z <= maximum*maximum;
}
bool Valid(const Frame& f) {
    if (f.slot >= net::kMaxPeers || f.active > 1 || f.reserved || f.caught.len > sizeof(f.caught.data)) return false;
    for (size_t i=0; i<f.caught.len; ++i)
        if (static_cast<unsigned char>(f.caught.data[i]) < 33 || static_cast<unsigned char>(f.caught.data[i]) > 126) return false;
    if (!f.active) return !f.caught.len;
    const auto& s = f.shape;
    return f.cast && s.length >= 0.f && s.length <= 20000.f && Reasonable(s.tip) && Reasonable(s.buoy) &&
           Reasonable(s.hook) && Within(s.tip, s.buoy, s.length+2500.f) && Within(s.buoy, s.hook, 6000.f);
}
bool Changed(const Frame& a, const Frame& b) {
    return a.active != b.active || a.cast != b.cast || (a.active &&
        (a.shape.length != b.shape.length || std::memcmp(&a.caught, &b.caught, sizeof(a.caught)) ||
        !Within(a.shape.tip,b.shape.tip,0.5f) || !Within(a.shape.hook,b.shape.hook,0.5f) ||
        !Within(a.shape.buoy,b.shape.buoy,0.5f)));
}
void Send(net::Session& session, int target, const Frame& f, uint64_t now) {
    auto& cursor = sent[f.slot][target];
    if (!Changed(cursor.frame,f) && (!f.active || now-cursor.at < 950)) return;
    if (session.TrySendReliableToSlot(target, net::ReliableKind::FishingLine, &f, sizeof(f))) {
        cursor.frame = f;
        cursor.at = now;
    }
}

void* ExistingCatch(const net::WireKey& key) {
    if (!key.len) return nullptr;
    const auto name = net::StringFromWireKey(key);
    void* a = prop_key_index::Find(name);
    return a && prop_key_index::AnotherHolder(name,a) == prop_key_index::Read::Miss ? a : nullptr;
}
void Apply(Slot& s, void* rod, uint64_t now) {
    const auto& f = s.want;
    if (!f.active || !F::Rod(rod) || !F::NearRod(rod,f.shape.tip)) {
        Destroy(s);
        return;
    }
    if (s.line.Alive() && (!s.rod.Is(rod) || s.builtCast != f.cast)) Destroy(s);
    if (!s.line.Alive()) {
        if (now < s.nextBuild || !S::NameWatchLive(kBegin,kTag) || !S::NameWatchLive(kTick,kTag) ||
            !S::NameWatchLive(kEnd,kTag)) return;
        s.nextBuild = now+1000;
        void* cls = F::LineClass();
        if (!cls) return;
        prop_echo_suppress::ScopedMirrorSpawn quiet;
        void* line = E::BeginDeferredSpawn(cls,f.shape.tip,{});
        if (!line) return;
        s.line.Set(line);
        s.rod.Set(rod);
        s.builtCast = f.cast;
        s.configured = false;
        // The script gate has the exact identity before Finish can dispatch BeginPlay or a tick.
        if (!E::FinishDeferredSpawn(line,f.shape.tip,{}) || !s.line.Alive()) { Destroy(s); return; }
    }
    if (!s.configured) s.configured = F::Configure(rod,s.line.Get());
    if (s.configured) F::Apply(rod,s.line.Get(),f.shape,ExistingCatch(f.caught));
}
}  // namespace

bool IsLocalCatch(void* actor) {
    return F::IsCatch(F::ActiveLine(hand_item::LocalHandActor()), actor);
}
void Install() {
    ue_wrap::actor_end_play::AddSink(&CatchEnded);
    S::WatchName(kBegin,kTag,&Passive,nullptr);
    S::WatchName(kTick,kTag,&Passive,nullptr);
    S::WatchName(kEnd,kTag,&Passive,nullptr);
}
void OnPeerGone(uint8_t slot) {
    if (slot >= slots.size()) return;
    Destroy(slots[slot]);
    slots[slot] = {};
    sent[slot] = {};
    for (auto& owner : sent) owner[slot] = {};
}
void Reset() {
    for (auto& slot : slots) { Destroy(slot); slot = {}; }
    sent = {};
    localLine.Reset();
    localCast = 0;
    localCatch = {};
    lost = element::kInvalidId;
    nextTick = 0;
}
void OnMessage(net::Session& session, const void* data, size_t size, int sender) {
    if (!session.connected() || size != sizeof(Frame)) return;
    const bool host = session.role() == net::Role::Host;
    Frame f{};
    std::memcpy(&f,data,sizeof(f));
    if (!Valid(f) || (host && (sender <= 0 || f.slot != sender || !session.IsSlotWorldReady(sender))) ||
        (!host && (sender != 0 || !net_pump::IsWorldSettled() || f.slot == players::Registry::Get().LocalPeerId()))) return;
    CurrentWorld();
    slots[f.slot].want = f;
}
void Tick(net::Session& session) {
    CurrentWorld();
    if (!session.connected()) return;
    const bool host = session.role() == net::Role::Host;
    if (host ? !session.AnyWorldReadyPeer() : !net_pump::IsWorldSettled()) return;
    const auto now = net::NowMs();
    if (now < nextTick) return;
    nextTick = now+125;
    if (!host && lost != element::kInvalidId) {
        net::PropDestroyPayload remove{};
        remove.elementId = lost;
        if (session.SendPropDestroy(remove)) lost = element::kInvalidId;
    }
    localCatch = {};
    const uint8_t self = players::Registry::Get().LocalPeerId();
    if (self >= slots.size()) return;
    Frame own{};
    own.slot = self;
    void* rod = hand_item::LocalHandActor();
    void* line = rod && (host || net_pump::IsInAnnouncedWorld(rod)) ? F::ActiveLine(rod) : nullptr;
    // A replacement line can first be observed while its native children are still
    // being constructed. Retire the previous cast until all endpoints can be read.
    slots[self].want = own;
    if (line) {
        if (!localLine.Is(line)) {
            localLine.Set(line);
            if (++localCast == 0) ++localCast;
        }
        void* caught = nullptr;
        own.active = 1;
        own.cast = localCast;
        if (F::Read(rod,line,own.shape,caught) && Valid(own)) {
            if (caught && ue_wrap::prop::IsDescendantOfProp(caught)) {
                auto key = ue_wrap::prop::GetKeyString(caught);
                if ((key.empty() || key == L"None") &&
                    element::Registry::Get().EidForActor(caught) == element::kInvalidId) {
                    // The native graph can spawn a deferred generic prop without a saved
                    // identity. Give only the actual, current catch a persistent world key.
                    key = prop_synth_key::MintFreshKeyForDuplicate(caught);
                    if (host && !key.empty()) {
                        prop_element_tracker::UnmarkProcessedInit(caught);
                        prop_lifecycle::ExpressSpawnedProp(caught);
                    }
                }
                if (!key.empty() && key != L"None" && key.size() <= sizeof(own.caught.data)) {
                    net::WireKeyFromString(key,own.caught);
                    if (!host) {
                        localCatch.actor.Set(caught);
                        localCatch.line.Set(line);
                        localCatch.eid = element::Registry::Get().EidForActor(caught);
                        localCatch.remaining = F::RemainingLife(caught);
                    }
                }
            }
            if (Valid(own)) slots[self].want = own;
        }
    } else {
        localLine.Reset();
    }
    for (uint8_t owner=0; owner<slots.size(); ++owner) {
        auto& slot = slots[owner];
        void* mirror = nullptr;
        if (owner != self) {
            mirror = hand_item::MirrorActorForSlot(owner);
            Apply(slot,mirror,now);
        }
        if (!host) {
            if (owner == self) Send(session,0,slot.want,now);
            continue;
        }
        // A guest may report its own rod only. Validate its reported tip against
        // the host's actual hand mirror before another viewer receives the cast.
        Frame relayed = slot.want;
        relayed.slot = owner;
        if (owner != self && relayed.active && (!F::Rod(mirror) || !F::NearRod(mirror,relayed.shape.tip))) {
            relayed = {};
            relayed.slot = owner;
        }
        for (int target=1; target<net::kMaxPeers; ++target)
            if (target != owner && session.IsSlotWorldReady(target)) Send(session,target,relayed,now);
    }
}
}  // namespace coop::fishing_line
