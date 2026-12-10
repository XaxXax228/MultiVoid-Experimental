#pragma once

#include "ue_wrap/core/cached_obj_ref.h"

#include <chrono>

namespace ue_wrap::atv_passenger {

struct DriverGrips {
    CachedObjRef pawn, source, renderer, anim, pose;
    std::chrono::steady_clock::time_point started{}, nextUpdate{};
    int32_t removeArmsOffset = -1;
    uint8_t removeArmsMask = 0;
    bool removedArms = false;
    bool hidSource = false;
    bool disabled = false;
};

void UpdateDriverGrips(DriverGrips& grips, void* pawn, void* vehicle, void* body, void* visible);
void StopDriverGrips(DriverGrips& grips);

}  // namespace ue_wrap::atv_passenger
