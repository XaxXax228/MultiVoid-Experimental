#include "ue_wrap/devices/atv_passenger.h"

#include "ue_wrap/actors/puppet.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/trace.h"
#include "ue_wrap/core/component_calls.h"
#include "ue_wrap/devices/atv.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/engine/engine_bones.h"
#include "ue_wrap/engine/engine_mainplayer.h"
#include "ue_wrap/engine/engine_component.h"

#include <cmath>

namespace ue_wrap::atv_passenger {
namespace {

namespace E = ue_wrap::engine;
namespace R = ue_wrap::reflection;

constexpr float kRearOffsetCm = -84.f; // stock rear axle is at X=-70, the driver's centre at X=-25
constexpr float kSeatHeightCm = 90.f;  // stock player's capsule centre on the rig
constexpr float kReachCm = 250.f;
constexpr float kSeatBlendSeconds = .15f;

FVector SeatPoint(const FVector& origin, const FRotator& rotation, float forwardCm, float upCm) {
    constexpr float deg = 0.01745329252f;
    const float p = rotation.Pitch * deg, y = rotation.Yaw * deg, r = rotation.Roll * deg;
    const float cp = std::cos(p), sp = std::sin(p);
    const float cy = std::cos(y), sy = std::sin(y);
    const float cr = std::cos(r), sr = std::sin(r);
    const FVector forward{cp * cy, cp * sy, sp};
    const FVector up{-sr * sy - cr * sp * cy, sr * cy - cr * sp * sy, cr * cp};
    return {
        origin.X + forwardCm * forward.X + upCm * up.X,
        origin.Y + forwardCm * forward.Y + upCm * up.Y,
        origin.Z + forwardCm * forward.Z + upCm * up.Z,
    };
}

bool SetMeshLocation(void* mesh, const wchar_t* function, const FVector& location) {
    ParamFrame frame(R::FindDispatchFunctionCached(R::ClassOf(mesh), function));
    return frame.valid() && frame.Set<FVector>(L"NewLocation", location) &&
           frame.Set<bool>(L"bSweep", false) && frame.Set<bool>(L"bTeleport", true) && Call(mesh, frame);
}

void* ObjectProperty(void* object, const wchar_t* name) {
    if (!object || !R::IsLive(object)) return nullptr;
    const int32_t offset = R::FindPropertyOffset(R::ClassOf(object), name);
    if (offset < 0) return nullptr;
    void* value = *reinterpret_cast<void**>(static_cast<uint8_t*>(object) + offset);
    return R::IsLive(value) ? value : nullptr;
}

bool ReadCollision(void* pawn, bool& enabled) {
    static void* fn = nullptr;
    if (!fn) fn = R::FindFunction(R::FindClass(L"Actor"), L"GetActorEnableCollision");
    ParamFrame frame(fn);
    if (!frame.valid() || !Call(pawn, frame)) return false;
    enabled = frame.Get<bool>(L"ReturnValue");
    return true;
}

bool LiveOnFoot(void* pawn) {
    if (ObjectProperty(pawn, L"ladder")) return false;
    void* sitting = nullptr;
    bool ragdoll = false, dead = false;
    return E::ReadMainPlayerRagdollState(pawn, ragdoll, dead) && !ragdoll && !dead &&
           E::ReadMainPlayerSittingOn(pawn, sitting) && !sitting &&
           !puppet::ReadCharacterIsFalling(pawn);
}

bool BoardFailed(const char* reason) {
    UE_LOGI("atv_passenger: boarding stopped at %s", reason);
    return false;
}

bool ReachableSeat(void* pawn, void* vehicle, const FVector& seat) {
    FVector from{};
    if (!E::TryGetActorLocation(pawn, from)) return false;
    constexpr uint8_t types[]{0, 1};
    void* ignored[]{vehicle};
    trace::Hit hit{};
    return trace::LineHitForObjects(pawn, from, seat, types, 2, ignored, 1, &hit) && !hit.blocked;
}

void StepAway(void* pawn, void* vehicle) {
    FVector from{};
    FRotator heading{};
    if (!vehicle || !E::TryGetActorLocation(pawn, from) || !E::TryGetActorRotation(vehicle, heading)) return;
    const float yaw = heading.Yaw * 0.01745329252f;
    const float rightX = -std::sin(yaw), rightY = std::cos(yaw);
    const FRotator upright{0.f, heading.Yaw, 0.f};
    for (float side : {165.f, -165.f}) {
        const FVector target{from.X + side * rightX, from.Y + side * rightY, from.Z + 22.f};
        if (ReachableSeat(pawn, vehicle, target) && E::TeleportTo(pawn, target, upright)) return;
    }
    const FVector rear{from.X - 155.f * rightY, from.Y + 155.f * rightX, from.Z + 22.f};
    if (ReachableSeat(pawn, vehicle, rear)) E::TeleportTo(pawn, rear, upright);
}

void* StartSeatMontage(void* mesh, void* clip, const R::FName& slot, RiderAnimation::Layer& layer) {
    void* meshAsset = puppet::GetComponentSkeletalMeshAsset(mesh);
    void* skeleton = ObjectProperty(clip, L"Skeleton");
    if (!skeleton || ObjectProperty(meshAsset, L"Skeleton") != skeleton) return nullptr;

    void* instance = ObjectProperty(mesh, L"AnimScriptInstance");
    if (!instance) return nullptr;
    const auto name = R::ClassNameOf(instance);
    // These stock AnimBPs have a DefaultSlot node. A custom graph may omit that node.
    if (name != L"AnimBlueprint_kerfurOmega_regular_C" &&
        name != L"kerfurOmegaV1_Skeleton_AnimBlueprint3_C") return nullptr;

    void* animClass = R::FindClass(L"AnimInstance");
    ParamFrame active(R::FindFunction(animClass, L"GetCurrentActiveMontage"));
    if (!active.valid() || !Call(instance, active) || active.Get<void*>(L"ReturnValue")) return nullptr;

    ParamFrame play(R::FindFunction(animClass, L"PlaySlotAnimationAsDynamicMontage"));
    if (!play.valid() || !play.Set<void*>(L"Asset", clip) ||
        !play.Set<R::FName>(L"SlotNodeName", slot) ||
        !play.Set<float>(L"BlendInTime", kSeatBlendSeconds) ||
        !play.Set<float>(L"BlendOutTime", .15f) ||
        !play.Set<float>(L"InPlayRate", 1.f) ||
        !play.Set<int32_t>(L"LoopCount", 1000000) ||
        !play.Set<float>(L"BlendOutTriggerTime", -1.f) ||
        !Call(instance, play)) return nullptr;
    // The vanilla sequence is a two-frame pose. The stop edge controls its lifetime.
    void* montage = play.Get<void*>(L"ReturnValue");
    if (!R::IsLive(montage)) return nullptr;
    layer.instance.Set(instance);
    layer.montage.Set(montage);
    return montage;
}

void* OmegaSeatClip() {
    static CachedObjRef cached;
    if (void* clip = cached.Get()) return clip;
    void* clip = asset_load::LoadObjectByPath(
        L"/Game/meshes/kerfurAnthro/sk/anim/kerfurOmegaV1_sitOnAtv.kerfurOmegaV1_sitOnAtv");
    if (clip && R::ClassNameOf(clip) == L"AnimSequence") {
        cached.Set(clip);
        return clip;
    }
    return nullptr;
}

}  // namespace

bool ReadRearPose(void* vehicle, FVector& position, FRotator& rotation) {
    FVector origin{};
    if (!atv::GetRootTransform(vehicle, origin, rotation)) return false;
    position = SeatPoint(origin, rotation, kRearOffsetCm, kSeatHeightCm);
    return true;
}

bool RearSpaceFree(void* vehicle) {
    return R::IsLive(vehicle) && !ObjectProperty(vehicle, L"sittingKerfuro");
}

bool CanBoard(void* pawn, void* vehicle) {
    if (!pawn || !RearSpaceFree(vehicle) || !LiveOnFoot(pawn)) return false;
    FVector body{}, rear{};
    FRotator rotation{};
    if (!E::TryGetActorLocation(pawn, body) || !ReadRearPose(vehicle, rear, rotation)) return false;
    const float x = body.X - rear.X, y = body.Y - rear.Y, z = body.Z - rear.Z;
    return x*x + y*y + z*z <= kReachCm*kReachCm;
}

bool Board(Ride& ride, void* pawn, void* vehicle) {
    if (!CanBoard(pawn, vehicle)) return BoardFailed("eligibility");
    void* movement = E::GetCharacterMovementComponent(pawn);
    void* parent = nullptr;
    FVector seat{};
    FRotator rotation{};
    bool hadCollision = false;
    if (!E::GetAttachParentActor(pawn, parent) || parent || !ReadRearPose(vehicle, seat, rotation) ||
        !ReadCollision(pawn, hadCollision) || !movement || !E::IsComponentTickEnabled(movement))
        return BoardFailed("seat setup");
    if (!ReachableSeat(pawn, vehicle, seat)) return BoardFailed("seat reach");

    // Suspend the capsule's own movement. A passenger follows the replicated rig
    // without adding a physics body to its constraints or changing possession.
    if (!E::SetActorEnableCollision(pawn, false) || !E::SetComponentTickEnabled(movement, false) ||
        !E::SetActorLocation(pawn, seat)) {
        E::SetComponentTickEnabled(movement, true);
        E::SetActorEnableCollision(pawn, hadCollision);
        return BoardFailed("passenger placement");
    }
    ride.pawn.Set(pawn);
    ride.vehicle.Set(vehicle);
    ride.movement.Set(movement);
    ride.collisionWasEnabled = hadCollision;
    return true;
}

bool Follow(const Ride& ride) {
    void* pawn = ride.pawn.Get();
    void* vehicle = ride.vehicle.Get();
    void* parent = nullptr;
    bool ragdoll = false, dead = false;
    if (!pawn || !vehicle || !E::ReadMainPlayerRagdollState(pawn, ragdoll, dead) || ragdoll || dead ||
        !E::GetAttachParentActor(pawn, parent) || parent) return false;

    FVector position{}, target{};
    FRotator rotation{};
    if (!E::TryGetActorLocation(pawn, position) || !ReadRearPose(vehicle, target, rotation)) return false;
    const float x = position.X - target.X, y = position.Y - target.Y, z = position.Z - target.Z;
    return x*x + y*y + z*z < 0.25f || E::SetActorLocation(pawn, target);
}

void Leave(Ride& ride) {
    void* pawn = ride.pawn.Get();
    void* vehicle = ride.vehicle.Get();
    if (void* movement = ride.movement.Get()) {
        component_calls::CallParamlessNamed(movement, L"StopMovementImmediately");
        E::SetComponentTickEnabled(movement, true);
    }
    if (pawn) {
        E::SetActorEnableCollision(pawn, ride.collisionWasEnabled);
        bool ragdoll = false, dead = false;
        void* parent = nullptr;
        if (E::ReadMainPlayerRagdollState(pawn, ragdoll, dead) && !ragdoll && !dead &&
            E::GetAttachParentActor(pawn, parent) && !parent)
            StepAway(pawn, vehicle);
    }
    ride = {};
}

void SetDisplayCrouched(void* puppet, bool crouched) {
    static int32_t offset = -1;
    static uint8_t mask = 0;
    if (offset < 0 && !R::FindBoolProperty(R::ClassOf(puppet), L"bIsCrouched", offset, mask)) return;
    uint8_t& value = static_cast<uint8_t*>(puppet)[offset];
    if (crouched) value |= mask;
    else value &= static_cast<uint8_t>(~mask);
}

bool StartAnimation(RiderAnimation& animation, void* pawn) {
    void* clip = OmegaSeatClip();
    if (!clip) return false;
    const R::FName slot = fname_utils::StringToFName(L"DefaultSlot");
    if (slot.ComparisonIndex == 0) return false;
    void* visible = puppet::GetMeshPlayerVisibleComponent(pawn);
    void* body = puppet::GetNativeBodyMeshComponent(pawn);
    if (!body || !visible) return false;
    if (!StartSeatMontage(visible, clip, slot, animation.layers[0])) return false;
    if (body != visible && !StartSeatMontage(body, clip, slot, animation.layers[1])) {
        StopAnimation(animation);
        return false;
    }
    // Both meshes contribute to one puppet. The visible mesh is attached to the native body.
    animation.body.Set(body);
    animation.visible.Set(visible);
    animation.originalLocation = E::GetComponentRelativeLocation(body);
    animation.started = std::chrono::steady_clock::now();
    return true;
}

bool AlignAnimation(RiderAnimation& animation, void* vehicle, bool rearSeat) {
    void* body = animation.body.Get();
    void* visible = animation.visible.Get();
    if (!body || !visible || !animation.layers[0].montage.Get() ||
        (body != visible && !animation.layers[1].montage.Get())) return false;
    if (animation.aligned) return true;
    const auto elapsed = std::chrono::steady_clock::now() - animation.started;
    // Sample after the blend and its subsequent skeletal updates. The child refreshes bones
    // even off screen, so alignment does not depend on the observer already looking at the ATV.
    if (elapsed < std::chrono::milliseconds(300)) return true;

    FVector origin{}, mesh{}, pelvis{};
    FRotator rotation{};
    if (!atv::GetRootTransform(vehicle, origin, rotation) || !E::TryGetComponentLocation(body, mesh) ||
        !E::GetBoneWorldLocationByName(visible, L"pelvis", pelvis)) return false;

    // The seat pose raises the pelvis roughly 189 cm above the mesh origin. A short offset
    // means the seating pose has yet to evaluate or the socket lookup returned the mesh origin.
    const FVector hipOffset{pelvis.X - mesh.X, pelvis.Y - mesh.Y, pelvis.Z - mesh.Z};
    if (hipOffset.X * hipOffset.X + hipOffset.Y * hipOffset.Y + hipOffset.Z * hipOffset.Z < 180.f * 180.f)
        return elapsed < std::chrono::milliseconds(900);

    // The front saddle is 69.4 cm above the newAtv_body origin and the rear rack bars are at 60.2.
    // In the stock pose the pelvis sits 8 cm behind and 20 cm above the model's contact patch.
    const float contactX = rearSeat ? kRearOffsetCm : -25.f;
    const float contactZ = rearSeat ? 60.2f : 69.4f;
    const FVector target = SeatPoint(origin, rotation, contactX - 8.f, contactZ + 20.f);
    const FVector corrected{target.X - hipOffset.X, target.Y - hipOffset.Y, target.Z - hipOffset.Z};
    // A world-location write computes a relative offset once. The puppet root already follows
    // the ATV, so the body and its child retain this correction while the vehicle turns and tilts.
    animation.aligned = SetMeshLocation(body, L"K2_SetWorldLocation", corrected);
    return animation.aligned;
}

void StopAnimation(RiderAnimation& animation) {
    StopDriverGrips(animation.grips);
    for (auto& layer : animation.layers) {
        void* instance = layer.instance.Get();
        void* montage = layer.montage.Get();
        if (instance && montage) {
            ParamFrame stop(R::FindFunction(R::FindClass(L"AnimInstance"), L"Montage_Stop"));
            // End the pose with its visual offset so a dismount cannot briefly float backwards.
            if (stop.valid() && stop.Set<float>(L"InBlendOutTime", 0.f) &&
                stop.Set<void*>(L"Montage", montage)) Call(instance, stop);
        }
    }
    if (void* body = animation.body.Get(); body && animation.aligned)
        SetMeshLocation(body, L"K2_SetRelativeLocation", animation.originalLocation);
    animation = {};
}

bool ReadDriverPose(void* vehicle, FVector& position, FRotator& rotation) {
    void* anchor = ObjectProperty(vehicle, L"playerHit");
    return anchor && E::TryGetComponentLocation(anchor, position) &&
           E::TryGetActorRotation(vehicle, rotation);
}

}  // namespace ue_wrap::atv_passenger
