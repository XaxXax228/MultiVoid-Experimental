#include "coop/interactables/battery_charger_sync.h"

#include "coop/element/bind_wait.h"
#include "coop/element/intent_authority.h"
#include "coop/element/registry.h"
#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/session/net_pump.h"

#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/reflection_props.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/devices/battery_charger.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace coop::battery_charger_sync {
namespace {

namespace BC = ue_wrap::battery_charger;
namespace OI = ue_wrap::object_index;
namespace R = ue_wrap::reflection;
namespace SG = ue_wrap::script_gate;
namespace WI = ue_wrap::world_identity;
using Op = net::BatteryChargerOp;
using Message = net::BatteryChargerPayload;
constexpr auto kStateKind = net::ReliableKind::BatteryChargerState;
constexpr auto kIntentKind = net::ReliableKind::BatteryChargerIntent;
constexpr int kTag = 0x42434847;
constexpr uint64_t kWaitMs = 8000;
constexpr uint64_t kLeaseMs = 16000;
UE_FACT_FN(kPutIn, "battery_charger_sync", L"prop_batteryCharger_C", L"putIn", Declared);
UE_FACT_FN(kTick, "battery_charger_sync", L"prop_batteryCharger_C", L"ReceiveTick", Declared);

struct Pending {
    Message message{};
    ue_wrap::CachedObjRef charger, player, battery;
    uint64_t until = 0;
};
struct Lease {
    Message grant{};
    ue_wrap::CachedObjRef charger;
    uint64_t until = 0;
    uint32_t generation = 0, lastId = 0;
};
struct Sent {
    BC::State state;
    uint32_t sweep = 0;
};
Pending pending;
std::array<Lease, net::kMaxPeers> leases;
std::unordered_map<uint32_t, Sent> sent;
std::unordered_map<uint32_t, uint32_t> received;
net::Session* session = nullptr;
uint32_t serial = 0, sweep = 0, world = 0;
uint64_t nextSweep = 0;
bool replaying = false;

uint32_t NextId() { if (!++serial) ++serial; return serial; }
bool ValidCharge(float n) { return std::isfinite(n) && n >= 0.f && n <= 100.f; }
bool ValidSlotCharge(float n) { return n == -1.f || ValidCharge(n); }
bool Current(void* actor) { return BC::IsCharger(actor) && WI::WorldOf(actor) == WI::CurrentWorld(); }
bool ValidState(const Message& m) {
    return m.powered <= 1 && std::all_of(std::begin(m.charge), std::end(m.charge), ValidSlotCharge);
}
BC::State Unpack(const Message& m) {
    BC::State out;
    std::copy(std::begin(m.charge), std::end(m.charge), out.charge.begin());
    out.powered = m.powered != 0;
    return out;
}
void Pack(Message& m, const BC::State& state) {
    std::copy(state.charge.begin(), state.charge.end(), m.charge);
    m.powered = state.powered;
}

void ClearWorld() {
    pending = {};
    leases = {};
    sent.clear();
    received.clear();
    nextSweep = 0;
}
void CheckWorld() {
    if (world == WI::Generation()) return;
    world = WI::Generation();
    ClearWorld();
}

bool Reserved(void* actor, int slot) {
    const auto now = net::NowMs();
    for (size_t i = 1; i < leases.size(); ++i) {
        const auto& lease = leases[i];
        if (lease.until > now && lease.grant.slot == slot && lease.charger.Is(actor) &&
            session->IsSlotWorldReady(static_cast<int>(i)) &&
            session->peerGenerationForSlot(static_cast<int>(i)) == lease.generation) return true;
    }
    return false;
}

SG::Verdict BeforeUse(const SG::Call& call) {
    if (!session || !session->connected() || replaying || !Current(call.object)) return SG::Verdict::Run;
    const int slot = BC::ViewedSlot(call.object);
    if (slot < 0) return SG::Verdict::Run;
    if (session->role() == net::Role::Host) {
        return Reserved(call.object, slot) ? SG::Verdict::Cancel : SG::Verdict::Run;
    }
    if (!net_pump::IsInAnnouncedWorld(call.object)) return SG::Verdict::Run;
    if (pending.message.id) return SG::Verdict::Cancel;
    void* player = players::Registry::Get().Local();
    const int32_t input = R::FindParamOffset(call.function, L"InputPin");
    if (!player || !call.locals || input < 0 || *reinterpret_cast<void* const*>(call.locals + input) != player)
        return SG::Verdict::Cancel;
    BC::State before;
    if (!BC::Read(call.object, before)) return SG::Verdict::Cancel;
    const bool take = before.charge[slot] >= 0.f;
    float charge = -1.f;
    void* battery = take ? nullptr : BC::HeldAccumulator(player, charge);
    if (!take && !battery) return SG::Verdict::Run;  // native hint, with no compatible battery to consume
    if (!take && !ValidCharge(charge)) return SG::Verdict::Cancel;
    const auto eid = element::Registry::Get().EidForActor(call.object);
    if (!eid || eid == element::kInvalidId) return SG::Verdict::Cancel;
    Message request{static_cast<uint32_t>(eid), NextId(), {}, Op::Request,
                    static_cast<uint8_t>(slot), static_cast<uint8_t>(take), 0};
    request.charge[slot] = charge;
    if (session->SendReliable(kIntentKind, &request, sizeof(request))) {
        pending.message = request;
        pending.charger.Set(call.object);
        pending.player.Set(player);
        pending.battery.Set(battery);
        pending.until = net::NowMs() + kWaitMs;
    }
    return SG::Verdict::Cancel;
}

SG::Verdict BeforeCharge(const SG::Call& call) {
    return session && session->connected() && session->role() == net::Role::Client &&
           net_pump::IsInAnnouncedWorld(call.object) ? SG::Verdict::Cancel : SG::Verdict::Run;
}

void ApplyState(const Message& m);
void ReplayState(const uint8_t* bytes, size_t n, int sender) {
    if (n != sizeof(Message) || sender != 0) return;
    Message m{};
    std::memcpy(&m, bytes, sizeof(m));
    ApplyState(m);
}
void ApplyState(const Message& m) {
    void* actor = element::LivePropActor(m.eid);
    if (!actor) {
        element::bind_wait::Hold(m.eid, static_cast<uint16_t>(kStateKind), 0, &ReplayState, &m, sizeof(m), true);
        return;
    }
    if (!Current(actor)) return;
    auto& last = received[m.eid];
    if (last && static_cast<int32_t>(m.id - last) <= 0) return;
    if (BC::Apply(actor, Unpack(m))) last = m.id;
}

void HandleHostReply(const Message& m) {
    if (pending.message.op != Op::Request || pending.message.id != m.id || pending.message.eid != m.eid ||
        pending.message.slot != m.slot) return;
    if (m.op == Op::Refused) { pending = {}; return; }
    if (m.op != Op::Grant || m.take != pending.message.take || !ValidState(m)) return;
    pending.message.op = Op::Abort;
    void* actor = pending.charger.Get();
    void* player = pending.player.Get();
    if (!actor || !player || net::NowMs() >= pending.until) return;
    float charge = -1.f;
    if (!m.take && (!pending.battery.Get() || pending.battery.Get() != BC::HeldAccumulator(player, charge) ||
                    charge != pending.message.charge[m.slot])) return;
    if (!BC::Apply(actor, Unpack(m))) return;
    replaying = true;
    const bool used = BC::UseSlot(actor, player, m.slot);
    replaying = false;
    BC::State after;
    if (used && BC::Read(actor, after) && (after.charge[m.slot] >= 0.f) != (m.take != 0))
        pending.message.op = Op::Commit;
}

void HandleIntent(const Message& m, int sender) {
    if (sender <= 0 || sender >= net::kMaxPeers || !session->IsSlotWorldReady(sender)) return;
    Lease& lease = leases[sender];
    const auto generation = session->peerGenerationForSlot(sender);
    if (lease.generation != generation) { lease = {}; lease.generation = generation; }
    const auto now = net::NowMs();
    if (m.op == Op::Commit || m.op == Op::Abort) {
        if (lease.until <= now || m.id != lease.grant.id || m.eid != lease.grant.eid || m.slot != lease.grant.slot) return;
        void* actor = lease.charger.Get();
        BC::State state;
        if (m.op == Op::Commit && Current(actor) && BC::Read(actor, state)) {
            state.charge[m.slot] = lease.grant.take ? -1.f : lease.grant.charge[m.slot];
            if (BC::Apply(actor, state)) {
                sent.erase(m.eid);
                nextSweep = 0;
                UE_LOGI("battery_charger: committed eid=%u slot=%u from peer %d", m.eid, m.slot, sender);
            }
        }
        lease.until = 0;
        return;
    }
    if (m.op != Op::Request || (lease.lastId && static_cast<int32_t>(m.id - lease.lastId) <= 0)) return;
    lease.lastId = m.id;
    Message reply = m;
    reply.op = Op::Refused;
    const auto target = element::IntentTarget::ForClientIntent(*session, static_cast<uint8_t>(sender), 200.f)
                            .Resolve(m.eid, element::ElementType::Prop);
    BC::State before;
    if (lease.until <= now && target && Current(target.actor) && !Reserved(target.actor, m.slot) &&
        BC::Read(target.actor, before) && ValidSlotCharge(before.charge[m.slot]) &&
        (before.charge[m.slot] >= 0.f) == (m.take != 0) && (m.take || ValidCharge(m.charge[m.slot]))) {
        reply.op = Op::Grant;
        Pack(reply, before);
        if (session->SendReliableToSlot(sender, kStateKind, &reply, sizeof(reply))) {
            lease.grant = m;
            lease.charger.Set(target.actor);
            lease.until = now + kLeaseMs;
        }
    } else {
        session->SendReliableToSlot(sender, kStateKind, &reply, sizeof(reply));
        if (target && Current(target.actor)) { sent.erase(m.eid); nextSweep = 0; }
    }
}

void Publish(void*, void* actor, int32_t) {
    BC::State current;
    if (!Current(actor) || !BC::Read(actor, current)) return;
    const auto eid = element::Registry::Get().EidForActor(actor);
    if (!eid || eid == element::kInvalidId) return;
    // At most one state per percent of charge. Occupancy, full charge and power edges are exact.
    for (float& charge : current.charge) {
        if (!ValidSlotCharge(charge)) return;
        charge = std::floor(charge);
    }
    auto it = sent.find(eid);
    if (it != sent.end()) {
        it->second.sweep = sweep;
        if (it->second.state.charge == current.charge && it->second.state.powered == current.powered) return;
    }
    Message m{static_cast<uint32_t>(eid), NextId(), {}, Op::State, 0, 0, 0};
    Pack(m, current);
    if (session->SendReliable(kStateKind, &m, sizeof(m))) sent[eid] = {current, sweep};
}

}  // namespace

void Tick(net::Session& s) {
    session = &s;
    CheckWorld();
    static const bool watchingUse = SG::WatchName(kPutIn, kTag, &BeforeUse, nullptr);
    static const bool watchingTick = SG::WatchName(kTick, kTag + 1, &BeforeCharge, nullptr);
    if (!watchingUse || !watchingTick || !s.connected()) return;
    SG::ResolvePendingNames();
    if (s.role() == net::Role::Client) {
        if (!pending.message.id) return;
        if (pending.message.op != Op::Request) {
            if (s.SendReliable(kIntentKind, &pending.message, sizeof(Message))) pending = {};
        } else if (net::NowMs() >= pending.until) pending = {};
        return;
    }
    const auto now = net::NowMs();
    if (now < nextSweep || !s.AnyWorldReadyPeer() || WI::CurrentWorldKind() != WI::WorldKind::Gameplay) return;
    nextSweep = now + 250;
    ++sweep;
    if (void* cls = OI::ClassByName(L"prop_batteryCharger_C")) OI::ForEachInstance(cls, &Publish, nullptr);
    std::erase_if(sent, [](const auto& entry) { return entry.second.sweep != sweep; });
}

void OnReliable(net::Session& s, const Message& m, int sender) {
    session = &s;
    CheckWorld();
    if (!m.eid || m.eid == element::kInvalidId || !m.id || m.slot >= BC::kSlots || m.take > 1) return;
    if (s.role() == net::Role::Host) HandleIntent(m, sender);
    else if (sender == 0) {
        if (m.op == Op::State && ValidState(m)) ApplyState(m);
        else HandleHostReply(m);
    }
}

void OnPeerWorldReady() { sent.clear(); nextSweep = 0; }
void Reset() { ClearWorld(); session = nullptr; }

}  // namespace coop::battery_charger_sync
