// The native insert consumes the disc, and the native eject spawns it. Run both on the host.
// A private hand is placed through the ordinary world-prop path after the host reserves the slot.
#include "coop/interactables/floppy_slot_actions.h"
#include "coop/interactables/floppy_slot_sync.h"
#include "coop/interactables/laptop_media_wire.h"

#include "coop/element/intent_authority.h"
#include "coop/player/hand_item.h"
#include "coop/player/players_registry.h"
#include "coop/props/prop_element_tracker.h"
#include "coop/props/prop_key_index.h"
#include "coop/props/remote_prop.h"
#include "ue_wrap/actors/floppy_disc.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/engine_mainplayer.h"
#include "ue_wrap/facts/function_row.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <set>

namespace coop::floppy_slot_actions {
namespace {
namespace FS = ue_wrap::floppy_slot;
namespace SG = ue_wrap::script_gate;
namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
namespace W = laptop_media_wire;
namespace sync = floppy_slot_sync;
using Clock = std::chrono::steady_clock;

UE_FACT_FN(kLaptopInsert, "floppy_slot_actions", L"laptop_C", L"insertFloppy", Declared);
UE_FACT_FN(kLaptopEject, "floppy_slot_actions", L"laptop_C", L"ejectFloppy", Declared);
UE_FACT_FN(kBoxInsert, "floppy_slot_actions", L"serverBox_C", L"insertFloppy", Declared);
UE_FACT_FN(kBoxEject, "floppy_slot_actions", L"serverBox_C", L"ejectFloppy", Declared);
constexpr int kInsert = 0x4644494e;
constexpr int kEject = 0x4644454a;
constexpr float kReach = 320.f;
constexpr auto kLease = std::chrono::seconds(15);
constexpr size_t kMaxKey = 128;

struct Action {
    Op op = Op::Cancel;
    Kind kind = Kind::Laptop;
    uint8_t index = 0;
    uint32_t seq = 0;
    uint32_t generation = 0;
    uint64_t expected = 0;
    uint32_t eid = element::kInvalidId;
    std::wstring key;
};

struct Reservation {
    Action action;
    uint8_t client = 0;
    Clock::time_point until;
    // A placed item may arrive before its confirmation. Record the authenticated birth's actual actor.
    std::map<std::wstring, ue_wrap::CachedObjRef> births;
    std::wstring reservedKey;  // persists even if a placed actor receives a different key
};

net::Session* g_session = nullptr;
uint32_t g_seq = 0;
bool g_watched = false;
std::array<uint32_t, net::kMaxPeers> g_last{};
std::map<std::pair<Kind,uint8_t>, Reservation> g_holds;
std::set<std::pair<Kind, uint8_t>> g_ejecting;
Reservation g_hand;
ue_wrap::CachedObjRef g_pledged;
void* g_replayingDevice = nullptr;
Clock::time_point g_nextRetry{};
Clock::time_point g_nextHandSend{};

bool Send(net::Session& s, uint8_t to, const Action& a) {
    std::vector<uint8_t> b{static_cast<uint8_t>(a.op),static_cast<uint8_t>(a.kind),a.index};
    W::PutU32(b,a.seq);
    W::PutU32(b,a.generation);
    W::PutU64(b,a.expected);
    W::PutU32(b,a.eid);
    W::PutStr(b,a.key);
    return sync::SendAction(s,to,b);
}

bool Decode(const std::vector<uint8_t>& b, Action& a) {
    if (b.size() > 1024) return false;
    W::Reader r{b.data(),b.size()};
    a.op = static_cast<Op>(r.U8());
    a.kind = static_cast<Kind>(r.U8());
    a.index = r.U8();
    a.seq = r.U32();
    a.generation = r.U32();
    a.expected = r.U64();
    a.eid = r.U32();
    a.key = r.Str();
    return r.ok && r.off == r.n && a.seq && a.key.size() <= kMaxKey &&
           a.kind <= Kind::ServerBox && a.op >= Op::InsertWorld && a.op <= Op::Cancel;
}

uint32_t Eid(void* actor) {
    const auto mirror = remote_prop::ResolveMirrorEidByActor(actor, true);
    return mirror == element::kInvalidId ? prop_element_tracker::GetPropElementIdForActor(actor) : mirror;
}

bool Observe(const Action& a, void* device, uint64_t& digest) {
    return FS::ReadDigest(a.kind,device,digest,FS::DigestScope::Occupancy);
}

bool Matches(const Action& a, void* device) {
    uint64_t digest = 0;
    return device && Observe(a,device,digest) && digest == a.expected &&
           a.generation == sync::Generation(a.kind, a.index);
}

bool HandHolds(void* disc) {
    E::MainPlayerGrabState hand{};
    return disc && E::ReadMainPlayerGrabState(players::Registry::Get().Local(),hand) && hand.holdingActor == disc;
}

// Both native ejectors clear floppyObjectData only after spawning and loading the released disc.
bool SlotAllows(const Action& a, void* device, bool insert) {
    FS::Scalars state;
    if (!device || !FS::EnsureResolved(a.kind) || !FS::ReadScalars(a.kind, device, state)) return false;
    if (insert != (state.floppyType < 0)) return false;
    const auto address = std::make_pair(a.kind, a.index);
    if (insert && g_ejecting.count(address)) {
        if (FS::HasEjectRecord(a.kind, device)) return false;
        g_ejecting.erase(address);
    }
    return true;
}

SG::Verdict Before(const SG::Call& c) {
    auto* s = g_session;
    if (!s || !s->connected() || g_replayingDevice == c.object) return SG::Verdict::Run;
    Action a;
    if (!sync::AddressOf(c.object,a.kind,a.index)) return SG::Verdict::Run;
    if (s->role() == net::Role::Host) {
        const bool available = !g_holds.count({a.kind, a.index}) && SlotAllows(a, c.object, c.tag == kInsert);
        return available ? SG::Verdict::Run : SG::Verdict::Cancel;
    }
    if (!sync::HaveCanonical(a.kind) || !Observe(a,c.object,a.expected)) return SG::Verdict::Cancel;
    a.generation = sync::Generation(a.kind, a.index);
    a.seq = ++g_seq;
    if (!a.seq) a.seq = ++g_seq;
    if (c.tag == kInsert) {
        const int offset = c.locals ? R::FindParamOffset(c.function,L"floppy") : -1;
        void* disc = offset < 0 ? nullptr : *reinterpret_cast<void**>(c.locals + offset);
        if (!disc || !R::IsLive(disc) || !ue_wrap::floppy_disc::IsDiscClass(R::ClassOf(disc)))
            return SG::Verdict::Cancel;
        a.key = ue_wrap::prop::GetKeyString(disc);
        if (a.key.empty() || a.key.size() > kMaxKey) return SG::Verdict::Cancel;
        if (HandHolds(disc)) {
            if (g_hand.action.seq) return SG::Verdict::Cancel;
            a.op = Op::ReserveHand;
            if (Send(*s,0,a)) {
                g_hand = {a,0,Clock::now()+kLease};
                g_pledged.Set(disc);
            }
            return SG::Verdict::Cancel;
        }
        a.op = Op::InsertWorld;
        a.eid = Eid(disc);
    } else {
        a.op = Op::Eject;
    }
    if (Send(*s, 0, a)) {
        UE_LOGI("floppy_slot_action: guest requested op=%u device=%u/%u seq=%u eid=%u key='%ls'",
                static_cast<unsigned>(a.op), static_cast<unsigned>(a.kind), a.index, a.seq, a.eid, a.key.c_str());
    }
    return SG::Verdict::Cancel;
}

void After(const SG::Call& c) {
    auto* s = g_session;
    if (!s || !s->connected() || s->role() != net::Role::Host) return;
    Action a;
    if (!sync::AddressOf(c.object, a.kind, a.index)) return;
    if (c.tag == kEject) g_ejecting.emplace(a.kind, a.index);
    if (c.object != g_replayingDevice) sync::PublishDevice(*s, a.kind, a.index, c.object);
}

bool WithinReach(net::Session& s, uint8_t slot, void* actor) {
    return actor && static_cast<bool>(element::IntentTarget::ForClientIntent(s,slot,kReach).Authorize(actor));
}

void* Source(net::Session& s, uint8_t slot, const Action& a, void* placed) {
    void* disc = placed;
    if (a.op == Op::InsertWorld) {
        if (a.eid != element::kInvalidId) disc = remote_prop::ResolveLiveActorByEid(a.eid);
        else {
            disc = prop_key_index::Find(a.key);
            if (disc && prop_key_index::AnotherHolder(a.key, disc) != prop_key_index::Read::Miss) return nullptr;
        }
    }
    if (!disc || !R::IsLive(disc) || ue_wrap::prop::GetKeyString(disc) != a.key) return nullptr;
    if (!disc || !ue_wrap::floppy_disc::IsDiscClass(R::ClassOf(disc)) || hand_item::IsHandAxisActor(disc))
        return nullptr;
    if (a.kind == Kind::ServerBox && ue_wrap::floppy_disc::IsZipClass(R::ClassOf(disc))) return nullptr;
    const auto eid = Eid(disc);
    if (eid == element::kInvalidId || (a.eid != element::kInvalidId && a.eid != eid)) return nullptr;
    E::MainPlayerGrabState local{};
    if (E::ReadMainPlayerGrabState(players::Registry::Get().Local(),local) &&
        (disc == local.holdingActor || disc == local.grabbingActor)) return nullptr;
    if (remote_prop::DrivingSlotOf(disc,slot) >= 0 || !WithinReach(s,slot,disc)) return nullptr;
    return disc;
}

bool Execute(net::Session& s, uint8_t sender, const Action& a, void* device, void* placed = nullptr) {
    if (!Matches(a,device) || !WithinReach(s,sender,device)) return false;
    const bool insert = a.op != Op::Eject;
    if (!SlotAllows(a, device, insert)) return false;
    void* disc = insert ? Source(s,sender,a,placed) : nullptr;
    if (insert && !disc) return false;
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(device), insert ? L"insertFloppy" : L"ejectFloppy");
    ue_wrap::ParamFrame frame(fn);
    if (!fn || !frame.valid() || (insert && !frame.Set<void*>(L"floppy",disc))) return false;
    g_replayingDevice = device;
    const bool ran = ue_wrap::Call(device,frame);
    g_replayingDevice = nullptr;
    if (ran) {
        sync::PublishDevice(s, a.kind, a.index, device);
        UE_LOGI("floppy_slot_action: host dispatched op=%u client=%u device=%u/%u seq=%u key='%ls'",
                static_cast<unsigned>(a.op), sender, static_cast<unsigned>(a.kind), a.index, a.seq, a.key.c_str());
    }
    return ran;
}

void SendHandResult(net::Session& s) {
    if (Send(s, 0, g_hand.action)) g_hand = {};
    else g_nextHandSend = Clock::now() + std::chrono::milliseconds(100);
}

void PlaceGranted(net::Session& s, const Action& grant) {
    if (g_hand.action.op != Op::ReserveHand) return;
    if (g_hand.action.seq != grant.seq || g_hand.action.kind != grant.kind || g_hand.action.index != grant.index) return;
    void* disc = g_pledged.Get();
    void* player = players::Registry::Get().Local();
    Action answer = grant;
    answer.op = Op::Cancel;
    if (Clock::now() < g_hand.until && HandHolds(disc) &&
        ue_wrap::prop::GetKeyString(disc) == grant.key && Matches(grant,sync::FindDevice(grant.kind,grant.index))) {
        void* before = E::ReadMainPlayerDroppedItem(player);
        void* fn = R::FindDispatchFunctionCached(R::ClassOf(player),L"simulateDrop");
        ue_wrap::ParamFrame frame(fn);
        if (fn && frame.valid() && frame.Set<bool>(L"dontWakeup",false) &&
            frame.Set<bool>(L"place",true) && frame.Set<bool>(L"dontCollect",true) && ue_wrap::Call(player,frame)) {
            void* placed = E::ReadMainPlayerDroppedItem(player);
            if (placed && placed != before && R::IsLive(placed) && ue_wrap::floppy_disc::IsDiscClass(R::ClassOf(placed))) {
                answer.key = ue_wrap::prop::GetKeyString(placed);
                if (!answer.key.empty() && answer.key.size() <= kMaxKey) answer.op = Op::PlacedHand;
            }
        }
    }
    g_hand.action = std::move(answer);
    g_pledged.Set(nullptr);
    SendHandResult(s);
}

void Reply(net::Session& s, uint8_t sender, Action a, Op op) {
    a.op = op;
    Send(s,sender,a);
}

} // namespace

void Receive(net::Session& s, uint8_t sender, const std::vector<uint8_t>& packet) {
    Action a;
    if (!Decode(packet,a)) return;
    if (s.role() == net::Role::Client) {
        if (sender != 0) return;
        if (a.op == Op::GrantHand) PlaceGranted(s,a);
        if (a.op == Op::Cancel && g_hand.action.seq == a.seq) {g_hand = {}; g_pledged.Set(nullptr);}
        return;
    }
    if (!sender || sender >= net::kMaxPeers || !s.IsSlotWorldReady(sender)) return;
    const auto address = std::make_pair(a.kind,a.index);
    auto hold = g_holds.find(address);
    if (a.op == Op::PlacedHand || a.op == Op::Cancel) {
        if (hold == g_holds.end() || hold->second.client != sender || hold->second.action.seq != a.seq) return;
        if (a.op == Op::Cancel || a.key.empty()) g_holds.erase(hold);
        else {
            // The normal placement intent may still be binding its host actor.
            hold->second.action.op = Op::PlacedHand;
            hold->second.action.key = a.key;
        }
        return;
    }
    if (a.op == Op::GrantHand || static_cast<int32_t>(a.seq - g_last[sender]) <= 0) return;
    g_last[sender] = a.seq;
    void* device = sync::FindDevice(a.kind,a.index);
    if (!device) return;
    if (a.op == Op::ReserveHand) {
        const bool alreadyReserved = std::any_of(g_holds.begin(), g_holds.end(), [&](const auto& entry) {
            const auto& pending = entry.second;
            return pending.client == sender || pending.reservedKey == a.key || pending.action.key == a.key;
        });
        // The native drop author refuses an existing world key. Refuse before consuming the
        // private source, including while the key index is unable to give a definite answer.
        void* holder = nullptr;
        const bool available = !alreadyReserved && hold == g_holds.end() && !a.key.empty() && a.key != L"None" &&
                               Matches(a, device) && WithinReach(s, sender, device) && SlotAllows(a, device, true) &&
                               prop_key_index::Resolve(a.key, &holder) == prop_key_index::Read::Miss;
        if (available) g_holds.emplace(address, Reservation{a, sender, Clock::now() + kLease, {}, a.key});
        Reply(s,sender,a,available ? Op::GrantHand : Op::Cancel);
    } else if (hold == g_holds.end()) {
        if (!Execute(s, sender, a, device)) {
            UE_LOGI("floppy_slot_action: host refused stale, occupied or unavailable op=%u client=%u device=%u/%u seq=%u key='%ls'",
                    static_cast<unsigned>(a.op), sender, static_cast<unsigned>(a.kind), a.index, a.seq, a.key.c_str());
        }
    }
}

void Tick(net::Session& s) {
    g_session = &s;
    if (!g_watched) {
        g_watched = SG::WatchName(kLaptopInsert,kInsert,Before,After) &&
                    SG::WatchName(kLaptopEject,kEject,Before,After) &&
                    SG::WatchName(kBoxInsert,kInsert,Before,After) &&
                    SG::WatchName(kBoxEject,kEject,Before,After);
    }
    const auto now = Clock::now();
    if (g_hand.action.seq && now >= g_hand.until) {g_hand = {}; g_pledged.Set(nullptr);}
    if (g_hand.action.seq && g_hand.action.op != Op::ReserveHand && now >= g_nextHandSend) SendHandResult(s);
    if (g_holds.empty() || now < g_nextRetry) return;
    g_nextRetry = now + std::chrono::milliseconds(100);
    for (auto it = g_holds.begin(); it != g_holds.end();) {
        auto& pending = it->second;
        bool done = now >= pending.until;
        if (!done && pending.action.op == Op::PlacedHand) {
            auto birth = pending.births.find(pending.action.key);
            if (birth != pending.births.end()) {
                void* device = sync::FindDevice(pending.action.kind, pending.action.index);
                done = Execute(s, pending.client, pending.action, device, birth->second.Get());
            }
        }
        if (done) it = g_holds.erase(it);
        else ++it;
    }
}

void OnDiscPlaced(uint8_t slot, const std::wstring& key, void* actor) {
    if (!actor || key.empty()) return;
    for (auto& [address, hold] : g_holds) {
        if (hold.client != slot || Clock::now() >= hold.until) continue;
        if (hold.action.op == Op::PlacedHand && hold.action.key != key) return;
        if (hold.births.size() < 4) hold.births[key].Set(actor);
        return;
    }
}

void OnPeerGone(uint8_t slot) {
    if (slot < g_last.size()) g_last[slot] = 0;
    std::erase_if(g_holds,[slot](const auto& entry){return entry.second.client == slot;});
}

void Reset() {
    g_session = nullptr;
    g_last = {};
    g_holds.clear();
    g_ejecting.clear();
    g_hand = {};
    g_pledged.Set(nullptr);
    g_seq = 0;
    g_replayingDevice = nullptr;
    g_nextRetry = {};
    g_nextHandSend = {};
}

} // namespace coop::floppy_slot_actions

