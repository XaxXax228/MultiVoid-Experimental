// ue_wrap/actors/broom.cpp -- see ue_wrap/actors/broom.h.

#include "ue_wrap/actors/broom.h"

#include "ue_wrap/core/call.h"             // ParamFrame / Call
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/sdk_profile.h"
#include "ue_wrap/core/types.h"

#include <cmath>
#include <cstdint>
#include <cstring>

namespace ue_wrap::broom {
namespace {

namespace R = reflection;
namespace P = profile;

// The names, resolved once per process on the game thread.
R::FName g_className{0, 0};
R::FName g_rakeClassName{0, 0};
R::FName g_uberName{0, 0};
R::FName g_strokeName{0, 0};
bool     g_namesResolved = false;

constexpr const wchar_t* kRakeClass = L"prop_rake_C";
constexpr const wchar_t* kRakeNotify = L"OnNotifyBegin_0F7346AF4815D1B767E7E1B865F06C02";
R::InstanceOffset g_furrowMaterial(L"matType");
R::InstanceOffset g_rakeGround(L"loc");

struct Layout {
    int32_t holderOff = -1;
    int32_t notifyNameOff = -1;
    bool absent = false;
    bool Ready() const { return !absent && holderOff >= 0 && notifyNameOff >= 0; }
};
Layout g_layouts[3];
int32_t g_sweptPileOff = -1;

Layout& LayoutOf(Tool tool) { return g_layouts[static_cast<unsigned>(tool)]; }
const wchar_t* NotifyFunction(Tool tool) {
    return tool == Tool::Rake ? kRakeNotify : P::name::BroomStrokeNotifyFn;
}

bool SameName(const R::FName& a, const R::FName& b) {
    return a.ComparisonIndex == b.ComparisonIndex && a.Number == b.Number;
}

int32_t RakeGroundOffset(void* rake) {
    if (!rake || !R::IsLive(rake) || !R::NameEquals(R::NameOf(R::ClassOf(rake)), kRakeClass)) return -1;
    return g_rakeGround.Of(rake);
}

bool CallWithPlayer(void* broom, const wchar_t* fnName, void* player) {
    if (!broom || !R::IsLive(broom)) return false;
    // Revalidated on every hit, so a world unload cannot hand back a freed function.
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(broom), fnName);
    if (!fn) return false;
    ue_wrap::ParamFrame f(fn);
    return f.valid() && f.Set<void*>(P::name::HandUsePlayerParam, player) && ue_wrap::Call(broom, f);
}

}  // namespace

bool ResolveNames() {
    if (g_namesResolved) return true;
    const R::FName cls = ue_wrap::fname_utils::StringToFName(P::name::BroomClass);
    const R::FName rake = ue_wrap::fname_utils::StringToFName(kRakeClass);
    const R::FName uber = ue_wrap::fname_utils::StringToFName(P::name::BroomUbergraphFn);
    const R::FName stroke = ue_wrap::fname_utils::StringToFName(P::name::BroomStrokeNotifyName);
    if (!cls.ComparisonIndex || !rake.ComparisonIndex || !uber.ComparisonIndex || !stroke.ComparisonIndex)
        return false;
    g_className = cls;
    g_rakeClassName = rake;
    g_uberName = uber;
    g_strokeName = stroke;
    g_namesResolved = true;
    return true;
}

const wchar_t* ClassName(Tool tool) {
    if (tool == Tool::Broom) return P::name::BroomClass;
    if (tool == Tool::Rake) return kRakeClass;
    return nullptr;
}

Tool Identify(void* obj) {
    if (!obj || !g_namesResolved) return Tool::None;
    void* cls = R::ClassOf(obj);
    for (int hops = 0; hops < 16 && cls; ++hops) {
        const auto& name = R::NameOf(cls);
        if (SameName(name, g_className)) return Tool::Broom;
        if (SameName(name, g_rakeClassName)) return Tool::Rake;
        cls = R::SuperStructOf(cls);
    }
    return Tool::None;
}

bool IsBroom(void* obj) { return Identify(obj) == Tool::Broom; }

bool IsFurrow(void* actor) {
    return actor && R::NameEquals(R::NameOf(R::ClassOf(actor)), kFurrowClass);
}

bool ReadFurrowMaterial(void* actor, uint8_t& material) {
    if (!IsFurrow(actor)) return false;
    const int32_t offset = g_furrowMaterial.Of(actor);
    if (offset < 0) return false;
    int32_t value = 0;
    std::memcpy(&value, static_cast<const uint8_t*>(actor) + offset, sizeof(value));
    if (value < 0 || value > kMaxFurrowMaterial) return false;
    material = static_cast<uint8_t>(value);
    return true;
}

bool WriteFurrowMaterial(void* actor, uint8_t material) {
    if (!IsFurrow(actor) || material > kMaxFurrowMaterial) return false;
    const int32_t offset = g_furrowMaterial.Of(actor);
    if (offset < 0) return false;
    const int32_t value = material;
    std::memcpy(static_cast<uint8_t*>(actor) + offset, &value, sizeof(value));
    return true;
}

bool RemoveFurrow(void* actor, void* player) {
    if (!player || !IsFurrow(actor)) return false;
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(actor), L"actionOptionIndex");
    ue_wrap::ParamFrame frame(fn);
    // The parent's action entry is empty. The rake child reads only `action` for Remove.
    return frame.valid() && frame.Set<void*>(L"player", player) &&
           frame.Set<uint8_t>(L"action", kRemoveFurrowAction) && ue_wrap::Call(actor, frame);
}

bool ReadRakeGround(void* rake, FVector& out) {
    const int32_t offset = RakeGroundOffset(rake);
    if (offset < 0) return false;
    std::memcpy(&out, static_cast<const uint8_t*>(rake) + offset, sizeof(out));
    return true;
}

bool WriteRakeGround(void* rake, const FVector& point) {
    const int32_t offset = RakeGroundOffset(rake);
    if (offset < 0) return false;
    std::memcpy(static_cast<uint8_t*>(rake) + offset, &point, sizeof(point));
    return true;
}

bool RakeGridSnap(void* player) {
    if (!player || !R::IsLive(player)) return false;
    int32_t offset = -1;
    uint8_t mask = 0;
    return R::FindBoolProperty(R::ClassOf(player), L"input_alt", offset, mask) &&
           (static_cast<const uint8_t*>(player)[offset] & mask) != 0;
}

bool TraceRakeGround(void* component, const FVector& point, FVector& out) {
    if (!component || !R::IsLive(component)) return false;
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(component), L"K2_LineTraceComponent");
    if (!fn || R::FindParamSize(fn, L"HitLocation") != sizeof(FVector)) return false;
    const FVector start{point.X, point.Y, point.Z + 100.f};
    const FVector end{point.X, point.Y, point.Z - 100.f};
    // The preview passes false for trace complexity and both debug-draw flags. The frame starts zeroed.
    ue_wrap::ParamFrame frame(fn);
    FVector hit{};
    if (!frame.valid() || !frame.Set(L"TraceStart", start) || !frame.Set(L"TraceEnd", end) ||
        !ue_wrap::Call(component, frame) || !frame.Get<bool>(L"ReturnValue") ||
        !frame.GetRaw(L"HitLocation", &hit, sizeof(hit)) ||
        !std::isfinite(hit.X) || !std::isfinite(hit.Y) || !std::isfinite(hit.Z)) return false;
    out = hit;
    return true;
}

bool ResolveLayout(void* actor) {
    const Tool tool = Identify(actor);
    Layout& layout = LayoutOf(tool);
    if (tool == Tool::None || layout.absent) return false;
    if (layout.Ready()) return true;
    void* cls = R::ClassOf(actor);
    const wchar_t* notifyName = NotifyFunction(tool);
    layout.holderOff = R::FindPropertyOffset(cls, P::name::BroomHolderProp);
    void* notify = R::FindDispatchFunction(cls, notifyName, nullptr);
    layout.notifyNameOff = notify ? R::FindParamOffset(notify, P::name::BroomNotifyNameParam) : -1;
    if (!layout.Ready()) {
        layout.absent = true;
        UE_LOGW("cleaning: '%ls' lacks the stroke layout (player@%d, %ls.%ls@%d)",
                ClassName(tool), layout.holderOff, notifyName, P::name::BroomNotifyNameParam,
                layout.notifyNameOff);
        return false;
    }
    if (tool == Tool::Broom) {
        void* uber = R::FindDispatchFunction(cls, P::name::BroomUbergraphFn, nullptr);
        g_sweptPileOff = uber ? R::FindPropertyOffset(uber, P::name::BroomSweptPileLocal) : -1;
        if (g_sweptPileOff < 0) {
            layout.absent = true;
            UE_LOGW("broom: %ls.%ls is missing from the stroke layout", P::name::BroomUbergraphFn,
                    P::name::BroomSweptPileLocal);
            return false;
        }
    }
    UE_LOGI("cleaning: %ls stroke layout -- holder at +%d, notify name at +%d",
            ClassName(tool), layout.holderOff, layout.notifyNameOff);
    return true;
}

bool IsStrokeNotify(void* actor, const uint8_t* locals) {
    const Layout& layout = LayoutOf(Identify(actor));
    if (!layout.Ready() || !locals) return false;
    R::FName n{};
    std::memcpy(&n, locals + layout.notifyNameOff, sizeof(n));
    return SameName(n, g_strokeName);
}

void* SweptChipPile(void* broom, const ue_wrap::ufunction_hook::CallerFrame& frame) {
    if (g_sweptPileOff < 0 || !frame.function || !frame.locals) return nullptr;
    if (!SameName(R::NameOf(frame.function), g_uberName) || !IsBroom(broom)) return nullptr;
    void* pile = nullptr;
    std::memcpy(&pile, frame.locals + g_sweptPileOff, sizeof(pile));
    return pile;
}

void* ReadHolder(void* actor) {
    const Layout& layout = LayoutOf(Identify(actor));
    if (!layout.Ready()) return nullptr;
    void* p = nullptr;
    std::memcpy(&p, static_cast<uint8_t*>(actor) + layout.holderOff, sizeof(p));
    return p;
}

bool WriteHolder(void* actor, void* player) {
    const Layout& layout = LayoutOf(Identify(actor));
    if (!layout.Ready()) return false;
    std::memcpy(static_cast<uint8_t*>(actor) + layout.holderOff, &player, sizeof(player));
    return true;
}

bool FireStroke(void* actor) {
    const Tool tool = Identify(actor);
    if (tool == Tool::None || !R::IsLive(actor)) return false;
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(actor), NotifyFunction(tool));
    if (!fn) return false;
    ue_wrap::ParamFrame f(fn);
    return f.valid() && f.Set<R::FName>(P::name::BroomNotifyNameParam, g_strokeName) &&
           ue_wrap::Call(actor, f);
}

bool PressUse(void* broom, void* player) { return CallWithPlayer(broom, P::name::HandUseRmbFn, player); }

bool ReleaseUse(void* broom, void* player) {
    return CallWithPlayer(broom, P::name::HandReleaseRmbFn, player);
}

}  // namespace ue_wrap::broom
