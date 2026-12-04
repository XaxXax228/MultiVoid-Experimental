#include "ambient_witness_parts.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/field_io.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"
#include <cstring>

namespace coop::ambient_witness {
namespace {
namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
using ue_wrap::Call;
using ue_wrap::ParamFrame;
using ue_wrap::asset_load::LoadObjectByPath;

void* Fn(void* obj, const wchar_t* name) {
    return obj ? R::FindDispatchFunctionCached(R::ClassOf(obj), name) : nullptr;
}
bool Flag(void* obj, const wchar_t* name, bool fallback) {
    int32_t off; uint8_t mask;
    if (!obj || !R::FindBoolProperty(R::ClassOf(obj), name, off, mask)) return fallback;
    return (static_cast<uint8_t*>(obj)[off] & mask) != 0;
}
bool WriteFlag(void* obj, const wchar_t* name, bool value) {
    int32_t off; uint8_t mask;
    if (!R::FindBoolProperty(R::ClassOf(obj), name, off, mask)) return false;
    auto& b = static_cast<uint8_t*>(obj)[off];
    b = value ? (b | mask) : (b & ~mask);
    return true;
}
template<class T> bool Read(void* obj, const wchar_t* name, T& value) {
    int32_t off = obj ? R::FindPropertyOffset(R::ClassOf(obj), name) : -1;
    if (off < 0) return false;
    std::memcpy(&value, static_cast<uint8_t*>(obj) + off, sizeof(T));
    return true;
}
bool HasSection(void* part) {
    ParamFrame count(Fn(part,L"GetNumSections"));
    ParamFrame visible(Fn(part,L"IsMeshSectionVisible"));
    return count.valid() && Call(part,count) && count.Get<int>(L"ReturnValue") > 0 &&
           visible.valid() && visible.Set<int>(L"SectionIndex",0) && Call(part,visible) && visible.Get<bool>(L"ReturnValue");
}
// Add a stock component to the plain actor. Neither actor nor component runs the private scene's Blueprint.
void* Add(void* actor, const wchar_t* className) {
    ParamFrame add(Fn(actor,L"AddComponentByClass"));
    void* cls = R::FindClass(className);
    const ue_wrap::FTransform identity{};
    return cls && add.valid() && add.Set<void*>(L"Class",cls) && add.Set<bool>(L"bManualAttachment",false) &&
           add.Set(L"RelativeTransform",identity) && add.Set<bool>(L"bDeferredFinish",false) &&
           Call(actor,add) ? add.Get<void*>(L"ReturnValue") : nullptr;
}
bool Shape(void* part, Part kind) {
    const bool wind = kind == Part::WindShape;
    void* cdo = LoadObjectByPath(wind ? L"/Game/objects/NewBlueprint7.Default__NewBlueprint7_C"
                                      : L"/Game/objects/NewBlueprint5.Default__NewBlueprint5_C");
    ParamFrame mesh(Fn(part,L"CreateMeshSection_LinearColor"));
    if (!cdo || !mesh.valid()) return false;
    // The two cooked constructors take these const arrays directly from their class defaults.
    // The temporary parameter frame borrows their storage for one synchronous native call.
    struct SourceArray { const wchar_t* member; const wchar_t* parameter; int expected; };
    const SourceArray arrays[] = {{wind ? L"NewVar_1" : L"vs", L"Vertices", wind ? 1937 : 319},
                                 {wind ? L"NewVar_2" : L"ts", L"Triangles", wind ? 8178 : 321},
                                 {L"NewVar_3",L"Normals",1937},{L"NewVar_4",L"UV0",1937}};
    for (int i=0; i < (wind ? 4 : 2); ++i) {
        ue_wrap::field_io::TArrayView data{};
        if (!Read(cdo,arrays[i].member,data) || !data.data || data.num != arrays[i].expected ||
            data.max < data.num || !mesh.Set(arrays[i].parameter,data)) return false;
    }
    if (!mesh.Set<int>(L"SectionIndex",0) || !mesh.Set<bool>(L"bCreateCollision",false) || !Call(part,mesh))
        return false;
    void* material = LoadObjectByPath(wind ? L"/Game/materials/basic/NewMaterial3.NewMaterial3"
                                           : L"/Game/materials/basic/mat_void.mat_void");
    return material && E::SetComponentMaterial(part,0,material);
}

bool Sound(void* part, Part kind, float age) {
    const wchar_t* path = kind == Part::Sobbing ? L"/Game/objects/misc/NewBlueprint4.NewBlueprint4_C:Audio_GEN_VARIABLE"
        : kind == Part::WindSound ? L"/Game/objects/NewBlueprint7.NewBlueprint7_C:Audio_GEN_VARIABLE"
        : L"/Game/objects/misc/screamingCorpse.screamingCorpse_C:Audio_GEN_VARIABLE";
    void* tmpl = LoadObjectByPath(path);
    void* sample = nullptr;
    void* falloff = nullptr;
    if (!tmpl || R::ClassOf(tmpl) != R::ClassOf(part) || !Read(tmpl,L"Sound",sample) || !sample ||
        !Read(tmpl,L"AttenuationSettings",falloff) || !falloff) return false;
    const int attenuation = R::FindPropertyOffset(R::ClassOf(part), L"AttenuationSettings");
    if (attenuation < 0) return false;
    *reinterpret_cast<void**>(static_cast<uint8_t*>(part)+attenuation) = falloff;
    if (Flag(tmpl,L"bOverrideAttenuation",false)) {
        void* adjust = Fn(part,L"AdjustAttenuation");
        ParamFrame params(adjust);
        const int off = R::FindPropertyOffset(R::ClassOf(tmpl),L"AttenuationOverrides");
        const int size = R::StructSize(R::PropertyInnerStruct(R::ClassOf(tmpl),L"AttenuationOverrides"));
        if (off < 0 || size <= 0 || !params.valid() || R::FindParamSize(adjust,L"InAttenuationSettings") != size ||
            !params.SetRaw(L"InAttenuationSettings",static_cast<uint8_t*>(tmpl)+off,size) || !Call(part,params))
            return false;
    }
    for (const auto* prop : {L"VolumeMultiplier",L"PitchMultiplier",L"VolumeModulationMin",L"VolumeModulationMax",
                             L"PitchModulationMin",L"PitchModulationMax"}) {
        const int off = R::FindPropertyOffset(R::ClassOf(part), prop);
        if (off >= 0) std::memcpy(static_cast<uint8_t*>(part)+off, static_cast<uint8_t*>(tmpl)+off, sizeof(float));
    }
    ParamFrame set(Fn(part,L"SetSound")), play(Fn(part,L"Play"));
    return set.valid() && set.Set<void*>(L"NewSound",sample) && Call(part,set) && play.valid() &&
           play.Set<float>(L"StartTime",age) && Call(part,play);
}
bool Configure(void* actor, void* root, Part kind, float age) {
    if (IsSound(kind)) {
        void* audio = Add(actor,L"AudioComponent");
        return audio && Sound(audio,kind,age);
    }
    if (kind == Part::VoidShape || kind == Part::WindShape) {
        void* procedural = Add(actor,L"ProceduralMeshComponent");
        return procedural && E::SetComponentCollisionEnabled(procedural,0) && Shape(procedural,kind);
    }
    const bool bone = kind == Part::Back || kind == Part::Skull;
    const wchar_t* path = kind == Part::Back ? L"/Game/meshes/goregibs/goregibs_bone_back.goregibs_bone_back"
        : kind == Part::Skull ? L"/Game/meshes/goregibs/goregibs_bone_skull.goregibs_bone_skull"
        : L"/Game/meshes/hollow/hollow1.hollow1";
    if (bone) {
        // Authored visibility for the two bones: visible in the main view, absent in scene captures.
        WriteFlag(root,L"bHiddenInSceneCapture",true);
        E::SetComponentCastShadow(root,false);
    }
    void* mesh = LoadObjectByPath(path);
    if (!mesh || !E::SetStaticMesh(root,mesh)) return false;
    if (!bone) return true;
    void* material = LoadObjectByPath(L"/Game/meshes/goregibs/inst_goregibs_bones1.inst_goregibs_bones1");
    return material && E::SetComponentMaterial(root,0,material);
}
}

bool Sample(void* actor, void* component, Part kind, Pose& pose) {
    if (IsSound(kind)) {
        if (Flag(component,L"bIsUISound",true) || !E::IsAudioComponentPlaying(component)) return false;
    } else {
        if (Flag(actor,L"bHidden",true) || !Flag(component,L"bVisible",false) ||
            Flag(component,L"bHiddenInGame",true) || Flag(component,L"bOnlyOwnerSee",true) ||
            Flag(component,L"bVisibleInSceneCaptureOnly",false)) return false;
        if ((kind == Part::WindShape || kind == Part::VoidShape) && !HasSection(component)) return false;
    }
    ParamFrame scale(Fn(component,L"K2_GetComponentScale"));
    return E::TryGetComponentLocation(component,pose.location) && E::TryGetComponentWorldRotation(component,pose.rotation) &&
           scale.valid() && Call(component,scale) && scale.GetRaw(L"ReturnValue",&pose.scale,sizeof(pose.scale));
}
bool MoveWitness(void* actor, const Pose& pose) {
    return E::SetActorLocation(actor,pose.location) && E::SetActorRotation(actor,pose.rotation) &&
           E::SetActorScale3D(actor,pose.scale);
}
void* CreateWitness(Part kind, const Pose& pose, float soundAge) {
    void* cls = R::FindClass(L"StaticMeshActor");
    void* actor = cls ? E::SpawnActor(cls,pose.location) : nullptr;
    if (!actor) return nullptr;
    void* root = E::RootComponentOf(actor);
    if (root && E::SetActorEnableCollision(actor,false) && E::SetComponentCollisionEnabled(root,0) &&
        E::SetComponentMobility(root,2) && MoveWitness(actor,pose) && Configure(actor,root,kind,soundAge)) return actor;
    E::DestroyActor(actor);
    return nullptr;
}
}
