#pragma once

#include <cstdint>

namespace ue_wrap::microwave {

inline constexpr wchar_t kClass[] = L"prop_microwave_C";
inline constexpr uint8_t kCyclePreset = 4;
inline constexpr uint8_t kStart = 8;

struct State {
    float preset = 5.f;
    float remaining = 0.f;
    uint8_t mode = 0;
    bool powered = false;
    bool active = false;
    bool opened = false;

    bool operator==(const State&) const = default;
};

bool Valid(const State& state);
bool IsMicrowave(void* actor);
bool Read(void* actor, State& out);

// Set the Blueprint fields used by lookAt and paint the light/audio. wave() is the cooking entry.
bool Apply(void* actor, const State& state, bool repaint, bool ding);
void SpinPlate(void* actor, float deltaSeconds);

bool ReadPopcornInflation(void* actor, float& out);

}  // namespace ue_wrap::microwave
