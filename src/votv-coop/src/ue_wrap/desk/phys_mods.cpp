// ue_wrap/desk/phys_mods.cpp -- see ue_wrap/desk/phys_mods.h.

#include "ue_wrap/desk/phys_mods.h"

#include "ue_wrap/core/call.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/desk/console_desk.h"
#include "ue_wrap/desk/desk_press.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"

#include <chrono>
#include <cstring>

namespace ue_wrap::phys_mods {
namespace {

namespace R = ue_wrap::reflection;
using Clock = std::chrono::steady_clock;

// class-level (persist across level reloads): analogDScreenTest_C is a hard import of
// mainGamemode_C, which the class-lifetime census found to be the same object in every world,
// and lib_C and prop_physModule_C are the desk's own imports
void*   g_deskCls = nullptr;
int32_t g_offPhysMods = -1;      // TArray<byte>, resolved live by property name
void*   g_updPhysModsFn = nullptr;
void*   g_moduleBaseCls = nullptr;  // Aprop_physModule_C
void*   g_libCdo = nullptr;         // lib_C CDO (physModToActor is a static-lib call)
void*   g_physModToActorFn = nullptr;
bool    g_resolved = false;
Clock::time_point g_nextTry{};

// byte -> class probe cache (built lazily per byte; enum range is small).
// index = byte value; kProbeMax bounds the probe domain.
constexpr int kProbeMax = 64;
void* g_classForByte[kProbeMax] = {};
bool  g_probed[kProbeMax] = {};
bool  g_allowed[kProbeMax] = {};        // the desk's isModuleAllowed, per byte
bool  g_allowedAsked[kProbeMax] = {};

R::InstanceOffset g_slotsOff{L"physModSlots"};  // TArray<UPrimitiveComponent*>
R::InstanceOffset g_radarUpgradesOff{L"upgrades"};
R::InstanceOffset g_radarScreensOff{L"screens"};
R::InstanceOffset g_radarElementOff{L"radarElement"};
ue_wrap::CachedObjRef g_radar;
UE_FACT_FN(kRadarUpdate, "physmods_sync", L"panel_radar_C", L"updModules", Declared);

uint8_t* RadarArrayData(void* radar) {
    const int32_t off = radar ? g_radarUpgradesOff.Of(radar) : -1;
    if (off < 0) return nullptr;
    auto* array = static_cast<uint8_t*>(radar) + off;
    const int32_t num = *reinterpret_cast<const int32_t*>(array + 8);
    const int32_t capacity = *reinterpret_cast<const int32_t*>(array + 12);
    return num == kRadarSlots && capacity >= num ? *reinterpret_cast<uint8_t**>(array) : nullptr;
}

bool HasRadarObject(void* radar, R::InstanceOffset& property) {
    const int32_t off = property.Of(radar);
    return off >= 0 && R::IsLive(*reinterpret_cast<void* const*>(static_cast<uint8_t*>(radar) + off));
}

// UE TArray layout: data ptr @0, Num @8, Max @12.
uint8_t* ArrayData(void* desk, int32_t& num) {
    auto* base = reinterpret_cast<uint8_t*>(desk) + g_offPhysMods;
    num = *reinterpret_cast<int32_t*>(base + 8);
    return *reinterpret_cast<uint8_t**>(base);
}

}  // namespace

bool EnsureResolved() {
    if (g_resolved) return true;
    const auto now = Clock::now();
    if (now < g_nextTry) return false;
    g_nextTry = now + std::chrono::seconds(1);

    if (!ue_wrap::console_desk::EnsureResolved()) return false;
    if (!g_deskCls) g_deskCls = R::FindClass(L"analogDScreenTest_C");
    if (!g_deskCls) return false;
    if (g_offPhysMods < 0) g_offPhysMods = R::FindPropertyOffset(g_deskCls, L"physMods");
    if (!g_updPhysModsFn) g_updPhysModsFn = R::FindFunction(g_deskCls, L"updPhysMods");
    if (!g_moduleBaseCls) g_moduleBaseCls = R::FindClass(L"prop_physModule_C");
    if (!g_libCdo) g_libCdo = R::FindClassDefaultObject(L"lib_C");
    if (!g_physModToActorFn) {
        if (void* libCls = R::FindClass(L"lib_C"))
            g_physModToActorFn = R::FindFunction(libCls, L"physModToActor");
    }
    if (g_offPhysMods < 0 || !g_updPhysModsFn || !g_moduleBaseCls || !g_libCdo ||
        !g_physModToActorFn) {
        static bool s_warned = false;
        if (!s_warned) {
            s_warned = true;
            UE_LOGW("phys_mods: resolve incomplete (off=%d upd=%d base=%d lib=%d fn=%d) -- "
                    "backoff retry (log-once)",
                    g_offPhysMods >= 0 ? 1 : 0, g_updPhysModsFn ? 1 : 0,
                    g_moduleBaseCls ? 1 : 0, g_libCdo ? 1 : 0, g_physModToActorFn ? 1 : 0);
        }
        return false;
    }
    g_resolved = true;
    UE_LOGI("phys_mods: resolved (physMods@0x%X + updPhysMods + prop_physModule_C + "
            "lib.physModToActor)", g_offPhysMods);
    return true;
}

bool ReadArray(uint8_t out[kSlots]) {
    void* d = ue_wrap::console_desk::Instance();
    if (!d || !g_resolved) return false;
    int32_t num = 0;
    uint8_t* data = ArrayData(d, num);
    if (!data || num < 0) return false;
    std::memset(out, 0, kSlots);
    const int n = num < kSlots ? num : kSlots;
    std::memcpy(out, data, static_cast<size_t>(n));
    return true;
}

bool WriteArray(const uint8_t in[kSlots]) {
    void* d = ue_wrap::console_desk::Instance();
    if (!d || !g_resolved) return false;
    int32_t num = 0;
    uint8_t* data = ArrayData(d, num);
    if (!data || num < kSlots) {
        // The CDO array is fixed-12; a smaller live Num means the desk isn't
        // the shape we measured -- refuse rather than realloc engine memory.
        UE_LOGW("phys_mods: WriteArray refused (Num=%d < %d)", num, kSlots);
        return false;
    }
    std::memcpy(data, in, kSlots);
    return true;
}

bool CallUpdPhysMods() {
    void* d = ue_wrap::console_desk::Instance();
    if (!d || !g_updPhysModsFn) return false;
    ue_wrap::ParamFrame f(g_updPhysModsFn);
    return f.valid() && ue_wrap::Call(d, f);
}

bool IsModuleClass(void* cls) {
    if (!cls || !g_moduleBaseCls) return false;
    if (cls == g_moduleBaseCls) return true;
    void* base[1] = { g_moduleBaseCls };
    return R::IsDescendantOfAny(cls, base, 1);
}

void* SlotComponent(void* desk, int slot) {
    const int32_t off = desk ? g_slotsOff.Of(desk) : -1;
    if (off < 0) return nullptr;
    const uint8_t* base = reinterpret_cast<const uint8_t*>(desk) + off;
    void* const* data = *reinterpret_cast<void* const* const*>(base);
    const int32_t num = *reinterpret_cast<const int32_t*>(base + 8);
    return (data && slot >= 0 && slot < num) ? data[slot] : nullptr;
}

bool CallPlugInModule(void* desk, void* module, int slot, void* player) {
    void* fn = desk ? R::FindDispatchFunctionCached(R::ClassOf(desk), L"plugInModule") : nullptr;
    void* comp = SlotComponent(desk, slot);
    if (!fn || !comp || !module) return false;
    ue_wrap::ParamFrame f(fn);
    return f.valid() && f.Set<void*>(L"holdActor", module) && f.Set<void*>(L"slot", comp) &&
           f.Set<void*>(L"player", player) && ue_wrap::Call(desk, f);
}

bool CallPressSlot(void* desk, void* player, int slot) {
    void* comp = SlotComponent(desk, slot);
    if (!comp) {
        UE_LOGW("phys_mods: press on slot %d not made: the slot's component does not read", slot);
        return false;
    }
    return ue_wrap::desk_press::Press(desk, player, comp);
}

void* ClassForByte(uint8_t byte) {
    if (!g_resolved || byte >= kProbeMax) return nullptr;
    if (g_probed[byte]) return g_classForByte[byte];
    ue_wrap::ParamFrame f(g_physModToActorFn);
    if (!f.valid()) return nullptr;  // transient -- do NOT negative-cache
    f.Set<uint8_t>(L"physmod", byte);
    // __WorldContext: the lib CDO itself suffices for a pure class-map call
    // (the function only reads a static mapping -- bytecode-verified no world use
    // beyond the K2 boilerplate; passing the CDO matches the votv_lib pattern).
    f.Set<void*>(L"__WorldContext", g_libCdo);
    if (!ue_wrap::Call(g_libCdo, f)) return nullptr;  // transient call failure -- retry next event
    void* cls = f.Get<void*>(L"Actor");
    g_probed[byte] = true;  // latch only on a SUCCESSFUL call (a null result = a
    g_classForByte[byte] = cls;  // legit unmapped byte, cached as a negative)
    return cls;
}

bool IsModuleAllowed(uint8_t byte) {
    if (!g_resolved || byte == 0 || byte >= kProbeMax) return false;
    if (g_allowedAsked[byte]) return g_allowed[byte];
    void* desk = ue_wrap::console_desk::Instance();
    void* fn = desk ? R::FindDispatchFunctionCached(R::ClassOf(desk), L"isModuleAllowed") : nullptr;
    if (!fn) return false;
    ue_wrap::ParamFrame f(fn);
    if (!f.valid() || !f.Set<uint8_t>(L"ItemToFind", byte) || !ue_wrap::Call(desk, f)) return false;  // asked again
    g_allowed[byte] = f.Get<bool>(L"allowed");
    g_allowedAsked[byte] = true;  // a pure function of the byte: the answer holds
    return g_allowed[byte];
}

uint8_t ByteForClass(void* cls) {
    if (!cls) return 0;
    for (int b = 1; b < kProbeMax; ++b) {
        if (ClassForByte(static_cast<uint8_t>(b)) == cls) return static_cast<uint8_t>(b);
    }
    return 0;
}

void* RadarInstance() {
    void* world = ue_wrap::world_identity::CurrentWorld();
    if (!world) return nullptr;
    if (g_radar.StampedWorld() == world) {
        if (void* radar = g_radar.Get()) return radar;
    }
    if (void* cls = ue_wrap::object_index::ClassByName(L"panel_radar_C")) {
        // The base has one fixed radar panel. Ignore CDOs and actors left behind by travel.
        ue_wrap::object_index::ForEachInstance(cls, [](void* ctx, void* obj, int32_t) {
            if (ue_wrap::world_identity::WorldOf(obj) == ctx) g_radar.Set(obj);
        }, world);
    }
    return g_radar.StampedWorld() == world ? g_radar.Get() : nullptr;
}

bool IsRadarModuleAllowed(uint8_t byte) {
    // panel_radar_C.allowedModules in 0.9.0n lists the five contiguous radar enum values.
    return byte >= 22 && byte <= 26;
}

bool ReadRadarArray(void* radar, uint8_t out[kRadarSlots]) {
    const uint8_t* data = RadarArrayData(radar);
    if (!data) return false;
    std::memcpy(out, data, kRadarSlots);
    return true;
}

bool ApplyRadarArray(void* radar, const uint8_t in[kRadarSlots]) {
    uint8_t* data = RadarArrayData(radar);
    if (!data || !HasRadarObject(radar, g_radarScreensOff) || !HasRadarObject(radar, g_radarElementOff))
        return false;
    void* fn = ue_wrap::facts::ResolveOn(kRadarUpdate, R::ClassOf(radar)).Fn();
    if (!fn) return false;
    ue_wrap::ParamFrame frame(fn);
    if (!frame.valid()) return false;
    uint8_t before[kRadarSlots];
    std::memcpy(before, data, kRadarSlots);
    std::memcpy(data, in, kRadarSlots);
    if (ue_wrap::Call(radar, frame)) return true;
    if (uint8_t* live = RadarArrayData(radar)) std::memcpy(live, before, kRadarSlots);
    return false;
}

void ResetCache() {
    // The desk instance rides console_desk's own cache.
    g_radar.Reset();
}

}  // namespace ue_wrap::phys_mods
