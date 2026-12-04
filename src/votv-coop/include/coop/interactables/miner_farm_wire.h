#pragma once

#include "coop/net/protocol.h"
#include "coop/player/players_registry.h"

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace coop::miner_farm::wire {

enum class Kind : uint8_t { State, Claim, Upgrade };
enum class Part : uint8_t { None, Gpu, Slot, Fan };

// prop_miner::upgrade allows 16 GPU slots and six coolers. upd gives each GPU 32 tokens.
inline constexpr int kMaxGpu = 16;
inline constexpr int kMaxFans = 6;
inline constexpr int kMaxTokens = kMaxGpu * 32;
inline constexpr uint8_t kPowered = 1u << 0;
inline constexpr uint8_t kBurning = 1u << 1;

struct State {
    int32_t tokens = 0;
    float heat = 0.0f;
    uint8_t gpus = 0;
    uint8_t slots = 0;
    uint8_t fans = 0;
    uint8_t flags = 0;

    bool operator==(const State&) const = default;
};

struct Frame {
    net::WireKey key{};
    State state{};
    Kind kind = Kind::State;
    Part part = Part::None;
    uint16_t reserved = 0;
};
static_assert(sizeof(State) == 12);
static_assert(sizeof(Frame) == 48);

inline bool Valid(const State& row) {
    return row.gpus <= row.slots && row.slots <= kMaxGpu && row.fans <= kMaxFans &&
           (row.flags & ~(kPowered | kBurning)) == 0 && row.tokens >= 0 && row.tokens <= kMaxTokens &&
           std::isfinite(row.heat) && row.heat >= 0.0f;
}

inline bool Powered(const State& row) { return (row.flags & kPowered) != 0; }
inline bool Burning(const State& row) { return (row.flags & kBurning) != 0; }
inline bool CanClaim(const State& row) { return Powered(row) && row.tokens > 0; }

inline bool CanInstall(const State& row, Part part) {
    switch (part) {
    case Part::Gpu: return row.gpus < row.slots && row.gpus < kMaxGpu;
    case Part::Slot: return row.slots < kMaxGpu;
    case Part::Fan: return row.fans < kMaxFans;
    default: return false;
    }
}

inline bool Accepts(const Frame& row, size_t bytes, bool host, uint8_t sender) {
    if (bytes != sizeof(row) || !row.key.len || row.key.len > sizeof(row.key.data) || row.reserved) return false;
    for (size_t i = 0; i < row.key.len; ++i)
        if (row.key.data[i] < '!' || row.key.data[i] > '~') return false;
    if (!host) return sender == 0 && row.kind == Kind::State && row.part == Part::None && Valid(row.state);
    if (sender == 0 || sender >= players::kMaxPeers || row.state != State{}) return false;
    if (row.kind == Kind::Claim) return row.part == Part::None;
    return row.kind == Kind::Upgrade && (row.part == Part::Gpu || row.part == Part::Slot || row.part == Part::Fan);
}

}  // namespace coop::miner_farm::wire
