#pragma once

#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/types.h"
#include "ue_wrap/devices/atv_driver_grips.h"

#include <chrono>

namespace ue_wrap::atv_passenger {

// The local player's capsule follows the ATV's root. The ride holds the
// capsule's collision and movement tick until the passenger dismounts.
struct Ride {
    CachedObjRef pawn;
    CachedObjRef vehicle;
    CachedObjRef movement;
    bool collisionWasEnabled = false;
};

bool RearSpaceFree(void* vehicle);
bool CanBoard(void* pawn, void* vehicle);
bool Board(Ride& ride, void* pawn, void* vehicle);
bool Follow(const Ride& ride);
void Leave(Ride& ride);

// The capsule pose for a passenger puppet on this machine's copy of the ATV.
bool ReadRearPose(void* vehicle, FVector& position, FRotator& rotation);
void SetDisplayCrouched(void* puppet, bool crouched);

// The existing Omega ATV pose is played through the puppet's own animation slot.
struct RiderAnimation {
    struct Layer {
        CachedObjRef instance;
        CachedObjRef montage;
    } layers[2];
    CachedObjRef body;
    CachedObjRef visible;
    FVector originalLocation{};
    std::chrono::steady_clock::time_point started{};
    bool aligned = false;
    DriverGrips grips;
};

bool StartAnimation(RiderAnimation& animation, void* puppet);
bool AlignAnimation(RiderAnimation& animation, void* vehicle, bool rearSeat);
void StopAnimation(RiderAnimation& animation);
bool ReadDriverPose(void* vehicle, FVector& position, FRotator& rotation);

}  // namespace ue_wrap::atv_passenger
