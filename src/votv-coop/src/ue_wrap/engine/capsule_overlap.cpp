#include "ue_wrap/engine/capsule_overlap.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_attach.h"
#include <algorithm>
#include <cmath>

namespace ue_wrap::engine {
namespace {
float Dimension(void* obj, const wchar_t* name) {
    ParamFrame f(reflection::FindDispatchFunctionCached(reflection::ClassOf(obj), name));
    return f.valid() && Call(obj, f) ? f.Get<float>(L"ReturnValue") : -1.f;
}

void* SystemLibrary() {
    static void* library = reflection::FindClassDefaultObject(L"KismetSystemLibrary");
    return library;
}

size_t ReadDynamicOverlap(void* library, ParamFrame& frame, void* context, void* actorClass,
                          std::span<void*> out) {
    struct Array { void* data; int32_t num, max; };
    uint8_t dynamicTypes[] = {1, 3};   // WorldDynamic, PhysicsBody
    const Array types{dynamicTypes, 2, 2}, ignore{&context, 1, 1};
    Array actors{};
    if (!frame.Set(L"WorldContextObject", context) || !frame.Set(L"ObjectTypes", types) ||
        !frame.Set(L"ActorsToIgnore", ignore) || !frame.Set(L"ActorClassFilter", actorClass) ||
        !Call(library, frame) || !frame.GetRaw(L"OutActors", &actors, sizeof(actors))) return 0;
    size_t count = 0;
    if (actors.data && actors.num > 0 && actors.num <= actors.max) {
        count = std::min(out.size(), static_cast<size_t>(actors.num));
        std::copy_n(static_cast<void**>(actors.data), count, out.begin());
    }
    if (actors.data) reflection::EngineFree(actors.data);
    return count;
}
}
// Distance from the capsule's centre line to an oriented box. All three cooked
// loot boxes are narrow: a character can legitimately enter with its shoulder.
std::optional<bool> PlayerTouchesBox(void* capsule,void* box) {
    FVector center{}, origin{}, axis[3]{},half{}, up{};
    if (!capsule || !box || !TryGetComponentLocation(box,center) || !TryGetComponentLocation(capsule,origin)) return {};
    auto vector=[](void* self,const wchar_t* name,FVector& value) {
        ParamFrame frame(reflection::FindDispatchFunctionCached(reflection::ClassOf(self),name));
        if (!frame.valid() || !Call(self,frame)) return false;
        value=frame.Get<FVector>(L"ReturnValue");
        return std::isfinite(value.X) && std::isfinite(value.Y) && std::isfinite(value.Z);
    };
    if (!vector(box,L"GetScaledBoxExtent",half) || !vector(box,L"GetForwardVector",axis[0]) ||
        !vector(box,L"GetRightVector",axis[1]) || !vector(box,L"GetUpVector",axis[2]) ||
        !vector(capsule,L"GetUpVector",up) || half.X<=0 || half.Y<=0 || half.Z<=0) return {};
    const float radius=Dimension(capsule,L"GetScaledCapsuleRadius"), height=Dimension(capsule,L"GetScaledCapsuleHalfHeight");
    if (!(radius>0 && height>=radius)) return {};
    const float span=height-radius;
    const FVector delta{origin.X-center.X,origin.Y-center.Y,origin.Z-center.Z};
    auto dot=[](FVector a,FVector b){return a.X*b.X+a.Y*b.Y+a.Z*b.Z;};
    const float bounds[]{half.X,half.Y,half.Z};
    float coordinate[3],direction[3],cuts[8]{-span,span};
    int count=2;
    for (int i=0;i<3;++i) {
        coordinate[i]=dot(delta,axis[i]); direction[i]=dot(up,axis[i]);
        if (std::abs(coordinate[i])>bounds[i]+span*std::abs(direction[i])+radius) return false;
        if (std::abs(direction[i])<1e-6f) continue;
        for (float limit:{-bounds[i],bounds[i]}) {
            const float at=(limit-coordinate[i])/direction[i];
            if (at>-span && at<span) cuts[count++]=at;
        }
    }
    std::sort(cuts,cuts+count);
    for (int j=1;j<count;++j) {
        const float lo=cuts[j-1],hi=cuts[j],mid=(lo+hi)*.5f;
        float numerator=0,denominator=0;
        for (int i=0;i<3;++i) {
            const float at=coordinate[i]+mid*direction[i];
            if (std::abs(at)<=bounds[i]) continue;
            numerator+=(coordinate[i]-std::copysign(bounds[i],at))*direction[i];
            denominator+=direction[i]*direction[i];
        }
        const float t=denominator>0 ? std::clamp(-numerator/denominator,lo,hi) : mid;
        float squared=0;
        for (int i=0;i<3;++i) {
            const float outside=std::max(0.f,std::abs(coordinate[i]+t*direction[i])-bounds[i]);
            squared+=outside*outside;
        }
        if (squared<=radius*radius) return true;
    }
    return false;
}

std::optional<bool> PlayerTouchesSphere(void* capsule, void* sphere) {
    FVector a{}, b{};
    if (!capsule || !sphere || !TryGetComponentLocation(capsule, a) || !TryGetComponentLocation(sphere, b))
        return std::nullopt;
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    const float r = Dimension(sphere, L"GetScaledSphereRadius");
    const float c = Dimension(capsule, L"GetScaledCapsuleRadius");
    const float h = Dimension(capsule, L"GetScaledCapsuleHalfHeight");
    if (r <= 0 || c <= 0 || h < c) return std::nullopt;
    // eventRadius reaches 5000 cm. Every rejection uses the actual scaled
    // geometry, including a crouched or otherwise resized capsule.
    if (std::abs(dx) > r + c || std::abs(dy) > r + c || std::abs(dz) > r + h) return false;
    const float vertical = std::max(0.f, std::abs(dz) - (h - c));
    return dx*dx + dy*dy + vertical*vertical <= (r+c)*(r+c);
}

size_t OverlapCharacterCapsule(void* character, void* actorClass, float margin, std::span<void*> out) {
    namespace R = reflection;
    void* capsule = RootComponentOf(character);
    if (!capsule || !actorClass || out.empty()) return 0;
    FVector center{};
    if (!TryGetComponentLocation(capsule, center)) return 0;
    const float radius = Dimension(capsule, L"GetScaledCapsuleRadius");
    const float height = Dimension(capsule, L"GetScaledCapsuleHalfHeight");
    if (!(radius > 0.f && height >= radius)) return 0;

    void* library = SystemLibrary();
    if (!library) return 0;
    ParamFrame frame(R::FindDispatchFunctionCached(R::ClassOf(library), L"CapsuleOverlapActors"));
    if (!frame.valid() || !frame.Set(L"CapsulePos", center) || !frame.Set(L"Radius", radius + margin) ||
        !frame.Set(L"HalfHeight", height + margin)) return 0;
    return ReadDynamicOverlap(library, frame, character, actorClass, out);
}

size_t OverlapDynamicBox(void* context, void* actorClass, const FVector& center, const FVector& extent,
                         std::span<void*> out) {
    namespace R = reflection;
    void* library = SystemLibrary();
    if (!library || !context || !actorClass || out.empty()) return 0;
    ParamFrame frame(R::FindDispatchFunctionCached(R::ClassOf(library), L"BoxOverlapActors"));
    if (!frame.valid() || !frame.Set(L"BoxPos", center) || !frame.Set(L"BoxExtent", extent)) return 0;
    return ReadDynamicOverlap(library, frame, context, actorClass, out);
}
}
