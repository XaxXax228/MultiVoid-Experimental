#include "coop/interactables/graffiti_sync.h"
#include "coop/net/session.h"
#include "coop/save/save_transfer.h"
#include "coop/session/net_pump.h"
#include "coop/world/event_active_sync.h"
#include "ue_wrap/actors/grime_spill.h"
#include "ue_wrap/actors/inventory.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/devices/grime.h"
#include "ue_wrap/engine/engine_pawn.h"
#include "ue_wrap/engine/engine.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <vector>

namespace coop::graffiti_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace W = ue_wrap::world_identity;
namespace SG = ue_wrap::script_gate;
namespace GS = ue_wrap::grime_spill;
namespace G = ue_wrap::grime;
namespace E = ue_wrap::engine;
namespace OI = ue_wrap::object_index;
using Ref = ue_wrap::CachedObjRef;
using Clock = std::chrono::steady_clock;
constexpr const wchar_t *kClass = L"grime_arirGraffiti_C";
constexpr char kWireKey[] = "arirGraffiti";
constexpr unsigned kLimit = 4096;
enum Op : uint32_t { Begin = 1, Live, End, Stroke, Debit, SavedDebit };

// Private extension of GrimeState. Other grime continues to use the unextended 40-byte prefix.
// State packets are accepted only from the host. A stroke names a real host actor and carries
// the native sponge strength. Destruction, the reputation formula and save writes run on the host.
struct Wire {
    net::KeyedScalarPayload prefix{};
    uint32_t op = 0, serial = 0;
    uint64_t id = 0;
    uint32_t count = 0, type = 0;
    ue_wrap::FVector position{}, scale{};
    ue_wrap::FRotator rotation{}, decalRotation{};
};
static_assert(sizeof(Wire) <= net::kMaxReliablePayload);
constexpr float kEps = 0.0001f;
UE_FACT_FN(kRowGraffitiDestroyed, "graffiti_sync", L"grime_arirGraffiti_C", L"ReceiveDestroyed", Declared);
UE_FACT_FN(kRowGraffitiClean, "graffiti_sync", L"grime_C", L"clean", Declared);
bool g_watch = false;
net::Session *g_session = nullptr;
uint32_t g_world = 0, g_snapshotSeq = 0, g_clientSeq = 0, g_incoming = 0, g_lastSeed = 0, g_expected = 0;
uint64_t g_nextId = 0; // never reuse an id within this host process, even across worlds
bool g_dirty = true, g_haveSeed = false;
Clock::time_point g_tick{}, g_keyframe{};

struct Copy {
    Wire state{};
    Ref actor;
};
std::map<uint64_t, Copy> g_host, g_client;
std::map<uint64_t, Wire> g_receiving;
struct DebitRecord {
    uint64_t occurrence;
    float delta;
};
std::vector<DebitRecord> g_history;
std::set<uint64_t> g_debits;
std::map<uint64_t, float> g_owed;
struct Pending {
    Ref actor;
    float amount;
};
std::vector<Pending> g_strokes;
void *g_cleanActor = nullptr; // only while this host actor's native clean body is on the stack
struct Peer {
    uint32_t connection = 0, serial = 0;
};
std::array<Peer, net::kMaxPeers> g_peers{};
bool Host() { return g_session && g_session->running() && g_session->role() == net::Role::Host; }
bool Client() { return g_session && g_session->connected() && g_session->role() == net::Role::Client; }
bool Newer(uint32_t a, uint32_t b) { return a && (!b || int32_t(a - b) > 0); }
uint32_t Next(uint32_t &n) {
    if (!++n) ++n;
    return n;
}

void Clear() {
    g_host.clear();
    g_client.clear();
    g_receiving.clear();
    g_history.clear();
    g_debits.clear();
    g_owed.clear();
    g_strokes.clear();
    g_peers = {};
    g_cleanActor = nullptr;
    g_incoming = g_lastSeed = g_expected = g_clientSeq = 0;
    g_dirty = true;
    g_haveSeed = false;
    g_tick = g_keyframe = {};
}
bool World() {
    void *world = W::CurrentWorld();
    if (g_world != W::Generation()) {
        g_world = W::Generation();
        Clear();
    }
    return world && W::CurrentWorldKind() == W::WorldKind::Gameplay;
}
bool Current(void *a) {
    return a && W::CurrentWorld() && W::WorldOf(a) == W::CurrentWorld() &&
           !R::NameStartsWith(R::NameOf(a), L"Default__");
}
float *Rep() {
    void *slot = ue_wrap::inventory::ResolveSaveSlot();
    static R::InstanceOffset field(L"arirReputation");
    const int off = slot ? field.Of(slot) : -1;
    return off < 0 ? nullptr : reinterpret_cast<float *>(static_cast<uint8_t *>(slot) + off);
}
Wire Packet(Op op) {
    Wire p{};
    p.prefix.key.len = sizeof(kWireKey) - 1;
    std::memcpy(p.prefix.key.data, kWireKey, sizeof(kWireKey) - 1);
    p.op = op;
    return p;
}
bool Send(int slot, const Wire &p) {
    return slot < 0 ? g_session->SendReliable(net::ReliableKind::GrimeState, &p, sizeof(p))
                    : g_session->SendReliableToSlot(slot, net::ReliableKind::GrimeState, &p, sizeof(p));
}
GS::Spill Spill(const Wire &p) {
    GS::Spill s{};
    s.className = kClass;
    s.type = p.type;
    s.process = p.prefix.value;
    s.location = p.position;
    s.rotation = p.rotation;
    s.scale = p.scale;
    s.decalRotation = p.decalRotation;
    return s;
}
bool Read(void *actor, Wire &p) {
    GS::Spill s{};
    if (!GS::ReadSpill(actor, s) || s.type < 0 || s.type > 6 || !std::isfinite(s.process) || s.process < 0)
        return false;
    p.type = s.type;
    p.prefix.value = s.process;
    p.position = s.location;
    p.rotation = s.rotation;
    p.scale = s.scale;
    p.decalRotation = s.decalRotation;
    return true;
}
template <class Predicate> auto FindCopy(std::map<uint64_t, Copy> &copies, Predicate matches) {
    return std::find_if(copies.begin(), copies.end(), [&](auto &entry) { return matches(entry.second); });
}
uint64_t HostBind(void *actor) {
    auto it = FindCopy(g_host, [&](const Copy &c) { return c.actor.Is(actor); });
    if (it != g_host.end()) return it->first;
    Wire p = Packet(Live);
    if (g_host.size() >= kLimit || !Read(actor, p)) return 0;
    p.id = ++g_nextId;
    auto &c = g_host[p.id];
    c.state = p;
    c.actor.Set(actor);
    g_dirty = true;
    return p.id;
}
// Snapshot application is deliberately separate from the index walk: the index prohibits
// spawning or destroying actors in its callback. Cached handles validate slots across that gap.
std::vector<Ref> Actors() {
    std::vector<Ref> result;
    if (void *cls = OI::ClassByName(kClass))
        OI::ForEachInstance(
            cls,
            [](void *ctx, void *actor, int32_t idx) {
                if ((R::SlotFlags(idx) & (R::slot_flags::Dying | R::slot_flags::NotYetReadable)) || !Current(actor))
                    return;
                auto &list = *static_cast<std::vector<Ref> *>(ctx);
                list.emplace_back();
                list.back().Set(actor);
            },
            &result);
    return result;
}
void ObserveHost() {
    for (auto &a : Actors())
        if (void *actor = a.Get()) HostBind(actor);
    for (auto it = g_host.begin(); it != g_host.end();) {
        void *actor = it->second.actor.Get();
        if (!actor) {
            it = g_host.erase(it);
            g_dirty = true;
            continue;
        }
        float value = 0;
        if (G::ReadProcess(actor, value) && value >= 0 && std::isfinite(value) &&
            value != it->second.state.prefix.value) {
            it->second.state.prefix.value = value;
            g_dirty = true;
        }
        ++it;
    }
}
bool SendRoster(int slot) {
    Wire fence = Packet(Begin);
    fence.count = uint32_t(g_host.size());
    fence.serial = Next(g_snapshotSeq);
    if (!Send(slot, fence)) return false;
    for (auto &[id, c] : g_host) {
        Wire p = c.state;
        p.serial = fence.serial;
        if (!Send(slot, p)) return false;
    }
    fence.op = End;
    return Send(slot, fence);
}
bool Near(const Wire &a, const Wire &b) {
    const auto angle = [](float x, float y) { return std::fabs(std::remainder(x - y, 360.f)) < 0.5f; };
    return a.type == b.type && std::fabs(a.position.X - b.position.X) < 0.1f &&
           std::fabs(a.position.Y - b.position.Y) < 0.1f && std::fabs(a.position.Z - b.position.Z) < 0.1f &&
           std::fabs(a.scale.X - b.scale.X) < 0.01f && std::fabs(a.scale.Y - b.scale.Y) < 0.01f &&
           std::fabs(a.scale.Z - b.scale.Z) < 0.01f && angle(a.rotation.Pitch, b.rotation.Pitch) &&
           angle(a.rotation.Yaw, b.rotation.Yaw) && angle(a.rotation.Roll, b.rotation.Roll);
}
void ApplyClient() {
    if (!g_haveSeed || !coop::net_pump::IsWorldSettled() || OI::Backlog()) return;
    GS::EnsureResolved(); // SpawnSpill needs its grime class; the unrelated projectile may be absent.
    auto actors = Actors();
    // Claim at most one saved actor per host ID. Equal-position twins may be visually
    // indistinguishable; prefer the one with the closest saved dirt and then keep its binding.
    for (auto &[id, c] : g_client) {
        if (c.actor.Get()) continue;
        void *best = nullptr;
        float distance = INFINITY;
        for (auto &ref : actors) {
            void *a = ref.Get();
            if (!a) continue;
            if (FindCopy(g_client, [&](const Copy &used) { return used.actor.Is(a); }) != g_client.end()) continue;
            Wire probe{};
            if (!Read(a, probe) || !Near(c.state, probe)) continue;
            const float d = std::fabs(c.state.prefix.value - probe.prefix.value);
            if (d < distance) {
                best = a;
                distance = d;
            }
        }
        if (!best) best = GS::SpawnSpill(Spill(c.state));
        if (best) {
            c.actor.Set(best);
            static R::InstanceOffset componentOffset(L"Decal");
            const int off = componentOffset.Of(best);
            if (off >= 0) {
                void *comp = *reinterpret_cast<void **>(static_cast<uint8_t *>(best) + off);
                if (comp && R::IsLive(comp)) E::SetComponentWorldRotation(comp, c.state.decalRotation);
            }
        }
    }
    for (auto &[id, c] : g_client)
        if (void *actor = c.actor.Get()) {
            float at = 0;
            if (G::ReadProcess(actor, at) && std::fabs(at - c.state.prefix.value) > kEps)
                G::WriteProcessAndApply(actor, c.state.prefix.value);
        }
    // Ends of absent saved duplicates never execute the native reputation hook on a client.
    for (auto &a : actors)
        if (void *actor = a.Get())
            if (FindCopy(g_client, [&](const Copy &c) { return c.actor.Is(actor); }) == g_client.end())
                E::DestroyActor(actor);
    for (auto it = g_strokes.begin(); it != g_strokes.end();) {
        void *a = it->actor.Get();
        if (!a) {
            it = g_strokes.erase(it);
            continue;
        }
        auto copy = FindCopy(g_client, [&](const Copy &c) { return c.actor.Is(a); });
        if (copy == g_client.end()) {
            ++it;
            continue;
        }
        Wire req = Packet(Stroke);
        req.id = copy->first;
        req.serial = Next(g_clientSeq);
        req.prefix.value = it->amount;
        if (!Send(-1, req)) break;
        it = g_strokes.erase(it);
    }
}
void Pay() {
    float *rep = Rep();
    if (!rep || !std::isfinite(*rep)) return;
    for (const auto &[event, delta] : g_owed) {
        *rep = std::clamp(*rep + delta, -100.0f, 100.0f);
        g_debits.insert(event);
    }
    g_owed.clear();
}
SG::Verdict DestroyPre(const SG::Call &call) {
    if (Client()) return SG::Verdict::Cancel;
    if (Host() && call.object != g_cleanActor) return SG::Verdict::Cancel;
    return SG::Verdict::Run;
}
float g_beforeRep = 0;
bool g_haveBefore = false;
void DestroyPost(const SG::Call &call) {
    if (!Host() || !g_haveBefore || g_cleanActor != call.object) return;
    g_haveBefore = false;
    float *rep = Rep();
    if (!rep || !std::isfinite(*rep) || *rep == g_beforeRep) return;
    const float delta = *rep - g_beforeRep;
    if (delta >= 0 || delta < -200) return;
    // Reuse the same clock that SaveTransfer records immediately before serialising
    // saveSlot. A joiner can replay only those debits absent from its incoming save.
    const uint64_t stamp = coop::event_active_sync::CommittedFire("arirGraffitiClean");
    g_history.push_back({stamp, delta});
    Wire p = Packet(Debit);
    p.id = stamp;
    p.prefix.value = delta;
    if (g_session->AnyWorldReadyPeer()) Send(-1, p);
    g_dirty = true;
    UE_LOGI("graffiti: native clean applied reputation %.4f -> %.4f occurrence=%llu", g_beforeRep, *rep,
            (unsigned long long)stamp);
}
bool Finite(const Wire &p) {
    for (float f : {p.position.X, p.position.Y, p.position.Z, p.scale.X, p.scale.Y, p.scale.Z, p.rotation.Pitch,
                    p.rotation.Yaw, p.rotation.Roll, p.decalRotation.Pitch, p.decalRotation.Yaw,
                    p.decalRotation.Roll, p.prefix.value})
        if (!std::isfinite(f)) return false;
    return true;
}
} // namespace

bool IsGraffiti(void *a) { return a && R::NameEquals(R::NameOf(R::ClassOf(a)), kClass); }
void Reset() {
    g_session = nullptr;
    Clear();
}
void Install(net::Session *s) {
    g_session = s;
    if (!g_watch) g_watch = SG::WatchName(kRowGraffitiDestroyed, 0x47524652, &DestroyPre, &DestroyPost);
}
SG::Verdict CleanPre(const SG::Call &call) {
    if (!World() || !Current(call.object)) return SG::Verdict::Run;
    if (Host()) {
        HostBind(call.object);
        g_cleanActor = call.object;
        float *rep = Rep();
        g_haveBefore = rep && std::isfinite(*rep);
        if (g_haveBefore) g_beforeRep = *rep;
    } else if (Client()) {
        const int off = R::FindParamOffset(call.function, L"Sub");
        if (off >= 0 && call.locals) {
            const float amount = *reinterpret_cast<float *>(call.locals + off);
            if (std::isfinite(amount) && amount > 0 && amount <= 100000) {
                auto it = std::find_if(g_strokes.begin(), g_strokes.end(),
                                       [&](const Pending &s) { return s.actor.Is(call.object); });
                if (it != g_strokes.end())
                    it->amount = std::min(100000.0f, it->amount + amount);
                else if (g_strokes.size() < kLimit) {
                    Pending p{};
                    p.actor.Set(call.object);
                    p.amount = amount;
                    g_strokes.push_back(p);
                }
                g_tick = {};
                const int roff = R::FindParamOffset(call.function, L"return");
                if (roff >= 0)
                    if (auto *out = SG::OutParamPtr(call, roff)) *out = 1;
            }
        }
        return SG::Verdict::Cancel;
    }
    return SG::Verdict::Run;
}
void CleanPost(const SG::Call &call) {
    if (call.object == g_cleanActor) {
        g_cleanActor = nullptr;
        g_haveBefore = false;
        g_dirty = true;
        g_tick = {};
    }
}
void Tick() {
    if (!g_session || (!Host() && !Client()) || !World()) return;
    const auto now = Clock::now();
    if (now < g_tick) return;
    g_tick = now + std::chrono::milliseconds(500);
    if (Host()) {
        if (!g_session->AnyWorldReadyPeer()) return;
        ObserveHost();
        if (OI::Backlog()) return;
        if ((g_dirty || now >= g_keyframe) && SendRoster(-1)) {
            g_dirty = false;
            g_keyframe = now + std::chrono::seconds(12);
        }
    } else {
        ApplyClient();
        if (!g_owed.empty() && coop::net_pump::IsWorldSettled()) Pay();
    }
}
void Join(int slot) {
    if (!Host() || !World()) return;
    OI::DrainAll(); // The transferred world can contain an actor whose creation was just enqueued.
    ObserveHost();
    if (!OI::Backlog()) SendRoster(slot);
    for (const auto &rec : g_history) {
        Wire p = Packet(SavedDebit);
        p.id = rec.occurrence;
        p.prefix.value = rec.delta;
        Send(slot, p);
    }
    g_dirty = true;
}
bool ClientHasType(int type) {
    return Client() && std::any_of(g_client.begin(), g_client.end(), [&](auto &entry) {
               return int(entry.second.state.type) == type && entry.second.actor.Get();
           });
}
bool Receive(const void *bytes, size_t n, int sender) {
    if (n != sizeof(Wire)) return false;
    Wire p{};
    std::memcpy(&p, bytes, n);
    if (p.prefix.key.len != sizeof(kWireKey) - 1 || std::memcmp(p.prefix.key.data, kWireKey, sizeof(kWireKey) - 1))
        return false;
    if (!World() || !Finite(p)) return true;
    if (p.op == Stroke) {
        if (!Host() || sender <= 0 || sender >= net::kMaxPeers || !g_session->IsSlotWorldReady(sender) || !p.id ||
            !p.serial || p.prefix.value <= 0 || p.prefix.value > 100000)
            return true;
        auto &peer = g_peers[sender];
        const auto generation = g_session->peerGenerationForSlot(sender);
        if (peer.connection != generation) peer = {generation, 0};
        if (!Newer(p.serial, peer.serial)) return true;
        peer.serial = p.serial;
        auto it = g_host.find(p.id);
        if (it == g_host.end()) return true;
        void *actor = it->second.actor.Get();
        if (!actor || !Current(actor)) return true;
        void *fn = ue_wrap::facts::Resolve(kRowGraffitiClean).Fn();
        if (!fn) return true;
        ue_wrap::ParamFrame frame(fn);
        const uint8_t quiet = 1;
        if (frame.valid() && frame.Set(L"Sub", p.prefix.value) && frame.Set(L"noSound", quiet))
            ue_wrap::Call(actor, frame);
        return true;
    }
    if (!Client() || sender != 0) return true;
    if (p.op == Debit || p.op == SavedDebit) {
        const auto boundary = coop::save_transfer::ReceivedEventBoundary();
        if (!p.id || p.prefix.value >= 0 || p.prefix.value < -200 || (boundary && p.id < boundary) ||
            (!boundary && p.op == SavedDebit) || g_debits.count(p.id))
            return true;
        g_owed.emplace(p.id, p.prefix.value);
        if (coop::net_pump::IsWorldSettled()) Pay();
        return true;
    }
    if (p.op == Begin && Newer(p.serial, g_lastSeed) && (!g_incoming || !Newer(g_incoming, p.serial)) &&
        p.count <= kLimit) {
        g_receiving.clear();
        g_incoming = p.serial;
        g_expected = p.count;
    } else if (g_incoming && p.serial == g_incoming) {
        if (p.op == Live && p.id && p.type <= 6 && p.prefix.value >= 0 && g_receiving.size() < kLimit) {
            g_receiving.insert_or_assign(p.id, p);
        } else if (p.op == End && p.count == g_expected && g_receiving.size() == g_expected) {
            // Keep each live binding for as long as the host keeps that ID. A later birth at the same location
            // therefore cannot inherit any earlier stroke, tombstone or debit.
            for (auto it = g_client.begin(); it != g_client.end();) {
                if (g_receiving.count(it->first)) {
                    ++it;
                    continue;
                }
                if (void *actor = it->second.actor.Get(); actor && Current(actor)) E::DestroyActor(actor);
                it = g_client.erase(it);
            }
            for (const auto &[id, row] : g_receiving)
                g_client[id].state = row;
            g_incoming = 0;
            g_lastSeed = p.serial;
            g_haveSeed = true;
            g_receiving.clear();
            g_tick = {};
        }
    }
    return true;
}
} // namespace coop::graffiti_sync
