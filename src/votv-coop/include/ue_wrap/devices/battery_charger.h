#pragma once

#include <array>

namespace ue_wrap::battery_charger {

inline constexpr int kSlots = 4;

struct State {
    std::array<float, kSlots> charge{};
    bool powered = false;
};

bool IsCharger(void* actor);
bool Read(void* actor, State& state);
bool Apply(void* actor, const State& state);
int ViewedSlot(void* actor);
void* HeldAccumulator(void* player, float& charge);
bool UseSlot(void* actor, void* player, int slot);

}  // namespace ue_wrap::battery_charger
