#include "coop/props/photo_print_sync.h"
#include "coop/props/photo_print_wire.h"
#include "coop/net/blob_chunks.h"
#include "coop/net/session.h"
#include "ue_wrap/actors/photo_print.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/engine/world_identity.h"
#include <array>
#include <chrono>
#include <deque>
#include <map>
#include <set>

namespace coop::photo_print_sync {
namespace {
namespace Gallery = ue_wrap::photo_print;
namespace Wire = coop::photo_print_wire;
using Clock = std::chrono::steady_clock;
struct Target {
    ue_wrap::CachedObjRef actor;
    int index = -1;
    bool confirmed = false;
    bool awaitingImage = false;
};
struct Grant {
    ue_wrap::CachedObjRef actor;
    uint8_t sender;
    Clock::time_point deadline;
};
struct Job {
    std::wstring key;
    ue_wrap::CachedObjRef actor;
    int index = -1;
};
struct Peer {
    std::deque<Job> jobs;
    std::set<std::wstring> queued;
    std::map<std::wstring, uint64_t> sent;
    std::vector<uint8_t> bytes;
    size_t off = 0;
    uint64_t hash = 0;
    uint32_t seq = 0;
    Wire::Receiver input;
    Clock::time_point lastInput{};
};
struct Waiting {
    std::vector<uint8_t> bytes;
    Clock::time_point deadline;
};
std::map<std::wstring, Target> targets;
std::map<std::wstring, Grant> grants;
std::map<std::wstring, Waiting> waiting;
size_t waitingBytes = 0;
std::array<Peer, net::kMaxPeers> peers;
uint32_t serial = 0, world = 0;
Clock::time_point sweep{};
bool sessionActive = false;

void Clear() {
    targets.clear();
    grants.clear();
    waiting.clear();
    waitingBytes = 0;
    for (auto& p : peers) {
        p = {};
    }
    sweep = {};
    Gallery::Reset();
}
void CheckWorld() {
    const uint32_t gen = ue_wrap::world_identity::Generation();
    if (world != gen) {
        Clear();
        world = gen;
    }
}
bool IsHost(net::Session& s) {
    return s.role() == net::Role::Host;
}
void Queue(int slot, const Job& j) {
    auto& p = peers[slot];
    if (p.queued.insert(j.key).second) {
        p.jobs.push_back(j);
    }
}
void SendTo(net::Session& s, const Job& j, int dest) {
    if (!IsHost(s)) {
        Queue(0, j);
        return;
    }
    for (int i = 1; i < net::kMaxPeers; ++i) {
        if ((dest < 0 || dest == i) && s.IsSlotWorldReady(i)) {
            Queue(i, j);
        }
    }
}
void Pop(Peer& p) {
    p.queued.erase(p.jobs.front().key);
    p.jobs.pop_front();
    p.bytes.clear();
    p.off = 0;
    p.hash = 0;
    p.seq = 0;
}
void Drive(net::Session& s, int slot, Peer& p) {
    for (int budget = 0; budget < 16 && !p.jobs.empty(); ++budget) {
        const Job& j = p.jobs.front();
        if (!j.actor.Get()) {
            Pop(p);
            continue;
        }
        if (!p.seq) {
            if (!Gallery::Read(j.index, p.bytes)) {
                Pop(p);
                continue;
            }
            p.hash = blob_chunks::Fnv64(p.bytes);
            auto it = p.sent.find(j.key);
            if (it != p.sent.end() && it->second == p.hash) {
                Pop(p);
                continue;
            }
            if (!++serial) {
                ++serial;
            }
            p.seq = serial;
        }
        net::BlobChunkPayload frame{};
        size_t n = Wire::Make(frame, p.seq, j.key, p.bytes, p.hash, p.off);
        if (!n) {
            Pop(p);
            continue;
        }
        if (!s.TrySendReliableToSlot(slot, net::ReliableKind::PhotoPrintData, &frame, sizeof(frame))) {
            return;
        }
        p.off += n;
        if (p.off == p.bytes.size()) {
            p.sent[j.key] = p.hash;
            UE_LOGI("photo_print: sent physical photo '%ls' to slot %d (%zu bytes)", j.key.c_str(), slot,
                    p.off);
            Pop(p);
        }
    }
}
bool Install(net::Session& s, const std::wstring& key, void* actor, const std::vector<uint8_t>& image) {
    if (!Gallery::IsPrint(actor) || ue_wrap::prop::GetKeyString(actor) != key) {
        return false;
    }
    auto& target = targets[key];
    // Once a keyed print has its native physical slot, another delivery may repeat its bytes,
    // but cannot change that print into a different exposure.
    if (target.confirmed && target.index >= 0) {
        std::vector<uint8_t> existing;
        if (Gallery::Read(target.index, existing) && existing != image) {
            return false;
        }
    }
    const int idx = Gallery::Intern(image);
    if (idx < 0 || !Gallery::Apply(actor, idx)) {
        return false;
    }
    target.actor.Set(actor);
    target.index = idx;
    target.confirmed = true;
    target.awaitingImage = false;
    if (IsHost(s)) {
        Job j{key, target.actor, idx};
        SendTo(s, j, -1);
    }
    UE_LOGI("photo_print: installed physical photo '%ls' at local index %d (%zu bytes)", key.c_str(), idx,
            image.size());
    return true;
}
void ForgetWaiting(std::map<std::wstring, Waiting>::iterator it) {
    waitingBytes -= it->second.bytes.size();
    waiting.erase(it);
}
} // namespace
void Expect(void* actor, const std::wstring& key, uint8_t sender) {
    if (key.empty() || !Gallery::IsPrint(actor) || !sender || sender >= peers.size()) {
        return;
    }
    CheckWorld();
    auto& t = targets[key];
    if (t.confirmed && t.index >= 0) {
        // A second player may pick up and re-drop this same physical print. Its host-known
        // image survives the world actor replacement; no new upload authorization is needed.
        t.actor.Set(actor);
        Gallery::Apply(actor, t.index);
        return;
    }
    auto prior = grants.find(key);
    if (prior != grants.end() && prior->second.deadline > Clock::now() && prior->second.actor.Get()) {
        return;
    }
    auto& g = grants[key];
    g.actor.Set(actor);
    g.sender = sender;
    g.deadline = Clock::now() + std::chrono::seconds(90);
    t.actor.Set(actor);
    t.index = -1;
    t.confirmed = false;
    t.awaitingImage = true;
    Gallery::ClearIndex(actor);
}
void Publish(net::Session& s, void* actor, const std::wstring& key, int peer) {
    if (key.empty() || !Gallery::IsPrint(actor)) {
        return;
    }
    CheckWorld();
    auto& t = targets[key];
    // Dropping the connection revokes the sender but cannot turn an incomplete photo into
    // an unrelated native image (an uninitialized print starts with local index zero).
    if (t.awaitingImage || (IsHost(s) && grants.count(key))) {
        return;
    }
    const int idx = t.confirmed ? t.index : Gallery::Index(actor);
    if (idx < 0) {
        return;
    }
    t.actor.Set(actor);
    t.index = idx;
    t.confirmed = true;
    Job j{key, t.actor, idx};
    SendTo(s, j, peer);
}
int BindIncoming(void* actor, const std::wstring& key, bool authority) {
    CheckWorld();
    auto& t = targets[key];
    t.actor.Set(actor);
    if (authority && !t.awaitingImage && !grants.count(key) && t.index < 0) {
        t.index = Gallery::Index(actor);
    }
    return t.index;
}
void OnChunk(net::Session& s, uint8_t sender, const net::BlobChunkPayload& frame) {
    if (sender >= peers.size() || (IsHost(s) ? !sender : sender != 0)) {
        return;
    }
    CheckWorld();
    Wire::Part v;
    if (!Wire::Parse(frame, v)) {
        return;
    }
    const auto now = Clock::now();
    if (IsHost(s)) {
        auto i = grants.find(v.key);
        if (i == grants.end() || i->second.sender != sender || i->second.deadline < now ||
            !i->second.actor.Get()) {
            return;
        }
    }
    auto& p = peers[sender];
    p.lastInput = now;
    if (!p.input.Feed(v, frame.blobSeq)) {
        return;
    }
    auto bytes = std::move(p.input.image);
    p.input = {};
    if (blob_chunks::Fnv64(bytes) != v.hash || !Gallery::ValidJpeg(bytes)) {
        return;
    }
    auto t = targets.find(v.key);
    void* a = t == targets.end() ? nullptr : t->second.actor.Get();
    if (IsHost(s)) {
        void* source = grants.find(v.key)->second.actor.Get();
        if (source && Install(s, v.key, source, bytes)) {
            grants.erase(v.key);
        }
        return;
    }
    if (a && Install(s, v.key, a, bytes)) {
        return;
    }
    if (auto old = waiting.find(v.key); old != waiting.end()) {
        ForgetWaiting(old);
    }
    if (waiting.size() >= 256 || waitingBytes + bytes.size() > 16 * 1024 * 1024) {
        return;
    }
    waitingBytes += bytes.size();
    waiting.emplace(v.key, Waiting{std::move(bytes), now + std::chrono::seconds(45)});
}
void Tick(net::Session& s) {
    Gallery::InstallPrintHooks();
    if (!s.connected()) {
        if (sessionActive) {
            OnDisconnect();
        }
        return;
    }
    sessionActive = true;
    CheckWorld();
    const auto now = Clock::now();
    for (int i = 0; i < net::kMaxPeers; ++i) {
        if (IsHost(s) ? (i == 0 || !s.IsSlotWorldReady(i)) : i != 0) {
            continue;
        }
        auto& p = peers[i];
        if (!p.jobs.empty()) {
            Drive(s, i, p);
        }
    }
    if (now < sweep) {
        return;
    }
    sweep = now + std::chrono::milliseconds(400);
    for (auto& p : peers) {
        if (p.input.seq && now - p.lastInput > std::chrono::seconds(30)) {
            p.input = {};
        }
    }
    for (auto i = grants.begin(); i != grants.end();) {
        if (i->second.deadline < now || !i->second.actor.Get()) {
            i = grants.erase(i);
        } else {
            ++i;
        }
    }
    for (auto i = waiting.begin(); i != waiting.end();) {
        auto cur = i++;
        const auto t = targets.find(cur->first);
        void* a = t == targets.end() ? nullptr : t->second.actor.Get();
        if (cur->second.deadline < now || (a && Install(s, cur->first, a, cur->second.bytes))) {
            ForgetWaiting(cur);
        }
    }
}
void OnPeerGone(uint8_t slot) {
    if (slot >= peers.size()) {
        return;
    }
    peers[slot] = {};
    for (auto i = grants.begin(); i != grants.end();) {
        if (i->second.sender == slot) {
            i = grants.erase(i);
        } else {
            ++i;
        }
    }
    if (!slot) {
        waiting.clear();
        waitingBytes = 0;
    }
}
void OnDisconnect() {
    Clear();
    world = 0;
    sessionActive = false;
}
} // namespace coop::photo_print_sync
