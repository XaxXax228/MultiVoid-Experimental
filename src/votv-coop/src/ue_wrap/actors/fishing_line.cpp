#include "ue_wrap/actors/fishing_line.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"

#include <cstring>

namespace ue_wrap::fishing_line {
namespace {
namespace R = reflection;
namespace E = engine;
R::InstanceOffset stringField{L"string"}, rodField{L"rod"}, lengthField{L"length"}, catchField{L"catched"};
R::InstanceOffset hook{L"hook"}, buoy{L"buoy"}, child{L"ChildActor"}, end{L"end"};
R::InstanceOffset hookEnd{L"hookEnd"}, buoyEnd{L"buoyEnd"}, hookComp{L"hookComp"}, buoyComp{L"buoyComp"};
R::InstanceOffset tipCable{L"cEndToBuoy"}, cableLength{L"CableLength"};

template<class T>
bool ReadValue(void* obj, R::InstanceOffset& field, T& out) {
    if (!obj) return false;
    const auto offset = field.Of(obj);
    if (offset < 0) return false;
    std::memcpy(&out, static_cast<const uint8_t*>(obj) + offset, sizeof(out));
    return true;
}
template<class T>
bool WriteValue(void* obj, R::InstanceOffset& field, const T& value) {
    if (!obj) return false;
    const auto offset = field.Of(obj);
    if (offset < 0) return false;
    std::memcpy(static_cast<uint8_t*>(obj) + offset, &value, sizeof(value));
    return true;
}
void* Ref(void* obj, R::InstanceOffset& field) {
    void* value = nullptr;
    return ReadValue(obj, field, value) && value && R::IsLive(value) ? value : nullptr;
}
void* EndActor(void* line, R::InstanceOffset& field) {
    return Ref(Ref(line, field), child);
}

bool ConfigureEnd(void* line, R::InstanceOffset& field, R::InstanceOffset& marker,
                  R::InstanceOffset& component) {
    void* actor = EndActor(line, field);
    void* root = E::RootComponentOf(actor);
    void* endMarker = Ref(line, marker);
    if (!root || !endMarker || !WriteValue(line, component, root)) return false;
    if (!E::SetActorSimulatePhysics(actor, false) || !E::SetActorRootCollisionEnabled(actor, 0) ||
        !E::SetActorTickEnabled(actor, false)) return false;
    // The native ReceiveBeginPlay attaches these two markers with KeepRelativeTransform.
    // The CableComponents already name the markers as their endpoint in the cooked class.
    ParamFrame attach(R::FindDispatchFunctionCached(R::ClassOf(endMarker), L"K2_AttachToComponent"));
    return attach.valid() && attach.Set(L"Parent", root) && attach.Set(L"bWeldSimulatedBodies", true) &&
           Call(endMarker, attach) && attach.Get<bool>(L"ReturnValue");
}
}  // namespace

bool Rod(void* actor) {
    return actor && R::ClassOf(actor) == object_index::ClassByName(L"prop_fishingRod_C");
}
void* LineClass() { return object_index::ClassByName(L"fishingRodString_C"); }
void* ActiveLine(void* rod) {
    if (!Rod(rod)) return nullptr;
    void* line = Ref(rod, stringField);
    return line && R::ClassOf(line) == LineClass() && Ref(line, rodField) == rod ? line : nullptr;
}
bool IsCatch(void* line, void* actor) { return actor && Ref(line, catchField) == actor; }
float RemainingLife(void* actor) {
    if (!actor) return -1.f;
    ParamFrame frame(R::FindDispatchFunctionCached(R::ClassOf(actor),L"GetLifeSpan"));
    return frame.valid() && Call(actor,frame) ? frame.Get<float>(L"ReturnValue") : -1.f;
}
bool Read(void* rod, void* line, Shape& shape, void*& catchActor) {
    catchActor = Ref(line, catchField);
    return E::TryGetActorLocation(line, shape.tip) &&
           E::TryGetActorLocation(EndActor(line, buoy), shape.buoy) &&
           E::TryGetActorLocation(EndActor(line, hook), shape.hook) && ReadValue(rod, lengthField, shape.length);
}
bool NearRod(void* rod, const FVector& tip) {
    FVector local{};
    if (!E::TryGetComponentLocation(Ref(rod, end), local)) return false;
    const float x = tip.X - local.X, y = tip.Y - local.Y, z = tip.Z - local.Z;
    return x*x + y*y + z*z <= 1800.f*1800.f;
}
bool Configure(void* rod, void* line) {
    return Rod(rod) && !Ref(rod, stringField) && E::SetActorTickEnabled(line, false) &&
           ConfigureEnd(line, buoy, buoyEnd, buoyComp) && ConfigureEnd(line, hook, hookEnd, hookComp) &&
           WriteValue(line, rodField, rod) && WriteValue(rod, stringField, line);
}
bool Apply(void* rod, void* line, const Shape& shape, void* existingCatch) {
    if (ActiveLine(rod) != line) return false;
    // A spectator never calls setLength, which would drive an active physics constraint.
    const float cable = shape.length / 1.5f;
    return E::SetActorLocation(line, shape.tip) && E::SetActorLocation(EndActor(line, buoy), shape.buoy) &&
           E::SetActorLocation(EndActor(line, hook), shape.hook) && WriteValue(rod, lengthField, shape.length) &&
           WriteValue(Ref(line, tipCable), cableLength, cable) && WriteValue(line, catchField, existingCatch);
}
void Unbind(void* rod, void* line) {
    void* empty = nullptr;
    if (line) {
        WriteValue(line, catchField, empty);
        WriteValue(line, rodField, empty);
    }
    if (rod && line && Ref(rod, stringField) == line) WriteValue(rod, stringField, empty);
}
void Hide(void* line) {
    // Deactivate all three visible actors immediately, including the two child
    // actors whose cable markers were reparented to their separate physics roots.
    E::SetActorHiddenInGame(line,true);
    if (void* a = EndActor(line,hook)) E::SetActorHiddenInGame(a,true);
    if (void* a = EndActor(line,buoy)) E::SetActorHiddenInGame(a,true);
}
}  // namespace ue_wrap::fishing_line
