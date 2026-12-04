#include "coop/world/ambient_witness.h"
#include "ambient_witness_parts.h"
#include "coop/net/session.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>

namespace coop::ambient_witness {
namespace {
namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
namespace W = ue_wrap::world_identity;
namespace O = ue_wrap::object_index;
using Clock = std::chrono::steady_clock;
constexpr uint32_t kWitness = 0x57544E53; // WTNS: an extended host-authored EventCue
constexpr size_t kSlots = 32;
struct Message {
    net::EventCuePayload cue;
    uint32_t slot, identity, origin;
    Part kind;
    ue_wrap::FRotator rotation;
    ue_wrap::FVector scale;
    float soundAge;
};
static_assert(sizeof(Message) == 64 && sizeof(Message) <= net::kMaxReliablePayload);

struct Surface {
    const wchar_t* name;
    const wchar_t* package;
    R::InstanceOffset member;
    Part kind;
    ue_wrap::CachedObjRef cls;
};
Surface surfaces[] = {
    {L"NewBlueprint4_C", L"/Game/objects/misc/NewBlueprint4", R::InstanceOffset(L"StaticMesh"), Part::Back},
    {L"NewBlueprint4_C", L"/Game/objects/misc/NewBlueprint4", R::InstanceOffset(L"StaticMesh1"), Part::Skull},
    {L"screamingCorpse_C", L"/Game/objects/misc/screamingCorpse", R::InstanceOffset(L"StaticMesh"), Part::Corpse},
    {L"NewBlueprint7_C", L"/Game/objects/NewBlueprint7", R::InstanceOffset(L"ProceduralMesh"), Part::WindShape},
    {L"NewBlueprint5_C", L"/Game/objects/NewBlueprint5", R::InstanceOffset(L"ProceduralMesh"), Part::VoidShape},
    {L"NewBlueprint4_C", L"/Game/objects/misc/NewBlueprint4", R::InstanceOffset(L"Audio"), Part::Sobbing},
    {L"NewBlueprint7_C", L"/Game/objects/NewBlueprint7", R::InstanceOffset(L"Audio"), Part::WindSound},
    {L"screamingCorpse_C", L"/Game/objects/misc/screamingCorpse", R::InstanceOffset(L"Audio"), Part::CorpseSound},
};
struct Source {
    ue_wrap::CachedObjRef component;
    uint32_t identity{};
    Part kind{};
    Pose current{}, sent{};
    bool seen{}, delivered{};
    Clock::time_point since{}, refresh{};
};
struct Remote {
    ue_wrap::CachedObjRef actor;
    uint32_t revision{}, identity{};
    Part kind{};
    Pose pose{};
    float age{};
    Clock::time_point received{}, retry{};
};
std::array<Source, kSlots> sources;
struct Issued {
    uint32_t inputRevision{}, inputIdentity{};
    Message state{};
    Clock::time_point updated{}, refresh{};
    bool pending{};
};
using RemoteSet = std::array<Remote, kSlots>;
std::array<RemoteSet, net::kMaxPeers> remotes;
std::array<std::array<Issued,kSlots>, net::kMaxPeers> issued;
net::Session* session = nullptr;
uint32_t world = 0, sequence = 0;
size_t classCursor = 0;
Clock::time_point sampleAfter{};

uint32_t Next() { if (!++sequence) ++sequence; return sequence; }
void CheckWorld() {
    (void)W::CurrentWorld();
    if (world == W::Generation()) return;
    world = W::Generation();
    sources = {}; remotes = {}; issued = {};
    classCursor = 0;
    sampleAfter = {};
}
void Identify(void* cls) {
    for (auto& surface : surfaces) {
        if (!R::NameEquals(R::NameOf(cls), surface.name)) continue;
        void* package = R::OuterOf(cls);
        if (package && R::NameEquals(R::NameOf(package), surface.package)) surface.cls.Set(cls);
    }
}
void Observe(void* ctx, void* actor, int32_t) {
    if (W::WorldOf(actor) != W::CurrentWorld()) return;
    auto& surface = *static_cast<Surface*>(ctx);
    const int offset = surface.member.Of(actor);
    if (offset < 0) return;
    void* component = *reinterpret_cast<void**>(static_cast<uint8_t*>(actor) + offset);
    Pose pose;
    if (!component || !R::IsLive(component) || !Sample(actor, component, surface.kind, pose)) return;
    Source* empty = nullptr;
    for (auto& item : sources) {
        if (item.identity && item.kind == surface.kind && item.component.Get() == component) {
            item.current = pose; item.seen = true; return;
        }
        if (!item.identity && !empty) empty = &item;
    }
    if (!empty) return; // strictly bounded; retry after a disappearing component frees its slot
    empty->component.Set(component);
    empty->identity = Next();
    empty->kind = surface.kind;
    empty->since = Clock::now();
    empty->current = pose;
    empty->seen = true;
}
bool Send(size_t index, bool gone) {
    const auto& item = sources[index];
    const auto& p = item.current;
    const float age = !gone && IsSound(item.kind) ? std::chrono::duration<float>(Clock::now()-item.since).count() : 0.f;
    Message msg{{kWitness, p.location.X, p.location.Y, p.location.Z, Next()},
                static_cast<uint32_t>(index), item.identity, 0, gone ? Part::Gone : item.kind, p.rotation, p.scale, age};
    const auto kind = session->role() == net::Role::Client
        ? net::ReliableKind::AmbientWitnessRequest : net::ReliableKind::EventCue;
    return session->SendReliable(kind, &msg, sizeof(msg));
}
void Apply(Remote& item, Clock::time_point now) {
    if (item.kind == Part::Gone || item.actor.Get() || now < item.retry) return;
    const float age = item.age + std::chrono::duration<float>(now-item.received).count();
    item.actor.Set(CreateWitness(item.kind, item.pose, age));
    item.retry = now + std::chrono::seconds(1);
}
void Drop(Remote& item) {
    if (void* actor = item.actor.Get()) E::DestroyActor(actor);
    item.actor.Reset();
}
bool Decode(const void* bytes, size_t length, Message& m) {
    if (length != sizeof(m)) return false;
    std::memcpy(&m,bytes,sizeof(m));
    if (m.cue.cueId != kWitness || !m.cue.occurrence || !m.identity || m.slot >= kSlots || m.kind > Part::CorpseSound)
        return false;
    for (float v : {m.cue.x,m.cue.y,m.cue.z})
        if (!std::isfinite(v) || std::fabs(v) > net::kMaxCoord) return false;
    for (float v : {m.rotation.Pitch,m.rotation.Yaw,m.rotation.Roll,m.scale.X,m.scale.Y,m.scale.Z})
        if (!std::isfinite(v) || std::fabs(v) > 10000.f) return false;
    return std::isfinite(m.soundAge) && m.soundAge >= 0.f && m.soundAge <= 86400.f;
}
void Receive(const Message& m) {
    auto& r = remotes[m.origin][m.slot];
    if (r.revision && int32_t(m.cue.occurrence-r.revision) <= 0) return;
    if (r.identity != m.identity || r.kind != m.kind) { Drop(r); r.retry = {}; }
    r.revision = m.cue.occurrence; r.identity = m.identity; r.kind = m.kind;
    r.pose = {{m.cue.x,m.cue.y,m.cue.z},m.rotation,m.scale};
    r.age = m.soundAge; r.received = Clock::now();
    if (void* actor = r.actor.Get()) MoveWitness(actor,r.pose);
    else Apply(r,r.received);
}
// Only the host forwards private world surfaces. A peer supplies no paths or verbs. Coalesce
// repeated reports before the game touches components, with at most two of a kind per peer.
void FlushRequests(Clock::time_point now) {
    for (int origin=1; origin<net::kMaxPeers; ++origin) {
        for (auto& entry : issued[origin]) {
            if (entry.state.kind != Part::Gone && now-entry.updated > std::chrono::seconds(8)) {
                entry.state.kind = Part::Gone;
                entry.pending = true;
            }
            if (!entry.pending && (entry.state.kind == Part::Gone || now < entry.refresh)) continue;
            Message m = entry.state;
            m.cue.occurrence = Next();
            if (IsSound(m.kind)) m.soundAge += std::chrono::duration<float>(now-entry.updated).count();
            Receive(m);
            if (!session->AnyWorldReadyPeer(origin) ||
                session->SendReliable(net::ReliableKind::EventCue,&m,sizeof(m),origin)) {
                entry.pending = false;
                entry.refresh = now + std::chrono::seconds(2);
            }
        }
    }
}

}

void Tick(net::Session* s) {
    session = s;
    if (!s || !s->running() || !ue_wrap::game_thread::IsGameThread()) return;
    CheckWorld();
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay) return;
    const auto now = Clock::now();
    if (now < sampleAfter) return;
    sampleAfter = now + std::chrono::milliseconds(80);
    const bool host = s->role() == net::Role::Host;
    const bool connected = host ? s->AnyWorldReadyPeer() : s->connected();
    if (host && connected) FlushRequests(now);
    for (auto& origin : remotes) {
        for (auto& item : origin) {
            if (item.kind == Part::Gone) continue;
            if (now - item.received > std::chrono::seconds(10)) { Drop(item); item.kind = Part::Gone; }
            else Apply(item,now);
        }
    }
    // Inspect newly named classes once. A package-qualified match also works when two loaded
    // Blueprints share a short class name. The per-frame budget bounds first-join work.
    const size_t limit = (std::min)(O::ClassLogSize(), classCursor + 384);
    while (classCursor < limit) {
        if (void* cls = O::ClassLogAt(classCursor++,nullptr)) Identify(cls);
    }
    for (auto& item : sources) item.seen = false;
    for (auto& surface : surfaces) {
        if (void* cls = surface.cls.Get()) O::ForEachInstance(cls, &Observe, &surface);
    }
    for (size_t i = 0; i < sources.size(); ++i) {
        auto& item = sources[i];
        if (!item.identity) continue;
        if (!item.seen) {
            if (!connected || Send(i, true)) item = {};
        } else if (connected && (!item.delivered || now >= item.refresh || std::memcmp(&item.sent, &item.current, sizeof(Pose)))) {
            if (Send(i, false)) {
                item.sent = item.current;
                item.delivered = true;
                item.refresh = now + std::chrono::seconds(2);
            }
        }
    }
}
void OnJoin(int peer) {
    if (!session || session->role() != net::Role::Host || !ue_wrap::game_thread::IsGameThread()) return;
    CheckWorld();
    // Re-read visibility and audio activity from this world before publishing the join snapshot.
    // A component can remain alive after its sound or mesh section has ended.
    sampleAfter = {};
    for (auto& item : sources) item.refresh = {};
    const auto now = Clock::now();
    for (int origin=1; origin<net::kMaxPeers; ++origin) {
        if (origin == peer) continue;
        for (const auto& entry : issued[origin]) {
            if (entry.state.kind == Part::Gone || now-entry.updated > std::chrono::seconds(8)) continue;
            Message m = entry.state;
            m.cue.occurrence = Next();
            if (IsSound(m.kind)) m.soundAge += std::chrono::duration<float>(now-entry.updated).count();
            session->SendReliableToSlot(peer,net::ReliableKind::EventCue,&m,sizeof(m));
        }
    }
}
bool Take(const net::EventCuePayload& cue, const void* bytes, size_t length) {
    if (cue.cueId != kWitness) return false;
    if (!session || session->role() != net::Role::Client || !ue_wrap::game_thread::IsGameThread()) return true;
    CheckWorld();
    Message m{};
    if (W::CurrentWorldKind() == W::WorldKind::Gameplay && Decode(bytes,length,m) && m.origin < net::kMaxPeers)
        Receive(m);
    return true;
}
void OnRequest(int sender, const void* bytes, size_t length) {
    if (!session || session->role() != net::Role::Host || sender <= 0 || sender >= net::kMaxPeers ||
        !session->IsSlotWorldReady(sender) || !ue_wrap::game_thread::IsGameThread()) return;
    CheckWorld();
    Message m{};
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay || !Decode(bytes,length,m) || m.origin != 0) return;
    auto& group = issued[sender];
    auto& entry = group[m.slot];
    if (entry.inputRevision && int32_t(m.cue.occurrence - entry.inputRevision) <= 0) return;
    if (m.kind != Part::Gone && entry.state.kind != m.kind) {
        unsigned count = 0;
        for (const auto& other : group) count += other.state.kind == m.kind;
        if (count >= 2) return;
    }
    if (m.kind == Part::Gone && entry.inputIdentity != m.identity) return;
    const bool newSurface = entry.inputRevision == 0 || entry.inputIdentity != m.identity ||
                            (m.kind != Part::Gone && entry.state.kind != m.kind);
    entry.inputIdentity = m.identity;
    entry.inputRevision = m.cue.occurrence;
    // A restarted game can reuse the same component ID as a previous occupant of this slot.
    m.identity = newSurface ? Next() : entry.state.identity;
    m.origin = static_cast<uint32_t>(sender);
    entry.state = m;
    entry.pending = true;
    entry.updated = Clock::now();
}
void OnDepart(int slot) {
    if (!session || session->role() != net::Role::Host || slot <= 0 || slot >= net::kMaxPeers) return;
    for (auto& item : issued[slot]) {
        item.inputRevision = 0;
        if (item.state.kind == Part::Gone) continue;
        item.state.kind = Part::Gone;
        item.pending = true;
    }
}
void Reset() {
    if (ue_wrap::game_thread::IsGameThread()) {
        CheckWorld();
        for (auto& origin : remotes) for (auto& item : origin) Drop(item);
    }
    sources = {}; remotes = {}; issued = {}; session = nullptr;
    sampleAfter = {};
    classCursor = 0;
}
}
