#pragma once
#include "coop/net/wire_key_util.h"
#include "ue_wrap/actors/build_wall.h"
#include <cmath>

namespace coop::build_wall_sync::wire {
namespace wall = ue_wrap::build_wall;
enum class Kind : uint8_t { Begin, State, Gone, End };
struct Frame {
    Kind kind = Kind::State;
    wall::Stage stage{};
    uint8_t reserved[2]{};
    uint32_t revision = 0;
    net::WireKey key{}, material{};
    ue_wrap::FVector location{}, scale{};
    ue_wrap::FRotator rotation{};
    int32_t shape = 0, bricks = 0, required = 0;
    float health = 0, maxHealth = 0, dryTime = 0;
};
static_assert(sizeof(Frame) == 132 && sizeof(Frame) <= net::kMaxReliablePayload);
inline bool Text(const net::WireKey& key, bool optional = false) {
    if ((!key.len && !optional) || key.len > sizeof(key.data)) return false;
    for (unsigned i = 0; i < key.len; ++i) {
        const auto c = static_cast<unsigned char>(key.data[i]);
        if (c < 32 || c > 126) return false;
    }
    return true;
}
inline bool Valid(const Frame& f) {
    if (!f.revision || f.reserved[0] || f.reserved[1]) return false;
    if (f.kind == Kind::Begin || f.kind == Kind::End) return !f.key.len && !f.material.len;
    if (!Text(f.key) || net::StringFromWireKey(f.key) == L"None") return false;
    if (f.kind == Kind::Gone) return !f.material.len;
    if (f.kind != Kind::State || static_cast<unsigned>(f.stage) > 3 || !Text(f.material, true)) return false;
    const auto finite = [](auto x) { return std::isfinite(x); };
    return finite(f.location.X) && finite(f.location.Y) && finite(f.location.Z) &&
           finite(f.scale.X) && finite(f.scale.Y) && finite(f.scale.Z) &&
           f.scale.X > 0 && f.scale.Y > 0 && f.scale.Z > 0 &&
           finite(f.rotation.Yaw) && finite(f.rotation.Pitch) && finite(f.rotation.Roll) &&
           f.shape >= 0 && f.shape < 4 && f.bricks >= 0 && f.required >= 0 &&
           finite(f.health) && finite(f.maxHealth) && finite(f.dryTime);
}
inline bool Encode(const wall::State& s, Frame& f) {
    f = {};
    f.revision = 1;
    f.stage = s.stage;
    net::WireKeyFromString(s.key, f.key);
    net::WireKeyFromString(s.wallType, f.material);
    f.location = s.location; f.rotation = s.rotation; f.scale = s.scale;
    f.shape = s.shape; f.bricks = s.bricks; f.required = s.requirement;
    f.health = s.health; f.maxHealth = s.maxHealth; f.dryTime = s.dryTime;
    return Valid(f) && net::StringFromWireKey(f.key) == s.key && net::StringFromWireKey(f.material) == s.wallType;
}
inline wall::State Decode(const Frame& f) {
    wall::State s;
    s.key = net::StringFromWireKey(f.key); s.wallType = net::StringFromWireKey(f.material);
    s.stage = f.stage; s.location = f.location; s.rotation = f.rotation; s.scale = f.scale;
    s.shape = f.shape; s.bricks = f.bricks; s.requirement = f.required;
    s.health = f.health; s.maxHealth = f.maxHealth; s.dryTime = f.dryTime;
    return s;
}
inline bool Newer(uint32_t a, uint32_t b) {
    return a != b && (a-b) < 0x80000000u;
}
}  // namespace coop::build_wall_sync::wire
