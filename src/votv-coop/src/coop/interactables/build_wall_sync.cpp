// The native cold-join save includes constructed walls. Live walls derive from actor_save_C and
// bypass the ordinary prop spawn lane. Carry their native state from the host across that gap.
#include "coop/interactables/build_wall_sync.h"
#include "coop/interactables/build_wall_wire.h"
#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/session/net_pump.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"
#include <array>
#include <deque>
#include <map>
#include <set>

namespace coop::build_wall_sync {
namespace {
namespace BW = ue_wrap::build_wall;
namespace W = ue_wrap::world_identity;
namespace SG = ue_wrap::script_gate;
using Ref = ue_wrap::CachedObjRef;
using Frame = wire::Frame;
using Kind = wire::Kind;
constexpr int kTag = 0x57414c4c;
UE_FACT_FN(kProgress, "build_wall", L"customWall_unfinished_C", L"upd", Declared);
UE_FACT_FN(kHealth, "build_wall", L"customWall_C", L"setHealthCracks", Declared);
UE_FACT_FN(kDamage, "build_wall", L"customWall_C", L"damage", Declared);
UE_FACT_FN(kFinish, "build_wall", L"customWall_unfinished_C", L"buildWall", Declared);
UE_FACT_FN(kDry, "build_wall", L"customWall_wetConcrete_C", L"ReceiveTick", Declared);
UE_FACT_FN(kDebris, "build_wall", L"customWall_C", L"ReceiveDestroyed", Declared);

struct Outbox {
    bool active = false;
    bool begin = true, end = true;
    uint32_t batch = 0;
    std::deque<std::wstring> order;
    std::map<std::wstring, Frame> pending;
    void Put(const std::wstring& key, const Frame& frame) {
        if (!pending.count(key)) order.push_back(key);
        pending[key] = frame;
    }
};
struct Source {
    Ref actor;
    Frame frame{};
    uint64_t nextCheck = 0;
};
struct Target {
    Frame frame{};
    Ref actor;
    uint32_t applied = 0;
};

net::Session* g_session = nullptr;
bool g_installed = false, g_accept = false, g_complete = false;
uint32_t g_world = 0, g_revision = 0, g_batch = 0;
uint64_t g_nextTick = 0, g_pruneAt = 0;
std::array<Outbox, net::kMaxPeers> g_slots;
std::map<std::wstring, Source> g_host;
std::map<std::wstring, Target> g_client;
std::set<void*> g_dirty;
void Clear() {
    g_slots = {};
    g_host.clear();
    g_client.clear();
    g_dirty.clear();
    g_nextTick = g_pruneAt = 0;
    g_batch = 0;
    g_accept = g_complete = false;
    g_world = W::Generation();
}
uint32_t Counter() {
    if (++g_revision == 0) ++g_revision;
    return g_revision;
}
SG::Verdict MirrorOnly(const SG::Call& c) {
    if (!g_session || !g_session->connected() || g_session->role() != net::Role::Client ||
        W::CurrentWorldKind() != W::WorldKind::Gameplay || !W::CurrentWorld() ||
        W::WorldOf(c.object) != W::CurrentWorld()) return SG::Verdict::Run;
    return SG::Verdict::Cancel;
}
void Mark(const SG::Call& c) {
    if (!g_session || !g_session->connected()) return;
    if (g_session->role() == net::Role::Host) {
        g_dirty.insert(c.object);
    } else if (g_accept && W::WorldOf(c.object) == W::CurrentWorld()) {
        auto it = g_client.find(ue_wrap::prop::GetActorSaveKeyString(c.object));
        if (it != g_client.end() && it->second.actor.Is(c.object)) it->second.applied = 0;
    }
}
void Publish(const std::wstring& key, const Frame& f) {
    for (auto& slot : g_slots) if (slot.active) slot.Put(key, f);
}
bool Capture(uint64_t now, const std::vector<void*>& walls) {
    std::set<std::wstring> seen;
    bool complete = true;
    for (auto* actor : walls) {
        auto key = ue_wrap::prop::GetActorSaveKeyString(actor);
        if (key.empty() || key == L"None" || !seen.insert(key).second) {
            complete = false;
            continue;
        }
        auto& source = g_host[key];
        if (!source.actor.Is(actor)) {
            source.actor.Set(actor);
            source.nextCheck = 0;
        }
        if (source.frame.revision && source.nextCheck > now && !g_dirty.count(actor)) continue;
        BW::State state;
        Frame f{};
        if (!BW::Read(actor, state) || !wire::Encode(state, f)) {
            complete = false;
            source.nextCheck = 0;
            continue;
        }
        // Native upd and setHealthCracks mark their actor immediately. Curing is driven by time.
        source.nextCheck = now + (state.stage == BW::Stage::WetConcrete ? 1000 : 15000);
        f.revision = source.frame.revision;
        if (f.revision && std::memcmp(&source.frame, &f, sizeof(f)) == 0) continue;
        f.revision = Counter();
        source.frame = f;
        Publish(key, f);
    }
    for (auto it = g_host.begin(); it != g_host.end();) {
        if (seen.count(it->first)) { ++it; continue; }
        if (it->second.frame.revision) {
            Frame gone{};
            gone.kind = Kind::Gone;
            gone.key = it->second.frame.key;
            gone.revision = Counter();
            Publish(it->first, gone);
        }
        it = g_host.erase(it);
    }
    g_dirty.clear();
    return complete;
}
bool Send(int slot, const Frame& f) {
    return g_session->SendReliableToSlot(slot, net::ReliableKind::WallBuildState, &f, sizeof(f));
}
bool Marker(int slot, Kind kind, uint32_t batch) {
    Frame f{};
    f.kind = kind;
    f.revision = batch;
    return Send(slot, f);
}
void HostTick(uint64_t now, const std::vector<void*>& walls) {
    bool complete = Capture(now, walls);
    for (int i = 1; i < net::kMaxPeers; ++i) {
        auto& s = g_slots[i];
        if (!g_session->IsSlotWorldReady(i)) {
            if (s.active) s = {};
            continue;
        }
        if (!s.active) {
            s.active = true;
            s.batch = Counter();
            for (const auto& pair : g_host)
                if (pair.second.frame.revision) s.Put(pair.first, pair.second.frame);
        }
        if (s.begin) {
            if (!Marker(i, Kind::Begin, s.batch)) continue;
            s.begin = false;
        }
        unsigned budget = 32;
        while (budget-- && !s.order.empty()) {
            auto it = s.pending.find(s.order.front());
            if (!Send(i, it->second)) break;
            s.pending.erase(it);
            s.order.pop_front();
        }
        if (complete && s.end && s.order.empty() && Marker(i, Kind::End, s.batch)) s.end = false;
    }
}
void Destroy(void* actor) {
    if (net_pump::IsInAnnouncedWorld(actor)) ue_wrap::engine::DestroyActor(actor);
}
void ClientTick(uint64_t now, const std::vector<void*>& walls) {
    if (!g_accept || !net_pump::HasAnnouncedWorldReady()) return;
    std::map<std::wstring, std::vector<void*>> existing;
    for (void* actor : walls) {
        auto key = ue_wrap::prop::GetActorSaveKeyString(actor);
        if (!key.empty() && key != L"None") existing[key].push_back(actor);
    }
    if (g_complete && g_pruneAt && g_pruneAt <= now) {
        // The entire host ledger was delivered after this world's save snapshot. A wall removed
        // during the join can still be present on disk but absent from that ledger.
        for (const auto& pair : existing)
            if (!g_client.count(pair.first)) for (auto* actor : pair.second) Destroy(actor);
        g_pruneAt = 0;
    }
    for (auto& pair : g_client) {
        auto& t = pair.second;
        auto found = existing.find(pair.first);
        void* actor = t.actor.Get();
        if (actor && ue_wrap::prop::GetActorSaveKeyString(actor) != pair.first) actor = nullptr;
        if (t.frame.kind == Kind::Gone) {
            if (found != existing.end()) for (auto* a : found->second) Destroy(a);
            else if (actor) Destroy(actor);
            t.actor = {};
            t.applied = t.frame.revision;
            continue;
        }
        // Prefer the already-live save actor over making a second object with the same native key.
        if (found != existing.end()) {
            for (auto* a : found->second) {
                BW::Stage stage;
                if (!BW::TypeOf(a, stage) || stage != t.frame.stage) {
                    if (actor == a) actor = nullptr;
                    Destroy(a);
                } else if (!actor) actor = a;
                else if (a != actor) Destroy(a);
            }
        }
        if (actor && t.actor.Is(actor) && t.applied == t.frame.revision) continue;
        const auto state = wire::Decode(t.frame);
        if (actor) {
            if (!BW::Apply(actor, state)) continue;
        } else {
            actor = BW::Spawn(state);
            if (!actor) continue;
        }
        t.actor.Set(actor);
        t.applied = t.frame.revision;
    }
}
}  // namespace

void Install(net::Session* session) {
    if (g_session != session) { Clear(); g_session = session; }
    if (!g_installed)
        g_installed = SG::WatchName(kProgress, kTag, nullptr, &Mark) &&
                      SG::WatchName(kHealth, kTag, nullptr, &Mark) &&
                      SG::WatchName(kDamage, kTag, nullptr, &Mark) &&
                      SG::WatchName(kFinish, kTag, &MirrorOnly, nullptr) &&
                      SG::WatchName(kDry, kTag, &MirrorOnly, nullptr) &&
                      SG::WatchName(kDebris, kTag, &MirrorOnly, nullptr);
}
void Reset() { Clear(); g_session = nullptr; }
void Reseed(int slot) {
    if (slot > 0 && slot < net::kMaxPeers) g_slots[slot] = {};
}
void Tick() {
    if (!g_session || !g_session->connected()) return;
    if (g_world != W::Generation()) Clear();
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay) return;
    const auto now = net::NowMs();
    if (now < g_nextTick || !ue_wrap::object_index::IsSeeded() || ue_wrap::object_index::Backlog()) return;
    g_nextTick = now + 250;
    if (g_session->role() == net::Role::Client && (!g_accept || !net_pump::HasAnnouncedWorldReady())) return;
    std::vector<void*> walls;
    BW::List(walls);
    if (g_session->role() == net::Role::Host) HostTick(now, walls);
    else ClientTick(now, walls);
}
void OnMessage(const void* data, size_t bytes, int sender) {
    if (!g_session || g_session->role() != net::Role::Client || sender != 0 || !data || bytes != sizeof(Frame)) return;
    if (g_world != W::Generation()) Clear();
    Frame f{};
    std::memcpy(&f, data, sizeof(f));
    if (!wire::Valid(f)) return;
    if (f.kind == Kind::Begin) {
        if (g_batch && !wire::Newer(f.revision, g_batch)) return;
        g_batch = f.revision;
        g_accept = true;
        g_complete = false;
        g_pruneAt = 0;
        g_client.clear();
        return;
    }
    if (!g_accept) return;
    if (f.kind == Kind::End) {
        if (f.revision == g_batch && !g_complete) {
            g_complete = true;
            g_pruneAt = net::NowMs() + 2000;
        }
        return;
    }
    auto& t = g_client[net::StringFromWireKey(f.key)];
    if (!t.frame.revision || wire::Newer(f.revision, t.frame.revision)) t.frame = f;
}
}  // namespace coop::build_wall_sync
