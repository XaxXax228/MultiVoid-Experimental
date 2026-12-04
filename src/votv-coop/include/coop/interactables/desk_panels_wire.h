#pragma once

#include <array>
#include <cmath>
#include <cstdint>

namespace coop::desk_panels_wire {
inline constexpr int kCount = 4;
inline constexpr uint8_t kFixed = 2;
inline constexpr uint8_t kMask = 0xf;
inline constexpr uint8_t kFixedBit = 1u << kFixed;
inline constexpr uint8_t kNoPlate = 0xff;

enum class Operation : uint8_t { Tighten, Loosen, Take };

struct Intent {
    uint32_t revision;
    Operation operation;
    uint8_t plate;
    uint8_t reserved[2]{};
};

struct RefitPose {
    std::array<float, 3> location{};
    std::array<float, 3> rotation{};
};

struct State {
    std::array<uint32_t, kCount> revisions{};
    uint32_t pickupEid = 0;
    uint8_t attached = 0;
    uint8_t loose = 0;
    uint8_t pickupPlate = kNoPlate;
    uint8_t refitPlate = kNoPlate;
    RefitPose refit{};
};

static_assert(sizeof(Intent) == 8 && sizeof(State) == 48);

constexpr uint8_t Bit(int i) { return static_cast<uint8_t>(1u << i); }
constexpr bool Removable(int i) { return i >= 0 && i < kCount && i != kFixed; }
inline bool Valid(const State& s) {
    if (s.refitPlate != kNoPlate) {
        if (!Removable(s.refitPlate) || !(s.attached & Bit(s.refitPlate))) return false;
        for (float x : s.refit.location) if (!std::isfinite(x) || std::abs(x) > 5000.f) return false;
        for (float x : s.refit.rotation) if (!std::isfinite(x) || std::abs(x) > 720.f) return false;
    }
    return !(s.attached & ~kMask) && !(s.loose & ~kMask) &&
        (s.attached & kFixedBit) && !(s.loose & kFixedBit) &&
        (s.pickupEid ? Removable(s.pickupPlate) && !(s.attached & Bit(s.pickupPlate))
                     : s.pickupPlate == kNoPlate);
}
constexpr bool Allows(const State& s, const Intent& p) {
    if (!Removable(p.plate) || p.reserved[0] || p.reserved[1] ||
        p.revision != s.revisions[p.plate] || !(s.attached & Bit(p.plate))) return false;
    const bool loose = (s.loose & Bit(p.plate)) != 0;
    switch (p.operation) {
    case Operation::Tighten: return loose;
    case Operation::Loosen: return !loose;
    case Operation::Take: return loose;
    }
    return false;
}
}
