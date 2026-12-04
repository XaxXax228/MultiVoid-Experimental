// Physical open containers weld ordinary props. Both machines sampling their own overlaps selected
// different children. The host publishes the native membership and the pose relative to the bowl.
#include "coop/interactables/open_container_sync.h"
#include "coop/interactables/open_container_wire.h"
#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/props/prop_key_index.h"
#include "coop/session/net_pump.h"
#include "ue_wrap/actors/open_container.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"

#include <array>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace coop::open_container_sync {
namespace {
namespace OC = ue_wrap::open_container;
namespace W = ue_wrap::world_identity;
namespace S = ue_wrap::script_gate;
namespace OI = ue_wrap::object_index;
UE_FACT_FN(kScan, "open_container", L"prop_openContainer_C", L"doStuff", Declared);
UE_FACT_FN(kGlue, "open_container", L"prop_openContainer_C", L"glueInside", Declared);
UE_FACT_FN(kWake, "open_container", L"prop_openContainer_C", L"propAwoken", Declared);
UE_FACT_FN(kChanged, "open_container", L"prop_openContainer_C", L"checkPickup", Declared);
constexpr int kTag = 0x4F434E54;
struct Cursor {
    uint32_t revision = 0;
    uint16_t offset = 0;
    bool complete = false;
};
struct Published {
    ue_wrap::CachedObjRef actor;
    bool dirty = true, released = false;
    struct Release {
        std::vector<net::WireKey> children;
        OC::Motion motion{};
    };
    std::vector<Release> releasing;
    net::WireKey key{};
    uint32_t revision = 0;
    std::vector<wire::Member> members;
    std::array<Cursor,net::kMaxPeers> cursors{};
};
struct Received {
    wire::Assembly assembly;
    ue_wrap::CachedObjRef appliedTo;
    uint32_t applied = 0;
    uint64_t nextValidation = 0;
    uint32_t waitAfter = 0;
    std::vector<ue_wrap::CachedObjRef> children;
    std::unordered_set<std::wstring> desiredKeys;
};
net::Session* g_session = nullptr;
uint32_t g_world = 0, g_revision = 0;
uint64_t g_nextTick = 0;
bool g_installed = false, g_seed = true;
using Notices = std::map<std::pair<std::wstring,std::wstring>, wire::Frame>;
std::array<Notices,net::kMaxPeers> g_notices;
Notices g_incoming;
std::unordered_map<void*, Published> g_host;
std::unordered_map<std::wstring, Received> g_client;
struct Follower { ue_wrap::CachedObjRef actor; std::wstring key; };
std::unordered_map<void*, Follower> g_following;
uint32_t Revision() {
    if (!++g_revision) ++g_revision;
    return g_revision;
}
void Notice(const wire::Frame& f) {
    const auto key = std::make_pair(net::StringFromWireKey(f.container),
                                    f.kind == wire::Kind::Gone ? std::wstring{} : net::StringFromWireKey(f.members[0].key));
    for (int slot = 1; slot < net::kMaxPeers; ++slot)
        if (g_session->IsSlotWorldReady(slot)) g_notices[slot][key] = f;
}

void Clear() {
    g_host.clear();
    g_client.clear();
    g_following.clear();
    for (auto& pending : g_notices) pending.clear();
    g_incoming.clear();
    g_seed = true;
    g_nextTick = 0;
    g_world = W::Generation();
}

bool EncodeKey(void* actor, net::WireKey& key) {
    auto name = ue_wrap::prop::GetKeyString(actor);
    net::WireKeyFromString(name, key);
    return wire::GoodKey(key) && net::StringFromWireKey(key) == name;
}

void Observe(void* actor, bool dirty) {
    const auto known = g_host.find(actor);
    if (known != g_host.end() && known->second.actor.Is(actor)) {
        if (dirty) known->second.dirty = true;
        return;
    }
    if (!OC::Supported(actor) || !W::CurrentWorld() || W::WorldOf(actor) != W::CurrentWorld()) return;
    auto& p = g_host[actor];
    p = {};
    p.actor.Set(actor);
}

S::Verdict OnNative(const S::Call& c) {
    if (!g_session || !g_session->connected()) return S::Verdict::Run;
    if (g_session->role() == net::Role::Host) Observe(c.object, false);
    else {
        const auto follow = g_following.find(c.object);
        if (follow != g_following.end()) {
            if (follow->second.actor.Is(c.object) && net_pump::IsInAnnouncedWorld(c.object) &&
                ue_wrap::prop::GetKeyString(c.object) == follow->second.key) return S::Verdict::Cancel;
            g_following.erase(follow);
        }
    }
    return S::Verdict::Run;
}

void OnChange(const S::Call& c) {
    if (g_session && g_session->connected() && g_session->role() == net::Role::Host)
        Observe(c.object, true);
}

S::Verdict BeforeRelease(const S::Call& c) {
    const auto verdict = OnNative(c);
    if (verdict != S::Verdict::Run || !g_session || g_session->role() != net::Role::Host) return verdict;
    auto it = g_host.find(c.object);
    if (it == g_host.end()) return verdict;
    Published::Release record{};
    std::vector<OC::Member> previous;
    if (OC::Read(c.object, previous) && !previous.empty() && OC::ReadMotion(c.object, record.motion)) {
        for (const auto& member : previous) {
            net::WireKey key{};
            if (EncodeKey(member.actor, key)) record.children.push_back(key);
        }
    }
    it->second.releasing.push_back(std::move(record));
    return verdict;
}

void OnReleased(const S::Call& c) {
    auto it = g_host.find(c.object);
    if (it == g_host.end() || it->second.releasing.empty()) return;
    auto released = std::move(it->second.releasing.back());
    it->second.releasing.pop_back();
    it->second.dirty = true;
    if (released.children.empty()) return;
    it->second.released = true;
    std::vector<OC::Member> still;
    wire::Frame f{};
    if (!EncodeKey(c.object, f.container) || !OC::Read(c.object, still)) return;
    std::unordered_set<std::wstring> retained;
    for (const auto& member : still) retained.insert(ue_wrap::prop::GetKeyString(member.actor));
    f.kind = wire::Kind::Release;
    f.revision = Revision();
    f.total = f.hasMotion = 1;
    f.linear = released.motion.linear;
    f.angular = released.motion.angular;
    for (const auto& key : released.children) {
        if (retained.count(net::StringFromWireKey(key))) continue;
        f.members[0].key = key;
        Notice(f);
    }
}

void* ResolveKey(const std::wstring& name) {
    void* a = prop_key_index::Find(name);
    if (!a || prop_key_index::AnotherHolder(name, a) != prop_key_index::Read::Miss) return nullptr;
    return a;
}

bool Capture(Published& p, void* actor) {
    net::WireKey key{};
    if (!EncodeKey(actor, key) || ResolveKey(net::StringFromWireKey(key)) != actor) return false;
    std::vector<OC::Member> contents;
    if (!OC::Read(actor, contents) || contents.size() > wire::kMaxMembers) return false;
    std::vector<wire::Member> next;
    std::unordered_set<std::wstring> seen;
    for (const auto& m : contents) {
        wire::Member entry{{}, m.relativeLocation, m.relativeRotation};
        if (!EncodeKey(m.actor, entry.key) || !wire::Finite(entry)) return false;
        auto name = net::StringFromWireKey(entry.key);
        if (ResolveKey(name) != m.actor || !seen.insert(name).second) return false;
        next.push_back(entry);
    }
    if (p.released || !p.revision || !wire::SameKey(key, p.key) || p.members.size() != next.size() ||
        (!next.empty() && std::memcmp(next.data(), p.members.data(), next.size() * sizeof(next.front())))) {
        if (p.revision && !wire::SameKey(key, p.key)) {
            wire::Frame gone{};
            gone.kind = wire::Kind::Gone; gone.container = p.key; gone.revision = p.revision;
            Notice(gone);
        }
        const bool changedContents = !p.members.empty() || !next.empty();
        p.key = key;
        p.members = std::move(next);
        p.revision = Revision();
        if (changedContents)
            UE_LOGI("open_container: host key='%ls' revision=%u members=%zu",
                    net::StringFromWireKey(p.key).c_str(), p.revision, p.members.size());
    }
    p.released = false;
    p.dirty = false;
    return true;
}

void Publish(Published& p, int slot, unsigned& budget) {
    auto& cursor = p.cursors[slot];
    if (cursor.revision != p.revision) cursor = {p.revision, 0, false};
    while (!cursor.complete && budget) {
        wire::Frame frame{};
        frame.container = p.key;
        frame.revision = p.revision;
        frame.total = static_cast<uint16_t>(p.members.size());
        frame.offset = cursor.offset;
        const auto n = wire::Count(frame);
        if (n) std::copy_n(p.members.begin() + cursor.offset, n, frame.members);
        const auto bytes = wire::kHeader + n * sizeof(wire::Member);
        if (!g_session->SendReliableToSlot(slot, net::ReliableKind::OpenContainerState, &frame, static_cast<int>(bytes))) return;
        --budget;
        cursor.offset += static_cast<uint16_t>(n);
        cursor.complete = cursor.offset == frame.total;
    }
}

void SeedExisting() {
    if (!OI::IsSeeded() || OI::Backlog()) return;
    OI::ForEachClass([](void*, void* cls, void* example) {
        if (OC::Supported(example))
            OI::ForEachInstance(cls, [](void*, void* actor, int32_t) { Observe(actor, false); }, nullptr);
    }, nullptr);
    g_seed = false;
}

void HostTick() {
    if (g_seed) SeedExisting();
    unsigned budget = 32;
    for (int slot = 1; slot < net::kMaxPeers; ++slot) {
        auto& pending = g_notices[slot];
        if (!g_session->IsSlotWorldReady(slot)) { pending.clear(); continue; }
        while (!pending.empty() && budget) {
            const auto& f = pending.begin()->second;
            const auto bytes = static_cast<int>(wire::kHeader + wire::Count(f)*sizeof(wire::Member));
            if (!g_session->SendReliableToSlot(slot, net::ReliableKind::OpenContainerState, &f, bytes)) break;
            pending.erase(pending.begin());
            --budget;
        }
    }
    for (auto it = g_host.begin(); it != g_host.end();) {
        auto& p = it->second;
        void* actor = p.actor.Get();
        if (!actor) {
            if (p.revision) {
                wire::Frame gone{};
                gone.kind = wire::Kind::Gone; gone.container = p.key; gone.revision = p.revision;
                Notice(gone);
            }
            it = g_host.erase(it);
            continue;
        }
        ++it;
        if (p.dirty && !Capture(p, actor)) continue;
        for (int slot = 1; slot < net::kMaxPeers && budget; ++slot)
            if (g_session->IsSlotWorldReady(slot) && g_notices[slot].empty()) Publish(p, slot, budget);
    }
}

void* Follow(const std::wstring& key, Received& r) {
    void* bowl = r.appliedTo.Get();
    if (!bowl || ue_wrap::prop::GetKeyString(bowl) != key) bowl = ResolveKey(key);
    if (!bowl || !OC::Supported(bowl) || !net_pump::IsInAnnouncedWorld(bowl)) return nullptr;
    if (!r.appliedTo.Is(bowl)) {
        r.applied = 0;
        r.children.clear();
        auto old = g_following.find(r.appliedTo.Raw());
        if (old != g_following.end() && old->second.key == key) g_following.erase(old);
    }
    r.appliedTo.Set(bowl);
    auto& owner = g_following[bowl];
    owner.actor = r.appliedTo;
    owner.key = key;
    return bowl;
}

void ApplyReleases() {
    for (auto it = g_incoming.begin(); it != g_incoming.end();) {
        auto row = it++;
        const auto& key = row->first.first;
        const auto& child = row->first.second;
        const auto& f = row->second;
        auto& r = g_client[key];
        // A later snapshot that already reattached this child owns its new attachment.
        if (r.applied && wire::Newer(r.applied, f.revision) && r.desiredKeys.count(child)) {
            g_incoming.erase(row);
            continue;
        }
        void* bowl = Follow(key, r);
        if (!bowl) continue;
        std::vector<OC::Member> keep;
        if (!OC::Read(bowl, keep)) continue;
        keep.erase(std::remove_if(keep.begin(), keep.end(), [&](const auto& m) {
            return ue_wrap::prop::GetKeyString(m.actor) == child;
        }), keep.end());
        const OC::Motion motion{f.linear, f.angular, f.revision};
        if (OC::ReleaseAbsent(bowl, keep, &motion)) g_incoming.erase(row);
    }
}

void ClientTick() {
    if (!net_pump::HasAnnouncedWorldReady()) return;
    ApplyReleases();
    struct Change { Received* state; ue_wrap::CachedObjRef bowl; };
    std::vector<Change> changes;
    const auto now = net::NowMs();
    for (auto& pair : g_client) {
        auto& r = pair.second;
        if (!r.assembly.Complete() || r.desiredKeys.size() != r.assembly.total || (r.waitAfter && !wire::Newer(r.assembly.revision, r.waitAfter))) continue;
        if (r.applied == r.assembly.revision) {
            if (now < r.nextValidation) continue;
            r.nextValidation = now + 1000;
            void* tracked = r.appliedTo.Get();
            bool valid = tracked && ue_wrap::prop::GetKeyString(tracked) == pair.first &&
                         r.children.size() == r.assembly.members.size();
            std::vector<OC::Member> expected;
            for (size_t i = 0; valid && i < r.children.size(); ++i) {
                void* child = r.children[i].Get();
                const auto& member = r.assembly.members[i];
                valid = child && ue_wrap::prop::GetKeyString(child) == net::StringFromWireKey(member.key);
                expected.push_back({child,member.location,member.rotation});
            }
            // An older free-prop drive can end after the attachment and alter its local pose.
            if (valid && OC::Matches(tracked, expected)) continue;
            r.applied = 0;
        }
        const auto pending = g_incoming.lower_bound({pair.first, {}});
        if (pending != g_incoming.end() && pending->first.first == pair.first) continue;
        void* bowl = Follow(pair.first, r);
        std::vector<OC::Member> keep;
        if (!bowl || !OC::Read(bowl, keep)) continue;
        keep.erase(std::remove_if(keep.begin(), keep.end(), [&](const auto& m) {
            return !r.desiredKeys.count(ue_wrap::prop::GetKeyString(m.actor));
        }), keep.end());
        // Remove confirmed departures from every vessel first. Thus a swap between A and B
        // does not require either receiver to steal the incoming object from the other parent.
        if (!OC::ReleaseAbsent(bowl, keep, nullptr)) continue;
        Change change{&r, {}};
        change.bowl.Set(bowl);
        changes.push_back(std::move(change));
    }
    for (auto& change : changes) {
        auto& r = *change.state;
        void* bowl = change.bowl.Get();
        if (!bowl) continue;
        std::vector<OC::Member> desired;
        std::vector<ue_wrap::CachedObjRef> children;
        std::unordered_set<void*> unique;
        for (const auto& m : r.assembly.members) {
            void* child = ResolveKey(net::StringFromWireKey(m.key));
            if (!child || child == bowl || !unique.insert(child).second) break;
            desired.push_back({child,m.location,m.rotation});
            children.emplace_back();
            children.back().Set(child);
        }
        if (desired.size() == r.assembly.members.size() && OC::Apply(bowl, desired, nullptr)) {
            if (!r.children.empty() || !children.empty())
                UE_LOGI("open_container: client key='%ls' revision=%u members=%zu",
                        ue_wrap::prop::GetKeyString(bowl).c_str(), r.assembly.revision, children.size());
            r.applied = r.assembly.revision;
            r.appliedTo = change.bowl;
            r.children = std::move(children);
            r.nextValidation = now + 1000;
        }
    }
}

}  // namespace

void Install(net::Session* session) {
    if (g_session != session) { Clear(); g_session = session; }
    if (!g_installed)
        g_installed = S::WatchName(kScan, kTag, &OnNative, nullptr) &&
                      S::WatchName(kGlue, kTag, &OnNative, nullptr) &&
                      S::WatchName(kWake, kTag, &BeforeRelease, &OnReleased) &&
                      S::WatchName(kChanged, kTag, nullptr, &OnChange);
}

void Reset() { Clear(); g_session = nullptr; }

void Tick() {
    if (!g_session || !g_session->connected()) return;
    if (g_world != W::Generation()) Clear();
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay) return;
    const auto now = net::NowMs();
    if (now < g_nextTick) return;
    g_nextTick = now + 100;
    if (g_session->role() == net::Role::Host) HostTick(); else ClientTick();
}

void Reseed(int slot) {
    if (slot <= 0 || slot >= net::kMaxPeers) return;
    g_notices[slot].clear();
    for (auto& pair : g_host) {
        pair.second.cursors[slot] = {};
        pair.second.dirty = true;
    }
}

void OnMessage(const void* data, size_t bytes, int sender) {
    if (!g_session || g_session->role() != net::Role::Client || sender != 0 ||
        !data || bytes < wire::kHeader || bytes > sizeof(wire::Frame)) return;
    if (g_world != W::Generation()) Clear();
    wire::Frame frame{};
    std::memcpy(&frame, data, bytes);
    if (!wire::Valid(frame, bytes)) return;
    const auto key = net::StringFromWireKey(frame.container);
    if (frame.kind == wire::Kind::Gone) {
        auto it = g_client.find(key);
        if (it != g_client.end() && !wire::Newer(it->second.assembly.revision, frame.revision)) {
            auto follow = g_following.find(it->second.appliedTo.Raw());
            if (follow != g_following.end() && follow->second.key == key) g_following.erase(follow);
            g_client.erase(it);
            for (auto q = g_incoming.lower_bound({key, {}}); q != g_incoming.end() && q->first.first == key;)
                q = g_incoming.erase(q);
        }
    } else if (frame.kind == wire::Kind::Release) {
        auto& r = g_client[key];
        if (!r.waitAfter || wire::Newer(frame.revision, r.waitAfter)) r.waitAfter = frame.revision;
        g_incoming[{key, net::StringFromWireKey(frame.members[0].key)}] = frame;
    } else if (!frame.offset || g_client.find(key) != g_client.end()) {
        auto& r = g_client[key];
        if (r.assembly.Accept(frame) && r.assembly.Complete()) {
            r.desiredKeys.clear();
            for (const auto& m : r.assembly.members) r.desiredKeys.insert(net::StringFromWireKey(m.key));
        }
    }
}
}  // namespace coop::open_container_sync
