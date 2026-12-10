#include "ue_wrap/devices/atv_driver_grips.h"

#include "ue_wrap/actors/puppet.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/types.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/engine/engine_component.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace ue_wrap::atv_passenger {
namespace {

namespace E = ue_wrap::engine;
namespace R = ue_wrap::reflection;
using Clock = std::chrono::steady_clock;

// Grip centers measured from the stock cq_handle mesh in component space.
constexpr std::array<FVector, 2> kGripPoints{{{-7.1f, -35.3f, 12.6f}, {-7.1f, 35.3f, 12.6f}}};
constexpr float kWristToGripCm = 6.f;
constexpr auto kBadFrameGrace = std::chrono::milliseconds(250);

struct ArmLengths { float upper = 0.f, forearm = 0.f, reach = 0.f; };

FVector operator+(FVector a, FVector b) { return {a.X + b.X, a.Y + b.Y, a.Z + b.Z}; }
FVector operator-(FVector a, FVector b) { return {a.X - b.X, a.Y - b.Y, a.Z - b.Z}; }
FVector operator*(FVector v, float s) { return {v.X * s, v.Y * s, v.Z * s}; }
float Dot(FVector a, FVector b) { return a.X * b.X + a.Y * b.Y + a.Z * b.Z; }
FVector Cross(FVector a, FVector b) {
    return {a.Y * b.Z - a.Z * b.Y, a.Z * b.X - a.X * b.Z, a.X * b.Y - a.Y * b.X};
}
float Length(FVector v) { return std::sqrt(Dot(v, v)); }
FVector Unit(FVector v) { const float n = Length(v); return n > .001f ? v * (1.f / n) : FVector{}; }
FVector Location(const FTransform& t) { return {t.TX, t.TY, t.TZ}; }
FVector RotationVector(const FTransform& t) { return {t.RotX, t.RotY, t.RotZ}; }

FVector Rotate(const FTransform& t, FVector v) {
    const FVector q = RotationVector(t);
    const FVector twiceCross = Cross(q, v) * 2.f;
    return v + twiceCross * t.RotW + Cross(q, twiceCross);
}

FVector TransformPoint(const FTransform& t, FVector v) {
    return Location(t) + Rotate(t, {v.X * t.SX, v.Y * t.SY, v.Z * t.SZ});
}

void Swing(FTransform& bone, FVector oldDirection, FVector newDirection) {
    const FVector a = Unit(oldDirection), b = Unit(newDirection);
    float w = 1.f + std::clamp(Dot(a, b), -1.f, 1.f);
    FVector axis = Cross(a, b);
    if (w < .001f) {
        axis = Cross(a, std::abs(a.Z) < .7f ? FVector{0.f, 0.f, 1.f} : FVector{1.f, 0.f, 0.f});
        w = 0.f;
    }
    const float inv = 1.f / std::sqrt(Dot(axis, axis) + w * w);
    axis = axis * inv;
    w *= inv;
    const FVector q = RotationVector(bone);
    const FVector rotated = q * w + axis * bone.RotW + Cross(axis, q);
    bone.RotW = w * bone.RotW - Dot(axis, q);
    bone.RotX = rotated.X;
    bone.RotY = rotated.Y;
    bone.RotZ = rotated.Z;
}

bool SolveArm(std::array<FTransform, 4>& bones, FVector grip, FVector pole, ArmLengths& lengths) {
    const FVector shoulder = Location(bones[0]);
    const FVector oldUpper = Location(bones[1]) - shoulder;
    const FVector oldForearm = Location(bones[2]) - Location(bones[1]);
    const FVector oldPalm = Location(bones[3]) - Location(bones[2]);
    const float upper = Length(oldUpper), forearm = Length(oldForearm);
    const float reach = Length(grip - shoulder);
    lengths = {upper, forearm, reach};
    // A mirror correction can briefly put a grip outside anatomical reach. Keep the elbow
    // and wrist clamped at the limb's actual length; reject only a target far outside the rig.
    if (!(upper > 10.f && upper < 70.f && forearm > 10.f && forearm < 70.f &&
          reach > 10.f && reach < 250.f && Length(oldPalm) > .5f)) return false;

    const FVector aim = (grip - shoulder) * (1.f / reach);
    const float extension = std::clamp(reach - kWristToGripCm,
                                       std::abs(upper - forearm) + .1f, upper + forearm - .1f);
    const float along = (upper * upper + extension * extension - forearm * forearm) / (2.f * extension);
    FVector bend = Unit(pole - aim * Dot(pole, aim));
    if (Dot(bend, bend) < .5f) bend = Unit(oldUpper - aim * Dot(oldUpper, aim));
    if (Dot(bend, bend) < .5f) return false;
    const FVector elbow = shoulder + aim * along + bend * std::sqrt(std::max(0.f, upper * upper - along * along));
    const FVector wrist = shoulder + aim * extension;

    Swing(bones[0], oldUpper, elbow - shoulder);
    Swing(bones[1], oldForearm, wrist - elbow);
    Swing(bones[2], oldPalm, grip - wrist);
    bones[1].TX = elbow.X; bones[1].TY = elbow.Y; bones[1].TZ = elbow.Z;
    bones[2].TX = wrist.X; bones[2].TY = wrist.Y; bones[2].TZ = wrist.Z;
    return true;
}

void* Function(void* object, const wchar_t* name) {
    return R::FindDispatchFunctionCached(R::ClassOf(object), name);
}

bool ComponentTransform(void* component, FTransform& out) {
    ParamFrame frame(Function(component, L"K2_GetComponentToWorld"));
    return frame.valid() && Call(component, frame) && frame.GetRaw(L"ReturnValue", &out, sizeof(out));
}

struct WeakObject { int32_t index, serial; };

void* MasterPose(void* body, int32_t offset) {
    const auto& weak = *reinterpret_cast<WeakObject*>(static_cast<uint8_t*>(body) + offset);
    return R::ResolveWeakObject(weak.index, weak.serial);
}

bool BindPose(void* body, void* pose) {
    ParamFrame frame(Function(body, L"SetMasterPoseComponent"));
    return frame.valid() && frame.Set<void*>(L"NewMasterBoneComponent", pose) &&
           frame.Set<bool>(L"bForceUpdate", true) && Call(body, frame);
}

bool SetVisible(void* mesh, bool visible) {
    // The animation source is a child of the rendered body. Only its render flag changes.
    ParamFrame frame(Function(mesh, L"SetVisibility"));
    return frame.valid() && frame.Set<bool>(L"bNewVisibility", visible) &&
           frame.Set<bool>(L"bPropagateToChildren", false) && Call(mesh, frame);
}

void RemoveArms(void* anim, const DriverGrips& grips, bool remove) {
    auto& byte = static_cast<uint8_t*>(anim)[grips.removeArmsOffset];
    if (remove) byte |= grips.removeArmsMask;
    else byte &= static_cast<uint8_t>(~grips.removeArmsMask);
}

void* MakePose(void* pawn, void* asset) {
    void* cls = R::FindClass(L"PoseableMeshComponent");
    if (!cls) return nullptr;
    ParamFrame add(Function(pawn, L"AddComponentByClass"));
    const FTransform transform{};
    if (!add.valid() || !add.Set<void*>(L"Class", cls) ||
        !add.Set<bool>(L"bManualAttachment", true) || !add.Set<bool>(L"bDeferredFinish", false) ||
        !add.SetRaw(L"RelativeTransform", &transform, sizeof(transform)) || !Call(pawn, add)) return nullptr;
    void* pose = add.Get<void*>(L"ReturnValue");
    if (!pose) return nullptr;
    if (!E::SetComponentVisible(pose, false, false) || !E::SetComponentCollisionEnabled(pose, 0) ||
        !E::SetSkeletalMesh(pose, asset)) {
        E::DestroyComponent(pose, pawn);
        return nullptr;
    }
    return pose;
}

bool ReadArm(void* source, const std::array<R::FName, 4>& names, std::array<FTransform, 4>& bones) {
    void* get = Function(source, L"GetSocketTransform");
    for (size_t n = 0; n < names.size(); ++n) {
        ParamFrame frame(get);
        if (!frame.valid() || !frame.Set<R::FName>(L"InSocketName", names[n]) ||
            !frame.Set<uint8_t>(L"TransformSpace", 0) || !Call(source, frame) ||
            !frame.GetRaw(L"ReturnValue", &bones[n], sizeof(FTransform))) return false;
    }
    return true;
}

bool WritePose(void* pose, void* source, const FTransform& meshTransform,
               const std::array<std::array<R::FName, 4>, 2>& names,
               const std::array<std::array<FTransform, 4>, 2>& bones) {
    if (!E::IsComponentTickEnabled(source)) return false;
    // Source socket transforms were verified first. Copying an unregistered component whose
    // skeleton pose has already been torn down can assert inside UE 4.27 (UE-184300).
    ParamFrame transform(Function(pose, L"K2_SetWorldTransform"));
    ParamFrame copy(Function(pose, L"CopyPoseFromSkeletalComponent"));
    if (!transform.valid() || !transform.SetRaw(L"NewTransform", &meshTransform, sizeof(meshTransform)) ||
        !transform.Set<bool>(L"bSweep", false) || !transform.Set<bool>(L"bTeleport", true) ||
        !Call(pose, transform) || !copy.valid() || !copy.Set<void*>(L"InComponentToCopy", source) ||
        !Call(pose, copy)) return false;
    void* set = Function(pose, L"SetBoneTransformByName");
    for (size_t arm = 0; arm < bones.size(); ++arm) {
        for (size_t n = 0; n < 3; ++n) {
            ParamFrame frame(set);
            if (!frame.valid() || !frame.Set<R::FName>(L"BoneName", names[arm][n]) ||
                !frame.SetRaw(L"InTransform", &bones[arm][n], sizeof(FTransform)) ||
                !frame.Set<uint8_t>(L"BoneSpace", 0) || !Call(pose, frame)) return false;
        }
    }
    return true;
}

bool StartSource(DriverGrips& grips, void* pawn, void* body, void* source) {
    if (!pawn || !body || !source || source == body) return false;
    static R::InstanceOffset masterOffset{L"MasterPoseComponent"};
    static R::InstanceOffset animOffset{L"AnimScriptInstance"};
    const auto master = masterOffset.Of(body);
    const auto animField = animOffset.Of(source);
    if (master < 0 || animField < 0 || MasterPose(body, master)) return false;
    void* anim = *reinterpret_cast<void**>(static_cast<uint8_t*>(source) + animField);
    if (!R::IsLive(anim) || !R::FindBoolProperty(R::ClassOf(anim), L"removeArms",
                                                grips.removeArmsOffset, grips.removeArmsMask)) return false;
    grips.pawn.Set(pawn);
    grips.source.Set(source);
    grips.renderer.Set(body);
    grips.anim.Set(anim);
    grips.removedArms = (static_cast<uint8_t*>(anim)[grips.removeArmsOffset] & grips.removeArmsMask) != 0;
    grips.started = Clock::now();
    RemoveArms(anim, grips, false);
    return true;
}

bool BadFrame(const DriverGrips& grips, Clock::time_point now, const char* reason,
              const char*& failure, const ArmLengths* lengths = nullptr) {
    // Do not change the renderer for a transient sample. Its last good pose is in mesh space,
    // so the arms still move with the vehicle while the next skeletal evaluation catches up.
    const auto grace = grips.pose.Raw() ? kBadFrameGrace : std::chrono::milliseconds(500);
    if (now - grips.started < grace) return true;
    if (lengths) UE_LOGI("atv_driver_grips: invalid arm sample upper=%.1f forearm=%.1f reach=%.1f",
                         lengths->upper, lengths->forearm, lengths->reach);
    failure = reason;
    return false;
}

bool UpdatePose(DriverGrips& grips, void* vehicle, const char*& failure) {
    void* source = grips.source.Get();
    void* body = grips.renderer.Get();
    void* pawn = grips.pawn.Get();
    void* anim = grips.anim.Get();
    if (!source || !body || !pawn || !anim) {
        failure = "driver mesh or animation instance changed";
        return false;
    }
    void* pose = grips.pose.Get();
    if (!pose && grips.pose.Raw()) {
        failure = "pose component disappeared";
        return false;
    }
    RemoveArms(anim, grips, false);
    const auto now = Clock::now();
    if ((!pose && now - grips.started < std::chrono::milliseconds(90)) || now < grips.nextUpdate) return true;
    grips.nextUpdate = now + std::chrono::milliseconds(16);

    static R::InstanceOffset barOffset{L"cq_handle"};
    const int32_t offset = barOffset.Of(vehicle);
    void* bar = offset < 0 ? nullptr : *reinterpret_cast<void**>(static_cast<uint8_t*>(vehicle) + offset);
    if (!R::IsLive(bar)) {
        failure = "handlebar component missing";
        return false;
    }
    FTransform handle{}, mesh{};
    if (!ComponentTransform(bar, handle) || !ComponentTransform(source, mesh))
        return BadFrame(grips, now, "unreadable component transform", failure);
    const FVector targets[]{TransformPoint(handle, kGripPoints[0]), TransformPoint(handle, kGripPoints[1])};
    const FVector right = Unit(targets[1] - targets[0]);
    const FVector down = Rotate(mesh, {0.f, 0.f, -.8f});

    static const std::array<std::array<R::FName, 4>, 2> names{{
        {fname_utils::StringToFName(L"upperarm_L"), fname_utils::StringToFName(L"forearm_L"),
         fname_utils::StringToFName(L"hand_L"), fname_utils::StringToFName(L"finger_3_1_L")},
        {fname_utils::StringToFName(L"upperarm_R"), fname_utils::StringToFName(L"forearm_R"),
         fname_utils::StringToFName(L"hand_R"), fname_utils::StringToFName(L"finger_3_1_R")},
    }};
    std::array<std::array<FTransform, 4>, 2> bones{};
    for (size_t arm = 0; arm < bones.size(); ++arm) {
        if (!ReadArm(source, names[arm], bones[arm]))
            return BadFrame(grips, now, "unreadable arm transform", failure);
        ArmLengths lengths;
        if (!SolveArm(bones[arm], targets[arm], down + right * (arm == 0 ? -1.f : 1.f), lengths))
            return BadFrame(grips, now, arm == 0 ? "invalid left arm sample" : "invalid right arm sample",
                            failure, &lengths);
    }

    if (pose) {
        if (!WritePose(pose, source, mesh, names, bones)) {
            failure = "pose write failed";
            return false;
        }
        grips.started = now;  // the last completed pose, used to bound the bad-frame grace period
        return true;
    }
    void* asset = puppet::GetComponentSkeletalMeshAsset(source);
    if (!asset || asset != puppet::GetComponentSkeletalMeshAsset(body)) {
        failure = "driver meshes differ";
        return false;
    }
    pose = MakePose(pawn, asset);
    if (!pose) {
        failure = "pose component creation failed";
        return false;
    }
    grips.pose.Set(pose);
    if (!WritePose(pose, source, mesh, names, bones) || !BindPose(body, pose)) {
        failure = "initial pose write or bind failed";
        return false;
    }
    ParamFrame sourceVisible(Function(source, L"IsVisible"));
    failure = "source visibility dispatch failed";
    if (!sourceVisible.valid() || !Call(source, sourceVisible)) return false;
    if (sourceVisible.Get<bool>(L"ReturnValue")) {
        if (!SetVisible(source, false)) return false;
        grips.hidSource = true;
    }
    grips.started = now;
    UE_LOGI("atv_driver_grips: bound driver pose for %p", pawn);
    return true;
}

}  // namespace

void UpdateDriverGrips(DriverGrips& grips, void* pawn, void* vehicle, void* body, void* visible) {
    if (grips.disabled) {
        if (grips.started == Clock::time_point{} || Clock::now() < grips.started) return;
        grips.disabled = false;
    }
    const bool wasBound = grips.pose.Raw() != nullptr;
    const char* failure = "driver rig unsupported";
    if ((grips.pawn.Raw() || StartSource(grips, pawn, body, visible)) && UpdatePose(grips, vehicle, failure)) return;
    StopDriverGrips(grips);
    grips.disabled = true;
    // One rebind is allowed after a working pose is lost. A fresh setup that fails stays on
    // the stock pose until the next driver seat edge, so incompatible rigs do not churn.
    if (wasBound) grips.started = Clock::now() + kBadFrameGrace;
    UE_LOGI("atv_driver_grips: stock seated pose retained for %p (%s%s)", pawn, failure,
            wasBound ? "; retrying after cooldown" : "");
}

void StopDriverGrips(DriverGrips& grips) {
    bool detached = true;
    void* pose = grips.pose.Get();
    if (void* body = grips.renderer.Get(); body && grips.pose.Raw()) {
        static R::InstanceOffset masterOffset{L"MasterPoseComponent"};
        const auto offset = masterOffset.Of(body);
        if (offset >= 0 && MasterPose(body, offset) == pose) detached = BindPose(body, nullptr);
    }
    if (detached && pose) {
        if (void* pawn = grips.pawn.Get()) E::DestroyComponent(pose, pawn);
    }
    if (void* anim = grips.anim.Get()) RemoveArms(anim, grips, grips.removedArms);
    if (void* source = grips.source.Get(); source && grips.hidSource) SetVisible(source, true);
    grips = {};
}

}  // namespace ue_wrap::atv_passenger
