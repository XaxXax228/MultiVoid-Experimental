#include "coop/world/event_stain_save.h"
#include "ue_wrap/actors/grime_spill.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/field_io.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/engine/world_identity.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <optional>
#include <string_view>
#include <limits>
#include <locale>
#include <sstream>
#include <unordered_map>

namespace coop::event_stain_save {
namespace {
namespace R = ue_wrap::reflection;
namespace SG = ue_wrap::script_gate;
namespace GS = ue_wrap::grime_spill;
UE_FACT_FN(kSave,"event_stain_save",L"grime_C",L"getPrimitiveData",Declared);
UE_FACT_FN(kLoad,"event_stain_save",L"grime_C",L"loadPrimitiveData",Declared);
constexpr std::wstring_view marker = L",-87029,1,";
struct Tag { ue_wrap::CachedObjRef actor; uint32_t id{}; std::optional<ue_wrap::FRotator> loadedRotation; };
std::unordered_map<void*,Tag> tags;
bool dirty=false;
bool Supported(void* actor) {
    if (!actor) return false;
    const auto name=R::NameOf(R::ClassOf(actor));
    return R::NameEquals(name,L"grime_oil_C") || R::NameEquals(name,L"grime_blood2_C");
}
struct Field {
    R::ParamOffset data{L"data"};
    ue_wrap::CachedObjRef type;
    int json=-1;
    void* Get(const SG::Call& call,bool output) {
        const int off=data.Of(call.function);
        if (off<0) return nullptr;
        if (!type.Get()) {
            auto* structure=R::PropertyInnerStruct(call.function,L"data");
            if (!structure) return nullptr;
            type.Set(structure);
            json=R::FindPropertyOffsetByPrefix(structure,L"json_");
        }
        if (json<0) return nullptr;
        return output ? SG::OutParamPtr(call,off) : call.locals ? call.locals+off : nullptr;
    }
};
void Save(const SG::Call& call) {
    const uint32_t id=Identity(call.object);
    if (!id) return;
    static Field field;
    void* row=field.Get(call,true);
    GS::Spill stain;
    if (!row || !GS::ReadSpill(call.object,stain)) return;
    const auto native=ue_wrap::field_io::ReadFStringAt(row,field.json);
    // getPrimitiveData freshly emits [type, process]. Keep both native values
    // byte-for-byte. The stock loader reads exactly those first two numbers.
    if (native.size()<4 || native.front()!=L'[' || native.back()!=L']' ||
        std::count(native.begin(),native.end(),L',')!=1) return;
    std::wostringstream out;
    out.imbue(std::locale::classic());
    out<<native.substr(0,native.size()-1)<<marker<<id<<L','
       <<std::setprecision(std::numeric_limits<float>::max_digits10)
       <<stain.decalRotation.Pitch<<L','<<stain.decalRotation.Yaw<<L','<<stain.decalRotation.Roll<<L']';
    if (!ue_wrap::field_io::WriteFStringField(row,field.json,out.str()))
        UE_LOGW("event_stain_save: could not serialize stain %u",id);
}
SG::Verdict ReadLoadedIdentity(const SG::Call& call) {
    constexpr auto run=SG::Verdict::Run;
    if (!Supported(call.object)) return run;
    static Field field;
    void* row=field.Get(call,false);
    if (!row) return run;
    const auto native=ue_wrap::field_io::ReadFStringAt(row,field.json);
    const auto suffix=native.find(marker);
    if (suffix==std::wstring::npos || native.size()>256) return run;
    std::wistringstream input(native.substr(suffix+marker.size()));
    input.imbue(std::locale::classic());
    uint32_t id=0;
    ue_wrap::FRotator rotation{};
    wchar_t a=0,b=0,c=0,finish=0;
    if (!(input>>id>>a>>rotation.Pitch>>b>>rotation.Yaw>>c>>rotation.Roll>>finish) ||
        !id || id==UINT32_MAX || a!=L',' || b!=L',' || c!=L',' || finish!=L']' ||
        !std::isfinite(rotation.Pitch) || !std::isfinite(rotation.Yaw) || !std::isfinite(rotation.Roll) ||
        std::abs(rotation.Pitch)>1000 || std::abs(rotation.Yaw)>1000 || std::abs(rotation.Roll)>1000) return run;
    // Native slot loading precedes the networking subsystem and its class index.
    // Record identity even when no projectile or player class is ready yet.
    Remember(call.object,id);
    tags[call.object].loadedRotation=rotation;
    dirty=true;
    static unsigned logged=0;
    if (logged++<3) UE_LOGI("event_stain_save: read native primitive identity %u",id);
    return run;
}

void RestoreLoadedRotation(const SG::Call& call) {
    auto it=tags.find(call.object);
    if (it==tags.end() || !it->second.loadedRotation || !it->second.actor.Is(call.object)) return;
    if (GS::RestoreDecalRotation(call.object,*it->second.loadedRotation))
        it->second.loadedRotation.reset();

}
}

void Install() {
    static bool saved=false,loaded=false;
    if (saved && loaded) return;
    if (!saved) saved=SG::WatchName(kSave,0x53544153,nullptr,&Save);
    if (!loaded) loaded=SG::WatchName(kLoad,0x5354414c,&ReadLoadedIdentity,&RestoreLoadedRotation);
    if (saved && loaded) SG::ResolvePendingNames();
}
void Remember(void* actor,uint32_t id) {
    if (!actor || !id) return;
    auto& tag=tags[actor];
    tag.actor.Set(actor);
    tag.id=id;
}
void Forget(void* actor,uint32_t id) {
    const auto it=tags.find(actor);
    if (it!=tags.end() && it->second.id==id) tags.erase(it);
}
uint32_t Identity(void* actor) {
    const auto it=tags.find(actor);
    return it!=tags.end() && it->second.actor.Is(actor) ? it->second.id : 0;
}
std::vector<void*> LoadedActors(bool refresh) {
    std::vector<void*> result;
    if (!refresh && !dirty) return result;
    dirty=false;
    void* world=ue_wrap::world_identity::CurrentWorld();
    for (auto it=tags.begin();it!=tags.end();) {
        void* actor=it->second.actor.Get();
        if (!actor) it=tags.erase(it);
        else {
            if (world && ue_wrap::world_identity::WorldOf(actor)==world) {
                if (it->second.loadedRotation && GS::RestoreDecalRotation(actor,*it->second.loadedRotation))
                    it->second.loadedRotation.reset();
                result.push_back(actor);
            }
            ++it;
        }
    }
    return result;
}
}
