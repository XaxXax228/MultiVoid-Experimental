#include "ue_wrap/actors/build_wall.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/world/game_rules.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/field_io.h"
#include "ue_wrap/core/class_resolve.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/world_singleton.h"
#include <cmath>

namespace ue_wrap::build_wall {
namespace {
namespace R = reflection;
constexpr const wchar_t* classes[] = {L"customWall_unfinished_C", L"customWall_C",
                                      L"customWall_wetConcrete_C", L"customWall_rad_C"};
bool Current(void* a) {
    return a && R::IsLive(a) && world_identity::CurrentWorld() &&
           world_identity::WorldOf(a) == world_identity::CurrentWorld();
}
template <class T> T* Field(void* a, const wchar_t* name) {
    int off = R::FindPropertyOffset(R::ClassOf(a), name);
    return off >= 0 ? reinterpret_cast<T*>(static_cast<unsigned char*>(a) + off) : nullptr;
}
template <class T> bool ReadField(void* a, const wchar_t* name, T& out) {
    auto* p = Field<T>(a, name);
    if (!p) {
        return false;
    }
    out = *p;
    return true;
}
template <class T> bool Write(void* a, const wchar_t* name, const T& v) {
    auto* p = Field<T>(a, name);
    if (!p) {
        return false;
    }
    *p = v;
    return true;
}
bool Verb(void* a, const wchar_t* name) {
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(a), name);
    if (!fn) {
        return false;
    }
    ParamFrame frame(fn);
    return frame.valid() && Call(a, frame);
}
bool Material(void* a, const std::wstring& row) {
    if (row.empty()) {
        return true;
    }
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(a), L"findMat");
    if (!fn) {
        return false;
    }
    ParamFrame frame(fn);
    auto name = fname_utils::StringToFName(row);
    return name.ComparisonIndex && frame.valid() && frame.SetRaw(L"B", &name, sizeof(name)) &&
           Call(a, frame) && frame.Get<bool>(L"return");
}
bool WriteType(void* a, const State& s) {
    auto off = R::FindPropertyOffset(R::ClassOf(a), L"wallType");
    return off >= 0 && Write(a, L"shape", s.shape) && field_io::WriteFStringField(a, off, s.wallType);
}
bool Finite(const FVector& p) {
    return std::isfinite(p.X) && std::isfinite(p.Y) && std::isfinite(p.Z);
}
bool Close(const FVector& a, const FVector& b) {
    return std::abs(a.X - b.X) < 0.001f && std::abs(a.Y - b.Y) < 0.001f && std::abs(a.Z - b.Z) < 0.001f;
}
bool Transform(void* a, const State& s) {
    FVector pos{};
    FRotator rot{};
    if (!engine::TryGetActorLocation(a, pos) || !engine::TryGetActorRotation(a, rot)) {
        return false;
    }
    const auto near = [](float x, float y) { return std::abs(std::remainder(x - y, 360.f)) < 0.001f; };
    if (!Close(pos, s.location) && !engine::SetActorLocation(a, s.location)) {
        return false;
    }
    if ((!near(rot.Pitch, s.rotation.Pitch) || !near(rot.Roll, s.rotation.Roll) ||
         !near(rot.Yaw, s.rotation.Yaw)) &&
        !engine::SetActorRotation(a, s.rotation)) {
        return false;
    }
    return Close(engine::GetActorScale3D(a), s.scale) || engine::SetActorScale3D(a, s.scale);
}
bool Valid(const State& s) {
    return static_cast<unsigned>(s.stage) < 4 && !s.key.empty() && s.key != L"None" && s.shape >= 0 &&
           s.shape < 4 && Finite(s.location) && Finite(s.scale) && s.scale.X > 0 && s.scale.Y > 0 &&
           s.scale.Z > 0 && std::isfinite(s.rotation.Pitch) && std::isfinite(s.rotation.Roll) &&
           std::isfinite(s.rotation.Yaw) && s.bricks >= 0 && s.requirement >= 0 && std::isfinite(s.health) &&
           std::isfinite(s.maxHealth) && std::isfinite(s.dryTime);
}
} // namespace
bool TypeOf(void* actor, Stage& stage) {
    if (!Current(actor)) {
        return false;
    }
    const auto cls = R::ClassNameOf(actor);
    for (unsigned i = 0; i < 4; ++i) {
        if (cls == classes[i]) {
            stage = static_cast<Stage>(i);
            return true;
        }
    }
    return false;
}
void List(std::vector<void*>& out) {
    out.clear();
    for (const auto* name : classes) {
        void* cls = object_index::ClassByName(name);
        if (!cls) {
            continue;
        }
        object_index::ForEachInstance(
            cls,
            [](void* context, void* instance, int32_t) {
                if (Current(instance)) {
                    static_cast<std::vector<void*>*>(context)->push_back(instance);
                }
            },
            &out);
    }
}
bool PlacementAllowed() {
    game_rules::Snapshot snapshot{};
    if (!game_rules::ReadLocal(snapshot)) {
        return false;
    }
    for (const auto& field : snapshot.fields) {
        if (field.key == "customContent" && field.kind == game_rules::Kind::Bool) {
            return field.bval;
        }
    }
    return false;
}
bool Read(void* actor, State& out) {
    State s;
    if (!TypeOf(actor, s.stage)) {
        return false;
    }
    s.key = prop::GetActorSaveKeyString(actor);
    s.scale = engine::GetActorScale3D(actor);
    auto off = R::FindPropertyOffset(R::ClassOf(actor), L"wallType");
    if (off < 0 || !engine::TryGetActorLocation(actor, s.location) ||
        !engine::TryGetActorRotation(actor, s.rotation) || !ReadField(actor, L"shape", s.shape)) {
        return false;
    }
    s.wallType = field_io::ReadFStringAt(actor, off);
    if (s.stage == Stage::Unfinished) {
        if (!ReadField(actor, L"requirement", s.requirement) || !ReadField(actor, L"bricks", s.bricks)) {
            return false;
        }
    } else {
        if (!ReadField(actor, L"health", s.health) || !ReadField(actor, L"maxHealth", s.maxHealth)) {
            return false;
        }
        if (s.stage == Stage::WetConcrete && !ReadField(actor, L"dryTime", s.dryTime)) {
            return false;
        }
    }
    if (!Valid(s)) {
        return false;
    }
    out = std::move(s);
    return true;
}
bool Apply(void* a, const State& s) {
    if (!Current(a) || !Valid(s) || R::ClassNameOf(a) != classes[static_cast<unsigned>(s.stage)] ||
        prop::GetActorSaveKeyString(a) != s.key || !Transform(a, s) || !WriteType(a, s)) {
        return false;
    }
    if (s.stage == Stage::Unfinished) {
        return Material(a, s.wallType) && Verb(a, L"setShape") && Verb(a, L"init") &&
               Write(a, L"requirement", s.requirement) && Write(a, L"bricks", s.bricks) && Verb(a, L"upd");
    }
    if (!Verb(a, L"init") || !Write(a, L"maxHealth", s.maxHealth) || !Write(a, L"health", s.health) ||
        !Verb(a, L"setHealthCracks")) {
        return false;
    }
    return s.stage != Stage::WetConcrete || Write(a, L"dryTime", s.dryTime);
}
void* Spawn(const State& s, BeforeFinish beforeFinish, void* context) {
    if (!Valid(s)) {
        return nullptr;
    }
    auto cls = class_resolve::ResolveClass(classes[static_cast<unsigned>(s.stage)],
                                           class_resolve::AnyFamily(), class_resolve::Load::Budgeted);
    if (!cls.cls) {
        return nullptr;
    }
    auto k = fname_utils::StringToFName(s.key);
    if (!k.ComparisonIndex) {
        return nullptr;
    }
    auto* a = engine::BeginDeferredSpawn(cls.cls, s.location, s.rotation, 1, &s.scale);
    if (!a) {
        return nullptr;
    }
    CachedObjRef original;
    original.Set(a);
    if (beforeFinish) beforeFinish(a,context);
    if (original.Get() && Write(a, L"key", k) && WriteType(a, s) &&
        engine::FinishDeferredSpawn(a, s.location, s.rotation, &s.scale) && original.Get() && Apply(a, s)) {
        return a;
    }
    if (auto* stillLive = original.Get()) {
        engine::DestroyActor(stillLive);
    }
    return nullptr;
}
namespace {
bool Tool(void* a) {
    return Current(a) && R::ClassNameOf(a)==L"prop_wallbuilder_C";
}
bool PlacementValid(const Placement& p) {
    return p.shape>=0 && p.shape<4 && p.material>=-1 && p.material<18 &&
           Finite(p.location) && Finite(p.scale) && Finite(p.pivotB) && p.scale.X>0 && p.scale.Y>0 && p.scale.Z>0 &&
           std::isfinite(p.rotation.Pitch) && std::isfinite(p.rotation.Yaw) && std::isfinite(p.rotation.Roll);
}
template<class T> bool ReadComponent(void* component,const wchar_t* name,T& out) {
    if (!component || !R::IsLive(component)) return false;
    auto* fn=R::FindDispatchFunctionCached(R::ClassOf(component),name);
    if (!fn) return false;
    ParamFrame frame(fn);
    return frame.valid() && Call(component,frame) && frame.GetRaw(L"ReturnValue",&out,sizeof(out));
}
}
bool ReadBuilderCheat(void* tool, bool& cheat) {
    return Tool(tool) && ReadField(tool, L"cheat", cheat);
}
bool ReadPlacement(void* tool,Placement& out) {
    if (!Tool(tool)) return false;
    void *selected=nullptr,*cube=nullptr,*rot=nullptr,*pivot=nullptr;
    FVector previewScale{};
    Placement p;
    if (!ReadField(tool,L"actorBuild",selected) || !selected || selected!=object_index::ClassByName(classes[0]) ||
        !ReadField(tool,L"Cube",cube) || !ReadComponent(cube,L"K2_GetComponentScale",previewScale) ||
        !Finite(previewScale) || previewScale.X<=0 || previewScale.Y<=0 || previewScale.Z<=0 ||
        !ReadField(tool,L"pivot_B",pivot) || !ReadComponent(pivot,L"K2_GetComponentLocation",p.pivotB) ||
        !ReadField(tool,L"rot",rot) || !ReadComponent(rot,L"K2_GetComponentLocation",p.location) ||
        !ReadComponent(rot,L"K2_GetComponentRotation",p.rotation) ||
        !ReadComponent(rot,L"K2_GetComponentScale",p.scale) || !ReadField(tool,L"shape",p.shape) ||
        !ReadField(tool,L"material",p.material) || !PlacementValid(p)) return false;
    out=p;
    return true;
}
void* Place(void* tool,const Placement& p) {
    bool cheat = false;
    if (!ReadBuilderCheat(tool, cheat) || cheat || !PlacementValid(p) || !PlacementAllowed()) return nullptr;
    void* selected=nullptr;
    int32_t material=-1;
    if (!ReadField(tool,L"actorBuild",selected) || !selected || selected!=object_index::ClassByName(classes[0]) ||
        !ReadField(tool,L"material",material) || material!=p.material) return nullptr;
    // The host chooses the Blueprint class and a fresh native key. The construction and BeginPlay graphs
    // use this same transform for overlap extents, the shape, initial material and brick requirement.
    auto* actor=engine::BeginDeferredSpawn(selected,p.location,p.rotation,0,&p.scale);
    if (!actor) return nullptr;
    CachedObjRef original;
    original.Set(actor);
    if (Write(actor,L"shape",p.shape) && Write(actor,L"material",p.material) &&
        engine::FinishDeferredSpawn(actor,p.location,p.rotation,&p.scale)) return original.Get();
    if (void* a=original.Get()) engine::DestroyActor(a);
    return nullptr;
}
bool ContributionMaterial(void* ingredient) {
    if (!Current(ingredient)) return false;
    R::FName row{};
    if (prop::IsDescendantOfProp(ingredient)) {
        row=prop::GetPropName(ingredient);
    } else {
        const wchar_t* clumpName=L"prop_garbageClump_C";
        void* clump=object_index::ClassByName(clumpName);
        void* cls=R::ClassOf(ingredient);
        if (!clump || (cls!=clump && !R::IsDescendantOfAny(cls,&clump,1))) return false;
        uint8_t chip=0;
        if (!ReadField(ingredient,L"chipType",chip) || (chip!=9 && chip!=12)) return false;
        row=fname_utils::StringToFName(chip==9?L"dirtball":L"concrete");
    }
    if (!row.ComparisonIndex) return false;
    static CachedObjRef tableRef;
    void* table=tableRef.Get();
    if (!table) {
        table=R::FindObject(L"list_customwalls",L"DataTable");
        if (!table) return false;
        tableRef.Set(table);
    }
    void* lib=R::FindClassDefaultObject(L"DataTableFunctionLibrary");
    auto* fn=lib?R::FindDispatchFunctionCached(R::ClassOf(lib),L"DoesDataTableRowExist"):nullptr;
    if (!fn) return false;
    ParamFrame query(fn);
    return query.valid() && query.SetRaw(L"Table",&table,sizeof(table)) &&
           query.SetRaw(L"RowName",&row,sizeof(row)) && Call(lib,query) && query.Get<bool>(L"ReturnValue");
}
bool TryContribute(void* wall,void* ingredient) {
    Stage stage{};
    if (!TypeOf(wall,stage) || stage!=Stage::Unfinished || !Current(ingredient) || ingredient==wall) return false;
    void* overlap=nullptr;
    if (!ReadField(wall,L"overlap",overlap) || !overlap || !R::IsLive(overlap)) return false;
    auto* test=R::FindDispatchFunctionCached(R::ClassOf(overlap),L"IsOverlappingActor");
    if (!test) return false;
    ParamFrame query(test);
    if (!query.valid() || !query.SetRaw(L"Other",&ingredient,sizeof(ingredient)) || !Call(overlap,query) ||
        !query.Get<bool>(L"ReturnValue")) return false;
    auto* fn=R::FindDispatchFunctionCached(R::ClassOf(wall),
        L"BndEvt__customWall_unfinished_overlap_K2Node_ComponentBoundEvent_1_ComponentBeginOverlapSignature__DelegateSignature");
    if (!fn) return false;
    ParamFrame f(fn);
    auto* comp=engine::RootComponentOf(ingredient);
    CachedObjRef input,site;
    input.Set(ingredient);
    site.Set(wall);
    int32_t before=0;
    if (!ReadField(wall,L"bricks",before) || !f.valid() || !f.SetRaw(L"OverlappedComponent",&overlap,sizeof(overlap)) ||
        !f.SetRaw(L"OtherActor",&ingredient,sizeof(ingredient)) || !f.SetRaw(L"OtherComp",&comp,sizeof(comp)) || !Call(wall,f)) return false;
    // A terminal contribution replaces the site. Ignore failed material matches and calls that consumed nothing.
    if (!input.Get()) return true;
    int32_t after=0;
    void* live=site.Get();
    return live && ReadField(live,L"bricks",after) && after>before;
}
bool ReadFixer(void* actor, int32_t& concrete, bool& cheat) {
    return Current(actor) && R::ClassNameOf(actor) == L"prop_wallfixer_C" &&
           ReadField(actor, L"concrete", concrete) && ReadField(actor, L"cheat", cheat);
}
bool SetFixerCharge(void* actor, int32_t expected, int32_t charge) {
    int32_t current = 0;
    bool cheat = false;
    if (!ReadFixer(actor, current, cheat) || cheat || (current != expected && current != charge)) return false;
    if (current == charge) return true;
    auto* fn = R::FindDispatchFunctionCached(R::ClassOf(actor), L"updConcrete");
    if (!fn) return false;
    ParamFrame frame(fn);
    if (!frame.valid() || !Write(actor, L"concrete", charge)) return false;
    // The visibility callback runs after the stock gameplay has changed the integer.
    Call(actor, frame);
    return true;
}
bool SaveHeldFixer(void* actor) {
    auto* gm = world_singleton::Gamemode();
    void *pawn = nullptr, *hand = nullptr;
    return gm && ReadField(gm, L"mainPlayer", pawn) && pawn && Current(pawn) &&
           ReadField(pawn, L"holding_actor", hand) && hand == actor && Verb(gm, L"saveHoldObj");
}
bool Repair(void* wall,bool& didRepair) {
    didRepair=false;
    Stage stage{};
    if (!TypeOf(wall,stage) || stage==Stage::Unfinished) return false;
    auto* fn=R::FindDispatchFunctionCached(R::ClassOf(wall),L"fix");
    if (!fn) return false;
    ParamFrame frame(fn);
    bool fine = false;
    if (!frame.valid() || !frame.GetRaw(L"isFine", &fine, sizeof(fine)) || !Call(wall,frame) ||
        !frame.GetRaw(L"isFine", &fine, sizeof(fine))) return false;
    didRepair=!fine;
    return true;
}
} // namespace ue_wrap::build_wall
