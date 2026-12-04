#include "coop/world/noiser_sync.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/component_calls.h"
#include "ue_wrap/core/kismet_timer.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_pawn.h"
#include "ue_wrap/world/active_events.h"
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace coop::noiser_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
namespace AE = ue_wrap::active_events;
namespace WI = ue_wrap::world_identity;
enum State : uint8_t { Moving = 1, Stopping, Ended };

struct Copy { ue_wrap::CachedObjRef actor; uint8_t state = 0; };
std::unordered_map<uint32_t, Copy> g_copies;
std::unordered_map<uint32_t, ue_wrap::FVector> g_origins;
uint32_t g_generation = 0, g_births = 0, g_ends = 0;

void ObserveWorld() {
    const auto current = WI::Generation();
    if (current == g_generation) return;
    g_generation = current;
    g_copies.clear();
    g_origins.clear();
    g_births = 0;
    g_ends = 0;
}

bool MakePacket(void* actor, State state, bool snapshot, net::EventSnapshotPayload& p) {
    const int32_t serial = R::AllocateSlotSerial(R::InternalIndexOf(actor));
    if (serial <= 0) return false;
    p.noiserId = static_cast<uint32_t>(serial);
    p.noiserState = state;
    std::memcpy(p.className, "noiser_C", sizeof("noiser_C"));
    std::memcpy(p.rowName, "alienSounds", sizeof("alienSounds"));
    if (state == Ended) return true;
    auto origin = g_origins.find(p.noiserId);
    if (origin == g_origins.end()) {
        ue_wrap::FVector at{};
        if (!E::TryGetActorLocation(actor, at)) return false;
        origin = g_origins.emplace(p.noiserId, at).first;
    }
    p.noiserX = origin->second.X; p.noiserY = origin->second.Y; p.noiserZ = origin->second.Z;
    p.nextNoiseSec = -1.f;
    if (snapshot) {
        p.nextNoiseSec = ue_wrap::kismet_timer::Remaining(actor, L"timer");
        static int32_t offset = -1;
        static uint8_t mask = 0;
        if (offset < 0) R::FindBoolProperty(R::ClassOf(actor), L"walk", offset, mask);
        if (offset >= 0 && mask && !(reinterpret_cast<uint8_t*>(actor)[offset] & mask))
            p.noiserState = Stopping;
    }
    return true;
}

// The native final branch unregisters the actor just before K2_DestroyActor.
// A local sighting may already have run it. Never decrement another event's count.
void Retire(Copy& copy) {
    void* actor = copy.actor.Get();
    if (!actor || !WI::CurrentWorld() || copy.actor.StampedWorld() != WI::CurrentWorld()) return;
    AE::Senders senders{};
    if (!AE::EnsureResolved() || !AE::ReadSenders(senders) || senders.num < 0 || senders.num > 4096 ||
        (senders.num && !senders.data)) {
        ue_wrap::component_calls::CallParamlessNamed(actor, L"despawn");
        return;
    }
    for (int i = 0; i < senders.num; ++i) {
        if (senders.data[i] != actor) continue;
        void* lib = R::FindClassDefaultObject(L"lib_C");
        void* fn = lib ? R::FindFunction(R::ClassOf(lib), L"setEvent") : nullptr;
        ue_wrap::ParamFrame frame(fn);
        if (!fn || !frame.Set<bool>(L"isEventActive", false) ||
            !frame.Set<void*>(L"__WorldContext", actor) || !ue_wrap::Call(lib, frame)) {
            ue_wrap::component_calls::CallParamlessNamed(actor, L"despawn");
            return;
        }
        break;
    }
    E::DestroyActor(actor);
    copy.actor.Reset();
}
}  // namespace

namespace {
void Broadcast(net::Session& session, void* sender, State state) {
    ObserveWorld();
    net::EventSnapshotPayload p{};
    if (!MakePacket(sender, state, false, p)) return;
    for (int slot = 1; slot < net::kMaxPeers; ++slot)
        if (session.IsSlotWorldReady(slot))
            session.SendReliableToSlot(slot, net::ReliableKind::EventSnapshot, &p, sizeof(p));
    if (state == Ended) g_origins.erase(p.noiserId);
}
}  // namespace

void OnEdge(net::Session& session, void* sender, bool active) { Broadcast(session, sender, active ? Moving : Ended); }
void OnStopping(net::Session& session, void* sender) { Broadcast(session, sender, Stopping); }

bool Snapshot(net::Session& session, int slot, void* sender) {
    ObserveWorld();
    net::EventSnapshotPayload p{};
    if (!MakePacket(sender, Moving, true, p)) return false;
    return session.SendReliableToSlot(slot, net::ReliableKind::EventSnapshot, &p, sizeof(p));
}

void Apply(const net::EventSnapshotPayload& p) {
    ObserveWorld();
    if (WI::CurrentWorldKind() != WI::WorldKind::Gameplay || !p.noiserId ||
        p.noiserState < Moving || p.noiserState > Ended) return;
    if (p.noiserState != Ended && (!std::isfinite(p.noiserX) || !std::isfinite(p.noiserY) ||
        !std::isfinite(p.noiserZ) || !std::isfinite(p.nextNoiseSec))) return;
    Copy& copy = g_copies[p.noiserId];
    if (copy.state >= p.noiserState) return;
    if (p.noiserState == Ended) {
        if (copy.state) ++g_ends;
        Retire(copy);
        copy.state = Ended;
        return;
    }
    if (!copy.state) {
        void* cls = ue_wrap::object_index::ClassByName(L"noiser_C");
        void* actor = cls ? E::SpawnActor(cls, {p.noiserX, p.noiserY, p.noiserZ}) : nullptr;
        if (!actor) { UE_LOGW("noiser: source %u could not be restored", p.noiserId); return; }
        copy.actor.Set(actor);
        ++g_births;
        // BeginPlay sets its native one-shot timer. A join retains the remaining
        // interval; subsequent rolls, movement and audibility belong to this viewer.
        if (p.nextNoiseSec > 0.f && p.nextNoiseSec <= 10.f)
            ue_wrap::kismet_timer::SetOneShot(actor, L"timer", p.nextNoiseSec);
    }
    if (p.noiserState == Stopping && copy.actor.Get())
        ue_wrap::component_calls::CallParamlessNamed(copy.actor.Get(), L"despawn");
    copy.state = p.noiserState;
}

void Clear() {
    for (auto& member : g_copies) Retire(member.second);
    g_copies.clear();
    g_origins.clear();
    g_births = 0;
    g_ends = 0;
    g_generation = 0;
}
uint32_t Births() { return g_births; }
uint32_t Ends() { return g_ends; }
}  // namespace coop::noiser_sync
