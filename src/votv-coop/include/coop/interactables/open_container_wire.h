#pragma once

#include "coop/net/wire_key_util.h"
#include "ue_wrap/core/types.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <vector>

namespace coop::open_container_sync::wire {
constexpr unsigned kChunk = 2, kMaxMembers = 4096;
struct Member {
    net::WireKey key{};
    ue_wrap::FVector location{};
    ue_wrap::FRotator rotation{};
};
enum class Kind : uint8_t { Membership, Release, Gone };
struct Frame {
    net::WireKey container{};
    uint32_t revision = 0;
    uint16_t total = 0, offset = 0;
    uint8_t hasMotion = 0;
    Kind kind = Kind::Membership;
    uint8_t reserved[2]{};
    ue_wrap::FVector linear{}, angular{};
    Member members[kChunk]{};
};
constexpr size_t kHeader = offsetof(Frame, members);
static_assert(sizeof(Member) == 56 && sizeof(Frame) <= net::kMaxReliablePayload);

inline bool GoodKey(const net::WireKey& key) {
    return key.len && key.len <= sizeof(key.data) &&
           !std::memchr(key.data, 0, key.len);
}
inline bool SameKey(const net::WireKey& a, const net::WireKey& b) {
    return a.len == b.len && a.len <= sizeof(a.data) && !std::memcmp(a.data, b.data, a.len);
}
inline bool Finite(const ue_wrap::FVector& p) {
    return std::isfinite(p.X) && std::isfinite(p.Y) && std::isfinite(p.Z);
}
inline bool Finite(const Member& m) {
    return Finite(m.location) &&
           std::isfinite(m.rotation.Pitch) && std::isfinite(m.rotation.Yaw) && std::isfinite(m.rotation.Roll);
}
inline unsigned Count(const Frame& f) {
    return std::min<unsigned>(kChunk, f.total - f.offset);
}
inline bool Valid(const Frame& f, size_t bytes) {
    if (f.kind == Kind::Release && (f.total != 1 || f.offset != 0 || !f.hasMotion)) return false;
    if (f.kind == Kind::Gone && (f.total || f.offset || f.hasMotion)) return false;
    if (f.kind == Kind::Membership && f.hasMotion) return false;
    if (f.kind != Kind::Membership && f.kind != Kind::Release && f.kind != Kind::Gone) return false;
    if (f.hasMotion > 1 || (f.hasMotion && (!Finite(f.linear) || !Finite(f.angular)))) return false;
    if (!GoodKey(f.container) || !f.revision || f.total > kMaxMembers ||
        f.offset > f.total || (f.total && f.offset == f.total) || f.offset % kChunk) return false;
    const auto count = Count(f);
    if (bytes != kHeader + count * sizeof(Member)) return false;
    for (unsigned i = 0; i < count; ++i)
        if (!GoodKey(f.members[i].key) || SameKey(f.members[i].key, f.container) || !Finite(f.members[i])) return false;
    return true;
}
inline bool Newer(uint32_t a, uint32_t b) {
    return a != b && (a-b) < 0x80000000u;
}
// A partial replacement never reaches the world. The reliable lane delivers a container's parts in order.
struct Assembly {
    uint32_t revision = 0;
    uint16_t total = 0;
    std::vector<Member> members;
    bool Accept(const Frame& f) {
        if (f.kind != Kind::Membership) return false;
        if (!f.offset) {
            if (revision && !Newer(f.revision, revision)) return false;
            revision = f.revision;
            total = f.total;
            members.clear();
        }
        if (f.revision != revision || f.total != total || f.offset != members.size()) return false;
        members.insert(members.end(), f.members, f.members + Count(f));
        return true;
    }
    bool Complete() const { return revision && members.size() == total; }
};
}  // namespace coop::open_container_sync::wire
