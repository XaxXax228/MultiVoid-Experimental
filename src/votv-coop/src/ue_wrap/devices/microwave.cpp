#include "ue_wrap/devices/microwave.h"

#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/component_calls.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/types.h"
#include "ue_wrap/engine/engine_mainplayer.h"

#include <array>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <string>

namespace ue_wrap::microwave {
namespace {

namespace R = reflection;
namespace C = component_calls;

constexpr std::array kPresets{5.f, 10.f, 15.f, 30.f, 60.f};

struct BoolField {
    int32_t offset = -1;
    uint8_t mask = 0;

    bool Resolve(void* cls, const wchar_t* name) {
        return R::FindBoolProperty(cls, name, offset, mask) && offset >= 0 && mask != 0;
    }
    bool Read(const uint8_t* actor) const { return (actor[offset] & mask) != 0; }
    void Write(uint8_t* actor, bool value) const {
        if (value) actor[offset] |= mask;
        else actor[offset] &= static_cast<uint8_t>(~mask);
    }
};

struct Layout {
    CachedObjRef cls;
    int32_t mode = -1, preset = -1, remaining = -1;
    BoolField powered, active, opened;
    bool ready = false;
};

Layout g_layout;
R::InstanceOffset g_light{L"PointLight"};
R::InstanceOffset g_loop{L"microwave_loop"};
R::InstanceOffset g_ding{L"microwave_ding"};
R::InstanceOffset g_spin{L"spin"};
R::InstanceOffset g_inflation{L"inflat"};

bool TypedOffset(void* cls, const wchar_t* prop, const wchar_t* type, int32_t& off) {
    std::wstring actual;
    return R::PropertyOffsetAndClass(cls, prop, off, actual) && off >= 0 &&
           _wcsicmp(actual.c_str(), type) == 0;
}

bool ResolveLayout(void* actor) {
    void* cls = actor ? R::ClassOf(actor) : nullptr;
    if (!cls || cls != object_index::ClassByName(kClass)) return false;
    if (!g_layout.cls.Is(cls)) {
        g_layout = {};
        g_layout.cls.Set(cls);
        g_layout.ready = TypedOffset(cls, L"timeMode", L"IntProperty", g_layout.mode) &&
                         TypedOffset(cls, L"timer", L"FloatProperty", g_layout.preset) &&
                         TypedOffset(cls, L"time", L"FloatProperty", g_layout.remaining) &&
                         g_layout.powered.Resolve(cls, L"powered") && g_layout.active.Resolve(cls, L"active") &&
                         g_layout.opened.Resolve(cls, L"opened");
        if (!g_layout.ready) UE_LOGE("microwave_sync: timer/door/power layout did not resolve on prop_microwave_C");
    }
    return g_layout.ready;
}

template <typename T>
T ReadField(const uint8_t* actor, int32_t offset) {
    T value{};
    std::memcpy(&value, actor + offset, sizeof(value));
    return value;
}

void* Component(void* actor, R::InstanceOffset& field) {
    const int32_t offset = field.Of(actor);
    if (offset < 0) return nullptr;
    void* object = ReadField<void*>(static_cast<const uint8_t*>(actor), offset);
    return object && R::IsLive(object) ? object : nullptr;
}

bool SetHidden(void* light, bool hidden) {
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(light), L"SetHiddenInGame");
    ParamFrame frame(fn);
    return frame.valid() && frame.Set(L"NewHidden", hidden) && Call(light, frame);
}

}  // namespace

bool Valid(const State& state) {
    // The game's selector chooses one of five presets. Moving the selector while cooking changes
    // the next preset, so the remaining time can exceed the current preset.
    return state.mode < kPresets.size() && state.preset == kPresets[state.mode] &&
           std::isfinite(state.remaining) && state.remaining >= 0.f && state.remaining <= kPresets.back();
}

bool IsMicrowave(void* actor) {
    void* cls = actor ? R::ClassOf(actor) : nullptr;
    return cls && cls == object_index::ClassByName(kClass);
}

bool Read(void* actor, State& out) {
    if (!ResolveLayout(actor)) return false;
    const auto* data = static_cast<const uint8_t*>(actor);
    const auto mode = ReadField<int32_t>(data, g_layout.mode);
    if (mode < 0 || static_cast<size_t>(mode) >= kPresets.size()) return false;
    out = {ReadField<float>(data, g_layout.preset), ReadField<float>(data, g_layout.remaining),
           static_cast<uint8_t>(mode), g_layout.powered.Read(data), g_layout.active.Read(data),
           g_layout.opened.Read(data)};
    return Valid(out);
}

bool Apply(void* actor, const State& state, bool repaint, bool ding) {
    if (!ResolveLayout(actor) || !Valid(state)) return false;
    auto* data = static_cast<uint8_t*>(actor);
    const bool running = state.active && state.powered;
    const bool oldRunning = g_layout.active.Read(data) && g_layout.powered.Read(data);
    const bool lightChanged = repaint || g_layout.active.Read(data) != state.active ||
                              g_layout.opened.Read(data) != state.opened ||
                              g_layout.powered.Read(data) != state.powered;
    const int32_t mode = state.mode;
    std::memcpy(data + g_layout.mode, &mode, sizeof(mode));
    std::memcpy(data + g_layout.preset, &state.preset, sizeof(state.preset));
    std::memcpy(data + g_layout.remaining, &state.remaining, sizeof(state.remaining));
    g_layout.powered.Write(data, state.powered);
    g_layout.active.Write(data, state.active);
    g_layout.opened.Write(data, state.opened);

    if (lightChanged) {
        if (void* light = Component(actor, g_light)) {
            engine::SetSceneComponentVisibility(light, state.active || state.opened, false);
            SetHidden(light, !state.powered);
        }
    }
    if (repaint || running != oldRunning) {
        if (void* loop = Component(actor, g_loop)) C::SetActive(loop, running, running);
    }
    if (ding) {
        if (void* sound = Component(actor, g_ding)) C::Activate(sound);
    }
    return true;
}

void SpinPlate(void* actor, float deltaSeconds) {
    void* spin = Component(actor, g_spin);
    if (!spin || deltaSeconds <= 0.f) return;
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(spin), L"K2_AddLocalRotation");
    ParamFrame frame(fn);
    if (frame.valid() && frame.Set(L"DeltaRotation", FRotator{0.f, 60.f * deltaSeconds, 0.f})) Call(spin, frame);
}

bool ReadPopcornInflation(void* actor, float& out) {
    const int32_t offset = g_inflation.Of(actor);
    if (offset < 0) return false;
    out = ReadField<float>(static_cast<const uint8_t*>(actor), offset);
    return std::isfinite(out);
}

}  // namespace ue_wrap::microwave
