#include "ue_wrap/devices/battery_charger.h"

#include "ue_wrap/core/call.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine_mainplayer.h"

namespace ue_wrap::battery_charger {
namespace {

namespace R = ue_wrap::reflection;
R::InstanceOffset slots[] = {R::InstanceOffset(L"b1"), R::InstanceOffset(L"b2"),
                             R::InstanceOffset(L"b3"), R::InstanceOffset(L"b4")};
R::InstanceOffset plugged{L"plugged"};
R::InstanceOffset lookingAt{L"lookingAt"};
R::InstanceOffset energy{L"energy"};

template <typename T>
T* Field(void* actor, R::InstanceOffset& field) {
    const int32_t offset = field.Of(actor);
    return offset < 0 ? nullptr : reinterpret_cast<T*>(static_cast<uint8_t*>(actor) + offset);
}

}  // namespace

bool IsCharger(void* actor) {
    return actor && R::IsLive(actor) && R::NameEquals(R::NameOf(R::ClassOf(actor)), L"prop_batteryCharger_C");
}

bool Read(void* actor, State& state) {
    if (!IsCharger(actor)) return false;
    int32_t powerOffset = -1;
    uint8_t powerMask = 0;
    if (!R::FindBoolProperty(R::ClassOf(actor), L"powered", powerOffset, powerMask)) return false;
    for (int i = 0; i < kSlots; ++i) {
        const float* value = Field<float>(actor, slots[i]);
        if (!value) return false;
        state.charge[i] = *value;
    }
    state.powered = (static_cast<uint8_t*>(actor)[powerOffset] & powerMask) != 0;
    return true;
}

bool Apply(void* actor, const State& state) {
    State before;
    if (!Read(actor, before)) return false;
    const bool changed = before.charge != state.charge || before.powered != state.powered;
    auto* count = Field<int32_t>(actor, plugged);
    int32_t powerOffset = -1;
    uint8_t powerMask = 0;
    if (!count || !R::FindBoolProperty(R::ClassOf(actor), L"powered", powerOffset, powerMask)) return false;
    ParamFrame upd(R::FindDispatchFunctionCached(R::ClassOf(actor), L"upd"));
    if (changed && !upd.valid()) return false;
    *count = 0;
    for (int i = 0; i < kSlots; ++i) {
        *Field<float>(actor, slots[i]) = state.charge[i];
        *count += state.charge[i] >= 0.f;
    }
    auto& flags = static_cast<uint8_t*>(actor)[powerOffset];
    flags = state.powered ? flags | powerMask : flags & ~powerMask;
    return !changed || Call(actor, upd);
}

int ViewedSlot(void* actor) {
    if (!IsCharger(actor)) return -1;
    const auto* slot = Field<int32_t>(actor, lookingAt);
    return slot && *slot >= 0 && *slot < kSlots ? *slot : -1;
}

void* HeldAccumulator(void* player, float& charge) {
    engine::MainPlayerGrabState grab{};
    if (!engine::ReadMainPlayerGrabState(player, grab) || !grab.holdingActor || !R::IsLive(grab.holdingActor) ||
        !R::NameEquals(R::NameOf(R::ClassOf(grab.holdingActor)), L"prop_batts_acc_C")) return nullptr;
    const auto* value = Field<float>(grab.holdingActor, energy);
    if (!value) return nullptr;
    charge = *value;
    return grab.holdingActor;
}

bool UseSlot(void* actor, void* player, int slot) {
    if (!IsCharger(actor) || !player || !R::IsLive(player) || slot < 0 || slot >= kSlots) return false;
    auto* selected = Field<int32_t>(actor, lookingAt);
    ParamFrame putIn(R::FindDispatchFunctionCached(R::ClassOf(actor), L"putIn"));
    if (!selected || !putIn.valid() || !putIn.Set<void*>(L"InputPin", player)) return false;
    const int32_t before = *selected;
    *selected = slot;
    const bool called = Call(actor, putIn);
    *selected = before;
    return called;
}

}  // namespace ue_wrap::battery_charger
