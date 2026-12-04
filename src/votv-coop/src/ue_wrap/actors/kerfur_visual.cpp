#include "ue_wrap/actors/kerfur_visual.h"

#include "ue_wrap/actors/kerfur.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/field_io.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/sdk_profile.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_mainplayer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <cwctype>

namespace ue_wrap::kerfur_visual {
namespace {

namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
namespace P = ue_wrap::profile;

constexpr std::array<const wchar_t*, kAccessoryCount> kAccessoryNames{
    L"bucket", L"kerfoacc_pant", L"kerfoacc_jacket", L"kerfoacc_glasses", L"kerfoacc_badge",
    L"kerfoacc_bowtie", L"cone", L"charhat", L"cigp", L"witch_hat", L"krampushat", L"kerfoout_maid",
};

const wchar_t* MontageName(Montage montage) {
    switch (montage) {
    case Montage::Body:      return L"kerfurOmegaV1_Skeleton_Montage";
    case Montage::Subaction: return L"kerfurOmegaV1_subactions_Skeleton_Montage";
    case Montage::Face:      return L"kefrus_face_Skeleton_Montage";
    default:                 return nullptr;
    }
}

void* OmegaClass() {
    static CachedObjRef omega;
    if (!omega.Alive()) omega.Set(R::FindClass(P::name::NpcClass_KerfurOmega));
    return omega.Get();
}

void* OmegaFunction(const wchar_t* name) {
    return R::FindFunction(OmegaClass(), name);
}

void* MontageAsset(Montage montage) {
    static CachedObjRef assets[4];
    const wchar_t* name = MontageName(montage);
    if (!name) return nullptr;
    CachedObjRef& cached = assets[static_cast<uint8_t>(montage)];
    if (!cached.Alive()) cached.Set(R::FindObject(name, L"AnimMontage"));
    return cached.Get();
}

struct AnimFunctions {
    void* active = nullptr;
    void* time = nullptr;
    void* rate = nullptr;
    void* play = nullptr;
    void* stop = nullptr;
    void* setTime = nullptr;
    void* setRate = nullptr;
};

const AnimFunctions& Functions() {
    // UAnimInstance is a native class. All body/face AnimBPs inherit these exact UFunctions.
    static const AnimFunctions functions = [] {
        void* cls = R::FindClass(L"AnimInstance");
        return AnimFunctions{
            R::FindFunction(cls, L"GetCurrentActiveMontage"), R::FindFunction(cls, L"Montage_GetPosition"),
            R::FindFunction(cls, L"Montage_GetPlayRate"), R::FindFunction(cls, L"Montage_Play"),
            R::FindFunction(cls, L"Montage_Stop"), R::FindFunction(cls, L"Montage_SetPosition"),
            R::FindFunction(cls, L"Montage_SetPlayRate"),
        };
    }();
    return functions;
}

void* ObjectFieldAt(void* actor, int32_t off) {
    if (off < 0) return nullptr;
    void* value = *reinterpret_cast<void**>(static_cast<uint8_t*>(actor) + off);
    return (value && R::IsLive(value)) ? value : nullptr;
}

void* BodyMesh(void* actor) {
    void* mesh = *reinterpret_cast<void**>(static_cast<uint8_t*>(actor) + P::off::ACharacter_Mesh);
    return mesh && R::IsLive(mesh) ? mesh : nullptr;
}

void* FaceMesh(void* actor) {
    static R::InstanceOffset faceMesh{L"face"};
    static int32_t faceOff = -2;
    if (faceOff == -2) faceOff = R::FindPropertyOffset(OmegaClass(), L"face");
    void* faceActor = ObjectFieldAt(actor, faceOff);
    return faceActor ? ObjectFieldAt(faceActor, faceMesh.Of(faceActor)) : nullptr;
}

void* AnimInstance(void* mesh) {
    if (!mesh) return nullptr;
    void* anim = *reinterpret_cast<void**>(static_cast<uint8_t*>(mesh) + P::off::USkeletalMesh_AnimScriptInstance);
    return anim && R::IsLive(anim) ? anim : nullptr;
}

float ReadMontageNumber(void* anim, void* fn, void* asset, float fallback) {
    if (!fn) return fallback;
    ParamFrame frame(fn);
    if (!frame.Set<void*>(L"Montage", asset) || !Call(anim, frame)) return fallback;
    return frame.Get<float>(L"ReturnValue");
}

bool ReadMontage(void* anim, bool face, MontageSample& sample) {
    if (!anim) return false;
    const AnimFunctions& fns = Functions();
    if (!fns.active || !fns.time) return false;
    ParamFrame frame(fns.active);
    if (!Call(anim, frame)) return false;
    void* asset = frame.Get<void*>(L"ReturnValue");
    sample = {};
    if (!asset) return true;
    const R::FName name = R::NameOf(asset);
    for (const Montage kind : {Montage::Body, Montage::Subaction, Montage::Face}) {
        if ((kind == Montage::Face) != face || !R::NameEquals(name, MontageName(kind))) continue;
        const float time = ReadMontageNumber(anim, fns.time, asset, -1.f);
        const float rate = ReadMontageNumber(anim, fns.rate, asset, 1.f);
        if (!std::isfinite(time) || time < 0.f || !std::isfinite(rate) || rate <= 0.f) return false;
        sample = {kind, time, rate};
        return true;
    }
    // Other assets are outside this lane (for instance a different-skeleton skin).
    return true;
}

bool PlayMontage(void* mesh, void* anim, void* asset, const MontageSample& sample) {
    ParamFrame frame(Functions().play);
    if (!frame.Set<void*>(L"MontageToPlay", asset) || !frame.Set<float>(L"InPlayRate", sample.rate) ||
        !frame.Set<float>(L"InTimeToStartMontageAt", sample.time) || !frame.Set<bool>(L"bStopAllMontages", true))
        return false;
    E::SetAnimTickAlways(mesh);
    // Install no PlayMontageCallbackProxy delegates. The host alone spawns report disks,
    // repairs equipment and runs other gameplay actions from montage notifications.
    return Call(anim, frame) && frame.Get<float>(L"ReturnValue") > 0.f;
}

void DriveMontage(void* mesh, const MontageSample& wanted, bool face, MontageCursor& cursor) {
    void* anim = AnimInstance(mesh);
    if (!anim) return;
    const int32_t index = R::InternalIndexOf(anim);
    if (cursor.anim != anim || cursor.index != index) cursor = MontageCursor{anim, index, {}};
    if (wanted.montage == Montage::None && cursor.sample.montage == Montage::None) return;
    MontageSample local;
    if (!ReadMontage(anim, face, local)) return;
    const MontageUpdate update = ChooseMontageUpdate(cursor.sample, wanted, local);
    bool applied = true;
    if (update == MontageUpdate::Start) {
        void* asset = MontageAsset(wanted.montage);
        applied = asset && PlayMontage(mesh, anim, asset, wanted);
        if (applied) {
            UE_LOGI("kerfur_visual: started %ls at %.2fs rate %.2f", MontageName(wanted.montage), wanted.time,
                    wanted.rate);
        }
    } else if (update == MontageUpdate::Stop) {
        void* asset = MontageAsset(local.montage);
        ParamFrame frame(Functions().stop);
        applied = asset && frame.Set<void*>(L"Montage", asset) && frame.Set<float>(L"InBlendOutTime", 0.15f) &&
                  Call(anim, frame);
    } else if (update == MontageUpdate::Seek) {
        void* asset = MontageAsset(wanted.montage);
        ParamFrame frame(Functions().setTime);
        applied = asset && frame.Set<void*>(L"Montage", asset) && frame.Set<float>(L"NewPosition", wanted.time) &&
                  Call(anim, frame);
        if (applied && wanted.rate != local.rate) {
            ParamFrame rate(Functions().setRate);
            if (rate.Set<void*>(L"Montage", asset) && rate.Set<float>(L"NewPlayRate", wanted.rate)) Call(anim, rate);
        }
    }
    if (applied) cursor.sample = wanted;
}

struct AnimFields {
    void* cls = nullptr;
    int32_t grab = -1, atv = -1;
    int32_t grabLoc = -1, right = -1;
    uint8_t atvMask = 0;
};

const AnimFields& Fields(void* anim) {
    static AnimFields fields;
    void* cls = R::ClassOf(anim);
    if (cls != fields.cls) {
        fields = {};
        fields.cls = cls;
        fields.grab = R::FindPropertyOffset(cls, L"grabAlpha");
        fields.grabLoc = R::FindPropertyOffset(cls, L"grabLoc");
        fields.right = R::FindPropertyOffset(cls, L"rVec");
        R::FindBoolProperty(cls, L"isOnAtv", fields.atv, fields.atvMask);
    }
    return fields;
}

void DriveGrab(void* actor, void* anim, const AnimFields& fields, float alpha) {
    if (fields.grab < 0) return;
    auto* data = static_cast<uint8_t*>(anim);
    auto& blend = *reinterpret_cast<float*>(data + fields.grab);
    if (alpha <= 0.f) {
        blend = 0.f;
        return;
    }
    if (fields.grabLoc < 0 || fields.right < 0) return;

    // These are the local geometry reads that normally run in the Omega's actor tick.
    // Without them, enabling the AnimBP blend targets the default world origin.
    static const int32_t aOffset = R::FindPropertyOffset(OmegaClass(), L"grabPivot1");
    static const int32_t bOffset = R::FindPropertyOffset(OmegaClass(), L"grabPivot2");
    static const int32_t forwardOffset = R::FindPropertyOffset(OmegaClass(), L"meshForw");
    static void* const rightFunction = R::FindFunction(R::FindClass(L"SceneComponent"), L"GetRightVector");
    void* forward = ObjectFieldAt(actor, forwardOffset);
    FVector a, b;
    if (!forward || !rightFunction || !E::TryGetComponentLocation(ObjectFieldAt(actor, aOffset), a) ||
        !E::TryGetComponentLocation(ObjectFieldAt(actor, bOffset), b)) return;
    ParamFrame right(rightFunction);
    if (!Call(forward, right)) return;
    *reinterpret_cast<FVector*>(data + fields.grabLoc) = {(a.X+b.X)*0.5f, (a.Y+b.Y)*0.5f, (a.Z+b.Z)*0.5f};
    *reinterpret_cast<FVector*>(data + fields.right) = right.Get<FVector>(L"ReturnValue");
    blend = alpha;
}

void WriteBool(void* object, int32_t offset, uint8_t mask, bool value) {
    if (offset < 0 || !mask) return;
    uint8_t& byte = static_cast<uint8_t*>(object)[offset];
    if (value) byte |= mask;
    else byte &= ~mask;
}

field_io::TArrayView* AccessoryArray(void* actor) {
    static CachedObjRef cls;
    static int32_t offset = -1;
    if (!kerfur::IsKerfurActor(actor)) return nullptr;
    if (!cls.Alive()) {
        cls.Set(R::FindClass(P::name::NpcClass_KerfurOmega));
        offset = R::FindPropertyOffset(cls.Get(), L"drip");
    }
    return offset < 0 ? nullptr : reinterpret_cast<field_io::TArrayView*>(static_cast<uint8_t*>(actor) + offset);
}

void RefreshViewer(void* actor) {
    // An open native equipment panel usually rebuilds from upgradeTake's return. A guest's
    // return happens before the host's change, so rebuild after applying the shared list.
    static R::InstanceOffset viewerOffset{L"viewer"};
    if (void* viewer = ObjectFieldAt(actor, viewerOffset.Of(actor))) {
        ParamFrame frame(R::FindFunction(R::ClassOf(viewer), L"genList"));
        if (frame.valid()) Call(viewer, frame);
    }
}

}  // namespace

uint8_t AccessoryId(std::wstring_view name) {
    for (size_t i = 0; i < kAccessoryNames.size(); ++i) {
        const std::wstring_view candidate(kAccessoryNames[i]);
        if (std::equal(name.begin(), name.end(), candidate.begin(), candidate.end(),
                       [](wchar_t a, wchar_t b) { return std::towlower(a) == b; }))
            return static_cast<uint8_t>(i + 1);
    }
    return 0;
}

const wchar_t* AccessoryName(uint8_t row) {
    return row && row <= kAccessoryNames.size() ? kAccessoryNames[row - 1] : nullptr;
}

bool ReadAccessories(void* actor, AccessoryRows& rows) {
    rows = {};
    const auto* array = AccessoryArray(actor);
    if (!array || array->num < 0 || array->num > static_cast<int32_t>(kAccessoryCount) ||
        array->num > array->max || (array->num && !array->data)) return false;
    const auto* names = reinterpret_cast<const R::FName*>(array->data);
    for (int32_t i = 0; i < array->num; ++i) {
        rows[i] = AccessoryId(R::ToString(names[i]));
        if (!rows[i]) return false;
    }
    return ValidAccessoryRows(rows);
}

bool DriveAccessories(void* actor, const AccessoryRows& rows) {
    if (!ValidAccessoryRows(rows)) return false;
    auto* array = AccessoryArray(actor);
    if (!array || !BodyMesh(actor)) return false;
    AccessoryRows current;
    if (ReadAccessories(actor, current) && current == rows) return true;
    ParamFrame update(OmegaFunction(L"updateDrip"));
    if (!update.valid()) return false;

    std::array<R::FName, kAccessoryCount> names{};
    int32_t count = 0;
    for (const uint8_t row : rows) {
        if (!row) break;
        const R::FName name = fname_utils::StringToFName(AccessoryName(row));
        if (!name.ComparisonIndex) return false;
        names[count++] = name;
    }
    uint8_t* storage = nullptr;
    if (count) {
        const size_t size = static_cast<size_t>(count) * sizeof(R::FName);
        storage = static_cast<uint8_t*>(R::EngineAlloc(size));
        if (!storage) return false;
        std::memcpy(storage, names.data(), size);
    }
    const auto old = *array;
    *array = {storage, count, count};
    if (!Call(actor, update)) {
        *array = old;
        if (storage) R::EngineFree(storage);
        return false;
    }
    if (old.data) R::EngineFree(old.data);
    RefreshViewer(actor);
    return true;
}

bool RunEquip(void* actor, void* player, void* held, uint8_t row) {
    const wchar_t* name = AccessoryName(row);
    if (!name || !kerfur::IsKerfurActor(actor) || !player || !R::IsLive(player) || !held || !R::IsLive(held))
        return false;
    const int32_t off = R::FindPropertyOffset(R::ClassOf(player), L"holding_name");
    auto accessory = fname_utils::StringToFName(name);
    ParamFrame frame(OmegaFunction(L"equipItem"));
    E::MainPlayerGrabState hand;
    if (off < 0 || !accessory.ComparisonIndex || !frame.Set<void*>(L"InputPin", player) ||
        !E::ReadMainPlayerGrabState(player, hand) || !E::WriteMainPlayerHoldingActor(player, held)) return false;
    auto* field = reinterpret_cast<R::FName*>(static_cast<uint8_t*>(player) + off);
    const int32_t heldIndex = R::InternalIndexOf(held);
    const auto previous = *field;
    *field = accessory;
    const bool ran = Call(actor, frame);
    *field = previous;
    E::WriteMainPlayerHoldingActor(player, hand.holdingActor == held && !R::IsLiveByIndex(held, heldIndex)
                                              ? nullptr : hand.holdingActor);
    return ran;
}

bool RunUnequip(void* actor, uint8_t row) {
    const wchar_t* name = AccessoryName(row);
    if (!name || !kerfur::IsKerfurActor(actor)) return false;
    ParamFrame frame(OmegaFunction(L"unequipItem"));
    const int32_t size = static_cast<int32_t>(std::wcslen(name)) + 1;
    const struct { const wchar_t* data; int32_t num; int32_t max; } input{name, size, size};
    if (!frame.SetRaw(L"InputPin", &input, sizeof(input)) || !Call(actor, frame)) return false;
    RefreshViewer(actor);
    return true;
}

bool CanAcceptGuestPat(void* actor) {
    if (!kerfur::IsKerfurActor(actor)) return false;
    const int32_t offset = R::FindPropertyOffset(R::ClassOf(actor), L"meow");
    if (offset < 0) return false;
    const float meow = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(actor) + offset);
    return SafeGuestPatMeter(meow);
}

VisualState ReadVisual(void* actor) {
    VisualState visual;
    if (!kerfur::IsKerfurActor(actor)) return visual;
    void* anim = AnimInstance(BodyMesh(actor));
    visual.hasBody = ReadMontage(anim, false, visual.body);
    visual.hasFace = ReadMontage(AnimInstance(FaceMesh(actor)), true, visual.face);
    visual.hasAnimating = kerfur::ReadAnimation(actor, visual.animating);
    if (anim) {
        const AnimFields& fields = Fields(anim);
        if (fields.grab >= 0) {
            visual.grab = *reinterpret_cast<float*>(static_cast<uint8_t*>(anim) + fields.grab);
            visual.hasGrab = std::isfinite(visual.grab);
        }
        if (fields.atv >= 0 && fields.atvMask) {
            visual.onAtv = (static_cast<uint8_t*>(anim)[fields.atv] & fields.atvMask) != 0;
            visual.hasAtv = true;
        }
    }
    return visual;
}

void DriveVisual(void* actor, const VisualState& visual, AppliedVisual& applied) {
    if (!kerfur::IsKerfurActor(actor)) return;
    void* mesh = BodyMesh(actor);
    if (void* anim = AnimInstance(mesh)) {
        const AnimFields& fields = Fields(anim);
        if (visual.hasGrab) DriveGrab(actor, anim, fields, visual.grab);
        if (visual.hasAtv) WriteBool(anim, fields.atv, fields.atvMask, visual.onAtv);
    }
    if (visual.hasBody) DriveMontage(mesh, visual.body, false, applied.body);
    if (visual.hasFace) DriveMontage(FaceMesh(actor), visual.face, true, applied.face);
    if (visual.hasAnimating) {
        static int32_t offset = -2;
        static uint8_t mask = 0;
        if (offset == -2 && !R::FindBoolProperty(R::ClassOf(actor), L"animation", offset, mask)) offset = -1;
        WriteBool(actor, offset, mask, visual.animating);
    }
}

}  // namespace ue_wrap::kerfur_visual
