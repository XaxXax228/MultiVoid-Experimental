#include "coop/interactables/build_wall_repair.h"
#include "coop/interactables/build_wall_payment.h"
#include "coop/interactables/build_wall_requests.h"
#include "coop/interactables/build_wall_wire.h"
#include "coop/element/intent_authority.h"
#include "coop/items/inventory_wire.h"
#include "coop/items/player_inventory_sync.h"
#include "coop/net/intent_bucket.h"
#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/player/hand_item.h"
#include "coop/player/player_profile_store.h"
#include "coop/player/remote_player.h"
#include "coop/player/players_registry.h"
#include "coop/props/prop_key_index.h"
#include "coop/session/net_pump.h"
#include "coop/session/player_handshake.h"
#include "ue_wrap/actors/build_wall.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/hit_result.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"
#include <array>
#include <cmath>
#include <cstring>

namespace coop::build_wall_repair {
namespace {
namespace B = ue_wrap::build_wall;
namespace E = ue_wrap::engine;
namespace I = ue_wrap::inventory;
namespace R = ue_wrap::reflection;
namespace SG = ue_wrap::script_gate;
namespace W = ue_wrap::world_identity;
namespace wire = build_wall_sync::wire;
UE_FACT_FN(kFix, "build_wall_repair", L"prop_wallfixer_C", L"fixing", Declared);
UE_FACT_FN(kDrop, "build_wall_repair", L"mainPlayer_C", L"simulateDrop", Declared);
UE_FACT_FN(kPut, "build_wall_repair", L"propInventory_C", L"addObject", Declared);
UE_FACT_FN(kTake, "build_wall_repair", L"propInventory_C", L"takeObj", Declared);
UE_FACT_FN(kGet, "build_wall_repair", L"propInventory_C", L"getObj", Declared);
using payment::Phase;
struct Message {
    uint8_t op = kOperation;
    Phase phase = Phase::Ask;
    uint8_t reserved[2]{};
    uint32_t seq = 0;
    net::WireKey wall{}, tool{};
    int32_t before = 0;
    uint32_t profile = 0;
};
static_assert(sizeof(Message) <= net::kMaxReliablePayload);
struct Local {
    Message request{};
    bool paid = false;
    bool refund = false;
    uint64_t next = 0, deadline = 0;
};
struct Peer {
    net::IntentBucket budget;
    Message last{};
};
net::Session* session = nullptr;
Local local;
std::array<Peer, net::kMaxPeers> peers;
uint32_t world = 0, sequence = 0;
bool installed = false;

void Refresh() {
    if (world == W::Generation()) return;
    world = W::Generation();
    peers = {};
    local = {};
}
bool Guest() { return session && session->connected() && session->role() == net::Role::Client; }
bool Send(int slot, Message m, Phase phase) {
    m.phase = phase;
    const auto kind = slot ? net::ReliableKind::WallBuildState : net::ReliableKind::WallBuildRequest;
    return session->SendReliableToSlot(slot, kind, &m, sizeof(m));
}
bool Key(const std::wstring& key, net::WireKey& out) {
    net::WireKeyFromString(key, out);
    return key != L"None" && wire::Text(out) && net::StringFromWireKey(out) == key;
}
bool Same(const Message& a, const Message& b) {
    return a.seq && a.seq == b.seq && a.before == b.before &&
           net::StringFromWireKey(a.wall) == net::StringFromWireKey(b.wall) &&
           net::StringFromWireKey(a.tool) == net::StringFromWireKey(b.tool);
}
bool FlushHand(void* actor, const std::wstring& key, int32_t expected) {
    I::PlayerInventory snapshot;
    if (!B::SaveHeldFixer(actor) || !I::ReadAll(snapshot)) return false;
    const auto* charge = payment::Charge(snapshot, key, true);
    return charge && *charge == expected;
}
bool HeldCharge(const std::wstring& key, int32_t& actual) {
    bool cheat = false;
    auto* actor = hand_item::LocalHandActor();
    return actor && I::ReadHeldItemKey() == key && B::ReadFixer(actor, actual, cheat) && !cheat &&
           ue_wrap::prop::GetKeyString(actor) == key;
}
bool CorrectLocal(const Message& m) {
    const auto key = net::StringFromWireKey(m.tool);
    int32_t actual = 0;
    if (HeldCharge(key, actual)) {
        auto* actor = hand_item::LocalHandActor();
        return B::SetFixerCharge(actor, m.before-1, m.before) && FlushHand(actor, key, m.before);
    }
    return I::SetStoredFixerCharge(key, m.before-1, m.before);
}
void* ReachableWall(int slot, const Message& m) {
    const auto key = net::StringFromWireKey(m.wall);
    std::vector<void*> walls;
    B::List(walls);
    void* found = nullptr;
    for (auto* wall : walls) {
        if (ue_wrap::prop::GetActorSaveKeyString(wall) != key) continue;
        if (found) return nullptr;
        found = wall;
    }
    B::State state;
    if (!found || !B::Read(found, state) || state.stage == B::Stage::Unfinished ||
        !(state.health < state.maxHealth)) return nullptr;
    return build_wall_requests::WallInReach(*session, static_cast<uint8_t>(slot), found) ? found : nullptr;
}
bool OriginalBalance(int slot, const Message& m) {
    const auto& guid = player_handshake::GuidForSlot(slot);
    std::vector<uint8_t> bytes;
    player_profile::Profile p;
    if (!player_profile_store::Writable(guid) || player_profile_store::Get(guid, bytes) != player_profile_store::Found::Yes ||
        !inventory_wire::Deserialize(bytes, p)) return false;
    const auto key = net::StringFromWireKey(m.tool);
    auto* charge = payment::Charge(p.items, key, true);
    return charge && *charge == m.before;
}
bool CanOffer(int slot, const Message& m) {
    void* duplicate = nullptr;
    return hand_item::HeldClassIs(static_cast<uint8_t>(slot), L"prop_wallfixer_C") &&
           prop_key_index::Resolve(net::StringFromWireKey(m.tool), &duplicate) == prop_key_index::Read::Miss &&
           OriginalBalance(slot, m) && ReachableWall(slot, m);
}
SG::Verdict OnFix(const SG::Call& c) {
    if (!Guest() || hand_item::LocalHandActor() != c.object)
        return SG::Verdict::Run;
    auto* pawn = players::Registry::Get().Local();
    ue_wrap::hit_result::Hit hit{};
    B::Stage stage{};
    if (!pawn || !ue_wrap::hit_result::ReadField(pawn, L"hitResult", &hit) || !hit.blocking ||
        !B::TypeOf(hit.actor, stage) || stage == B::Stage::Unfinished) return SG::Verdict::Run;
    Refresh();
    int32_t concrete = 0;
    bool cheat = false;
    if (!B::ReadFixer(c.object, concrete, cheat)) return SG::Verdict::Cancel;
    if (cheat || concrete < 1) return SG::Verdict::Run;
    B::State state;
    if (B::Read(hit.actor, state) && state.health >= state.maxHealth) return SG::Verdict::Run;
    if (!net_pump::IsInAnnouncedWorld(c.object) || local.request.seq || !installed ||
        !SG::NameWatchLive(kDrop, 0x57525052) || !SG::NameWatchLive(kPut, 0x57525052) ||
        !SG::NameWatchLive(kTake, 0x57525052) || !SG::NameWatchLive(kGet, 0x57525052)) return SG::Verdict::Cancel;
    const auto key = I::ReadHeldItemKey();
    Message m;
    if (!Key(key, m.tool) || !Key(ue_wrap::prop::GetActorSaveKeyString(hit.actor), m.wall) ||
        !FlushHand(c.object, key, concrete) || !player_inventory_sync::SendProfileNow(session)) return SG::Verdict::Cancel;
    if (++sequence == 0) ++sequence;
    m.seq = sequence;
    m.before = concrete;
    if (Send(0, m, Phase::Ask)) {
        local.request = m;
        local.next = net::NowMs() + 1500;
        local.deadline = net::NowMs() + 10000;
    }
    return SG::Verdict::Cancel;
}
SG::Verdict OnDrop(const SG::Call& c) {
    if (Guest() && local.paid && players::Registry::Get().IsLocal(c.object) &&
        I::ReadHeldItemKey() == net::StringFromWireKey(local.request.tool)) return SG::Verdict::Cancel;
    return SG::Verdict::Run;
}
SG::Verdict RefuseInventory(const SG::Call& c) {
    static R::ParamOffset result(L"return");
    if (auto* output = SG::OutParamPtr(c, result.Of(c.function))) *output = 0;
    return SG::Verdict::Cancel;
}
SG::Verdict OnPut(const SG::Call& c) {
    if (!Guest() || !local.paid || !c.locals) return SG::Verdict::Run;
    static R::ParamOffset source(L"actor");
    const int32_t offset = source.Of(c.function);
    void* actor = nullptr;
    if (offset >= 0) std::memcpy(&actor, c.locals+offset, sizeof(actor));
    if (actor && actor == hand_item::LocalHandActor() && I::ReadHeldItemKey() == net::StringFromWireKey(local.request.tool))
        return RefuseInventory(c);
    return SG::Verdict::Run;
}
SG::Verdict OnTake(const SG::Call& c) {
    if (!Guest() || !local.paid || !c.locals) return SG::Verdict::Run;
    static R::ParamOffset which(L"index");
    const int32_t offset = which.Of(c.function);
    int32_t index = -1;
    if (offset >= 0) std::memcpy(&index, c.locals+offset, sizeof(index));
    return I::IsPersonalRecord(c.object, index, net::StringFromWireKey(local.request.tool))
        ? RefuseInventory(c) : SG::Verdict::Run;
}
bool IdentifyPayment(uint32_t profile, void* context) {
    auto message = *static_cast<const Message*>(context);
    message.profile = profile;
    return Send(0, message, Phase::Pay);
}
bool SendPayment() {
    return player_inventory_sync::SendProfileNow(session, &IdentifyPayment, &local.request);
}
void Client(const Message& m) {
    if (!Same(local.request, m)) return;
    if (m.phase == Phase::Offer && !local.paid && !local.refund) {
        const auto key = net::StringFromWireKey(m.tool);
        int32_t concrete = 0;
        auto* hand = hand_item::LocalHandActor();
        if (!HeldCharge(key, concrete) || concrete != m.before ||
            !B::SetFixerCharge(hand, concrete, concrete-1)) {
            Send(0, m, Phase::Abort);
            local = {};
            return;
        }
        local.paid = true;
        if (!FlushHand(hand, key, concrete-1)) {
            if (CorrectLocal(m)) {
                Send(0, m, Phase::Abort);
                local = {};
            }
            return;
        }
        // Queue the complete paid personal profile in this callback, before the next player action.
        SendPayment();
    } else if (m.phase == Phase::Accepted || m.phase == Phase::Refused || m.phase == Phase::Refund) {
        if (m.phase != Phase::Accepted && local.paid) {
            local.refund = true;
            if (!CorrectLocal(m)) return;
            local.paid = false;
            player_inventory_sync::SendProfileNow(session);
        }
        Send(0, m, Phase::Receipt);
        local = {};
    }
}
} // namespace
void Install(net::Session* s) {
    if (session != s) { Reset(); session = s; }
    if (!installed) installed = SG::WatchName(kFix, 0x57525052, &OnFix, nullptr) &&
                                SG::WatchName(kDrop, 0x57525052, &OnDrop, nullptr) &&
                                SG::WatchName(kPut, 0x57525052, &OnPut, nullptr) &&
                                SG::WatchName(kTake, 0x57525052, &OnTake, nullptr) &&
                                SG::WatchName(kGet, 0x57525052, &OnTake, nullptr);
}
bool HoldingPayment() { return Guest() && local.paid; }
void Tick() {
    Refresh();
    if (!Guest() || !local.request.seq || net::NowMs() < local.next) return;
    local.next = net::NowMs()+1500;
    if (local.refund && CorrectLocal(local.request)) {
        local.paid = false;
        player_inventory_sync::SendProfileNow(session);
        Send(0, local.request, Phase::Receipt);
        local = {};
        return;
    }
    if (net::NowMs() >= local.deadline) {
        Send(0, local.request, Phase::Abort);
        if (!local.paid) local = {};
        return;
    }
    if (local.paid && !local.refund) SendPayment();
    Send(0, local.request, Phase::Ask);
}
void Reset() {
    session = nullptr;
    local = {};
    peers = {};
    world = W::Generation();
}
void ResetSlot(int slot) {
    if (slot > 0 && slot < net::kMaxPeers) peers[slot] = {};
}
void OnMessage(const void* data, size_t bytes, int sender) {
    if (!session || !session->connected() || !data || bytes != sizeof(Message) ||
        W::CurrentWorldKind() != W::WorldKind::Gameplay) return;
    Refresh();
    Message m{};
    std::memcpy(&m, data, bytes);
    if (m.op != kOperation || !m.seq || m.reserved[0] || m.reserved[1] ||
        !wire::Text(m.wall) || !wire::Text(m.tool) || m.before < 1) return;
    if (Guest()) {
        if (sender == 0) Client(m);
        return;
    }
    if (sender <= 0 || sender >= net::kMaxPeers || !session->IsSlotWorldReady(sender)) return;
    auto& p = peers[sender];
    if (Same(p.last, m)) {
        if (m.phase == Phase::Ask && p.last.phase != Phase::Pay) Send(sender, p.last, p.last.phase);
        if (m.phase == Phase::Pay && m.profile && (p.last.phase == Phase::Offer || p.last.phase == Phase::Pay)) {
            if (p.last.phase == Phase::Offer && !OriginalBalance(sender, m)) {
                p.last.phase = Phase::Refused;
                Send(sender, p.last, p.last.phase);
                return;
            }
            p.last.phase = Phase::Pay;
            p.last.profile = m.profile;
        }
        if (m.phase == Phase::Abort) {
            if (p.last.phase == Phase::Offer) p.last.phase = Phase::Refused;
            if (p.last.phase == Phase::Pay) p.last.phase = Phase::Refused;
            Send(sender, p.last, p.last.phase);
        }
        if (m.phase == Phase::Receipt && (p.last.phase == Phase::Accepted || p.last.phase == Phase::Refused ||
            p.last.phase == Phase::Refund)) p.last.phase = Phase::Receipt;
        return;
    }
    if (m.phase != Phase::Ask || (p.last.seq && !wire::Newer(m.seq, p.last.seq)) ||
        (p.last.phase == Phase::Offer || p.last.phase == Phase::Pay) ||
        !p.budget.Take({3.f, 2.f}, net::NowMs())) return;
    p.last = m;
    p.last.phase = CanOffer(sender, m) ? Phase::Offer : Phase::Refused;
    Send(sender, p.last, p.last.phase);
}
bool OnProfile(uint8_t slot, uint32_t sequence, player_profile::Profile& profile) {
    if (!session || session->role() != net::Role::Host || !slot || slot >= net::kMaxPeers) return false;
    Refresh();
    auto& m = peers[slot].last;
    if (!m.seq || m.phase == Phase::Receipt) return false;
    const auto key = net::StringFromWireKey(m.tool);
    auto* charge = payment::Charge(profile.items, key, false);
    if (!charge) return false;
    const auto phaseBefore = m.phase;
    bool modified = payment::Settle(m.phase, m.profile, sequence, m.before, *charge, [&] {
        bool repaired = false;
        auto* wall = session->IsSlotWorldReady(slot) && player_profile_store::Writable(player_handshake::GuidForSlot(slot))
            ? ReachableWall(slot, m) : nullptr;
        return wall && B::Repair(wall, repaired) && repaired;
    });
    if (m.phase != phaseBefore) {
        Send(slot, m, m.phase);
        UE_LOGI("build_wall: slot=%u '%ls' tool '%ls' concrete %d -> %d, repair %s",
                slot, net::StringFromWireKey(m.wall).c_str(), key.c_str(), m.before, *charge,
                m.phase == Phase::Accepted ? "committed" : "refused");
    }
    return modified;
}
}
