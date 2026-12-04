// ue_wrap/world/skysphere.cpp -- see ue_wrap/world/skysphere.h. Engine access for the night-sky
// actor (Anewsky_C). The two actor offsets are resolved from the live class via reflection,
// with the Alpha 0.9.0-n values as logged fallbacks; saveSlot.moonPhase is resolved lazily, by
// name only, and stays inert if it cannot be found. Mirrors ue_wrap/world/daynightcycle.cpp's cache
// + resolve shape.

#include "ue_wrap/world/skysphere.h"
#include "ue_wrap/world/world_singleton.h"

#include "ue_wrap/actors/inventory.h"  // ResolveSaveSlot: moonPhase lives on the save, not the actor
#include "ue_wrap/core/call.h"         // ParamFrame + Call, to clear the BP's own moon-phase timer
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"

#include <atomic>
#include <cstdint>

namespace ue_wrap::skysphere {
namespace {

namespace R = reflection;
namespace E = engine;

std::atomic<bool> g_resolved{false};
int32_t g_skyCompOff     = -1;       // Anewsky_C::sky (UStaticMeshComponent*)
int32_t g_moonPhaseOff   = -1;       // Anewsky_C::moonPhase_mirror (float)
int32_t g_saveMoonOff    = -2;       // UsaveSlot_C::moonPhase (float); -2 = not looked at yet, -1 = looked and failed

constexpr int32_t kSkyCompOffFallback   = 0x0250;
constexpr int32_t kMoonPhaseOffFallback = 0x02BC;


// The `sky` UStaticMeshComponent pointer off the actor -- its WORLD rotation IS the visible
// star orientation. nullptr if unresolved / not present.
void* SkyComponent(void* newsky) {
    if (!newsky || g_skyCompOff < 0) return nullptr;
    return *reinterpret_cast<void* const*>(
        reinterpret_cast<const char*>(newsky) + g_skyCompOff);
}

}  // namespace

bool EnsureResolved() {
    if (g_resolved.load(std::memory_order_acquire)) return true;
    void* cls = R::FindClass(L"newsky_C");
    if (!cls) return false;  // not loaded yet -- caller retries

    int32_t skyOff = R::FindPropertyOffset(cls, L"sky");
    if (skyOff < 0) {
        UE_LOGW("skysphere: reflected sky offset not found -- using fallback 0x%04X", kSkyCompOffFallback);
        skyOff = kSkyCompOffFallback;
    }
    int32_t moonOff = R::FindPropertyOffset(cls, L"moonPhase_mirror");
    if (moonOff < 0) {
        UE_LOGW("skysphere: reflected moonPhase_mirror offset not found -- using fallback 0x%04X", kMoonPhaseOffFallback);
        moonOff = kMoonPhaseOffFallback;
    }

    g_skyCompOff     = skyOff;
    g_moonPhaseOff   = moonOff;
    g_resolved.store(true, std::memory_order_release);
    UE_LOGI("skysphere: resolved newsky_C=%p sky@0x%04X moonPhase_mirror@0x%04X",
            cls, skyOff, moonOff);
    return true;
}

void* Sky() {
    return EnsureResolved() ? world_singleton::Find(L"newsky_C") : nullptr;
}

bool ReadSky(FRotator& skyWorldRot, float& moonPhase) {
    void* sky = Sky();
    if (!sky || g_moonPhaseOff < 0) return false;
    void* comp = SkyComponent(sky);
    if (!comp) return false;
    skyWorldRot = E::GetComponentWorldRotation(comp);
    moonPhase = *reinterpret_cast<const float*>(
        reinterpret_cast<const char*>(sky) + g_moonPhaseOff);
    return true;
}

void ApplySky(const FRotator& skyWorldRot, float moonPhase) {
    void* sky = Sky();
    if (!sky || g_moonPhaseOff < 0) return;
    if (void* comp = SkyComponent(sky)) E::SetComponentWorldRotation(comp, skyWorldRot);
    // The phase goes to saveSlot.moonPhase and nowhere else. moonPhase_mirror is not a second
    // home for it: newsky's Tick re-assigns the mirror FROM saveSlot.moonPhase and then paints
    // the moon material from it, all in one straight-line block, so a write to the mirror has no
    // reader left.
    if (void* save = ue_wrap::inventory::ResolveSaveSlot()) {
        if (g_saveMoonOff == -2) {
            void* saveCls = R::ClassOf(save);
            g_saveMoonOff = saveCls ? R::FindPropertyOffset(saveCls, L"moonPhase") : -1;
            if (g_saveMoonOff < 0)
                UE_LOGW("skysphere: saveSlot.moonPhase offset unresolved -- the moon phase is "
                        "local-only on this peer");
            else
                UE_LOGI("skysphere: saveSlot.moonPhase@0x%04X", g_saveMoonOff);
        }
        if (g_saveMoonOff >= 0)
            *reinterpret_cast<float*>(reinterpret_cast<char*>(save) + g_saveMoonOff) = moonPhase;
    }
}

bool ReadSunIntensityMult(float& mult) {
    static R::InstanceOffset s_mult{L"sunIntensityMult"};
    void* sky = Sky();
    if (!sky) return false;
    const int32_t off = s_mult.Of(sky);
    if (off < 0) return false;
    mult = *reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(sky) + off);
    return true;
}

namespace {
void* HoleLight(void* sky) {
    static R::InstanceOffset offset{L"light_blackhole"};
    if (!sky) return nullptr;
    const int32_t off = offset.Of(sky);
    if (off < 0) return nullptr;
    void* light = *reinterpret_cast<void**>(static_cast<uint8_t*>(sky) + off);
    return light && R::IsLive(light) ? light : nullptr;
}
}  // namespace

bool ReadTeleportSky(bool& hidden, bool& visible) {
    void* sky = Sky();
    void* light = HoleLight(sky);
    if (!light) return false;
    int32_t off = -1;
    uint8_t mask = 0;
    if (!R::FindBoolProperty(R::ClassOf(sky), L"skyHidden", off, mask)) return false;
    hidden = (static_cast<uint8_t*>(sky)[off] & mask) != 0;
    if (!R::FindBoolProperty(R::ClassOf(light), L"bVisible", off, mask)) return false;
    visible = (static_cast<uint8_t*>(light)[off] & mask) != 0;
    return true;
}

bool ApplyTeleportSky(bool hidden, bool visible) {
    bool localHidden = false, localLight = false;
    if (!ReadTeleportSky(localHidden, localLight)) return false;
    void* sky = Sky();
    if (visible != localLight && !E::SetSceneComponentVisibility(HoleLight(sky), visible, false)) return false;
    if (hidden == localHidden) return true;
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(sky), L"skyVisibility");
    if (!fn) return false;
    ParamFrame frame(fn);
    return frame.valid() && frame.Set<bool>(L"bNewHidden", hidden) && Call(sky, frame);
}

bool ReadEye(bool& eye) {
    void* sky = Sky();
    if (!sky) return false;
    // The bool's place is the class's layout, the same in every world, so it is found once.
    static int32_t sOff = -2;
    static uint8_t sMask = 0;
    if (sOff == -2) {
        int32_t off = -1;
        sOff = R::FindBoolProperty(R::ClassOf(sky), L"eye", off, sMask) ? off : -1;
        if (sOff < 0) UE_LOGW("skysphere: newsky_C.eye did not resolve by name -- the eye cannot be read");
    }
    if (sOff < 0) return false;
    eye = (*(reinterpret_cast<const uint8_t*>(sky) + sOff) & sMask) != 0;
    return true;
}

bool CallSetEye(bool eye) {
    void* sky = Sky();
    void* fn = sky ? R::FindDispatchFunctionCached(R::ClassOf(sky), L"setEye") : nullptr;
    if (!fn) return false;
    ue_wrap::ParamFrame f(fn);
    if (!f.valid() || !f.Set<bool>(L"eye", eye)) return false;
    return ue_wrap::Call(sky, f);
}

}  // namespace ue_wrap::skysphere
