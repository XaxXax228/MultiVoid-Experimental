#include "coop/player/client_model.h"
#include "coop/player/players_registry.h"

#include "coop/player/skin_effects.h"
#include "coop/player/skin_registry.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/gc_pin.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/actors/puppet.h"
#include "ue_wrap/core/reflection.h"

#include <chrono>
#include <cstdint>
#include <list>
#include <map>
#include <utility>

namespace coop::client_model {

namespace {

// Per-name asset cache. A load MISS is remembered with a TIMESTAMP: re-probes
// are throttled (kMissRetryMs), never latched forever -- the forever-latch was
// the "peer sees my model with the wrong texture" field root: a
// skin applied EARLY on a joining machine (world still loading, pak mounting)
// could miss ONE load, latch `tried`, and render the mesh with no atlas for the
// whole session while the wearer's own machine (warm world) looked fine. A HIT
// is revalidated by its engine weak serial, including reuse of the same slot and address.
struct CachedAsset {
    ue_wrap::CachedObjRef ref;
    bool     tried = false;
    uint64_t lastTryMs = 0;
};

// A missing asset re-probes at most this often (a burst of puppet spawns costs
// one LoadObjectByPath per name per window; a transient join-window miss heals
// on the next apply/converge pass instead of sticking for the session).
constexpr uint64_t kMissRetryMs = 5000;

uint64_t NowMs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

std::map<std::string, CachedAsset> g_meshCache;
std::map<std::string, CachedAsset> g_texCache;
std::list<ue_wrap::GcPin> g_meshPins;
std::list<ue_wrap::GcPin> g_texPins;

// A puppet is destroyed before its slot reconnects. Keep at most one lobby's worth
// of recently used meshes and atlases resident across that gap. Only non-world
// assets enter these lists; the engine owns anything already rooted.
void KeepRecent(std::list<ue_wrap::GcPin>& recent, void* asset) {
    for (auto it = recent.begin(); it != recent.end(); ++it) {
        if (it->Raw() == asset) {
            recent.splice(recent.begin(), recent, it);
            return;
        }
    }
    if (ue_wrap::reflection::InternalFlagsOf(asset) & ue_wrap::reflection::slot_flags::RootSet) return;
    ue_wrap::GcPin pin(asset);
    if (!pin.Held()) return;
    recent.push_front(std::move(pin));
    if (recent.size() > players::kMaxPeers) recent.pop_back();
}

std::wstring Widen(const std::string& ascii) {
    return std::wstring(ascii.begin(), ascii.end());  // names are validated ASCII
}

void* ResolveCached(std::map<std::string, CachedAsset>& cache, const std::string& name,
                    const std::wstring& path, const char* what, const wchar_t* expectedClass,
                    std::list<ue_wrap::GcPin>& recent) {
    namespace R = ue_wrap::reflection;
    CachedAsset& c = cache[name];
    if (void* cached = c.ref.Get()) {
        KeepRecent(recent, cached);
        return cached;
    }
    if (c.ref.Raw()) {
        UE_LOGI("client_model: cached %s for skin '%s' was GC'd -- re-loading", what, name.c_str());
        c.ref.Reset();
        c.tried = false;  // the asset existed before; re-probe
    }
    const uint64_t now = NowMs();
    if (c.tried && (now - c.lastTryMs) < kMissRetryMs) return nullptr;  // known-missing: throttled
    c.tried = true;
    c.lastTryMs = now;
    void* obj = ue_wrap::asset_load::LoadObjectByPath(path.c_str());
    if (obj && R::ClassNameOf(obj) != expectedClass) {
        UE_LOGW("client_model: skin '%s' resolved its %s to a different asset class", name.c_str(), what);
        return nullptr;
    }
    if (obj) {
        c.ref.Set(obj);
        KeepRecent(recent, obj);
        UE_LOGI("client_model: skin '%s' %s ready (%p)", name.c_str(), what, obj);
    } else {
        UE_LOGW("client_model: skin '%s' %s NOT loadable (pak absent on this machine?) -- "
                "native kel fallback", name.c_str(), what);
    }
    return obj;
}

}  // namespace

bool IsNativeSkin(const std::string& name) {
    return name.empty() || name == coop::skins::kNativeSkinName;
}

void* GetSkinMesh(const std::string& name) {
    if (IsNativeSkin(name) || !coop::skins::IsValidSkinName(name)) return nullptr;
    // Builtin kerfur skins: the game's own kerfurOmegaV1_Skeleton bodies,
    // loaded by asset path (no pak; materials ship with the mesh).
    if (const wchar_t* builtin = coop::skins::BuiltinSkinPath(name))
        return ResolveCached(g_meshCache, name, builtin, "mesh", L"SkeletalMesh", g_meshPins);
    const std::wstring w = Widen(name);
    // Package <name>, object kerfurOmega_KelSkin: the converter splices every
    // model into the kel-skin template and does not rename the export
    // under its own package; the package path disambiguates from the
    // game's own kerfurOmega_KelSkin.
    return ResolveCached(g_meshCache, name,
                         L"/Game/Mods/VOTVCoop/" + w + L".kerfurOmega_KelSkin", "mesh", L"SkeletalMesh", g_meshPins);
}

void* GetSkinTexture(const std::string& name) {
    if (IsNativeSkin(name) || !coop::skins::IsValidSkinName(name)) return nullptr;
    if (coop::skins::BuiltinSkinPath(name)) return nullptr;  // builtins carry their own materials
    const std::wstring w = Widen(name);
    return ResolveCached(g_texCache, name,
                         L"/Game/Mods/VOTVCoop/tex_" + w + L".tex_" + w, "texture", L"Texture2D", g_texPins);
}

namespace {
// Did the resolver DECLINE to ask, rather than ask and fail? Mirrors ResolveCached's own
// throttle test, so the two cannot drift into different ideas of "known missing".
bool ProbeWasThrottled(std::map<std::string, CachedAsset>& cache, const std::string& name) {
    auto it = cache.find(name);
    if (it == cache.end()) return false;           // never asked at all -> a real answer follows
    const CachedAsset& c = it->second;
    return !c.ref.Raw() && c.tried && (NowMs() - c.lastTryMs) < kMissRetryMs;
}
}  // namespace

Wearable CanWearSkin(const std::string& name) {
    // Ships with the game: no pak to be missing.
    if (IsNativeSkin(name) || coop::skins::BuiltinSkinPath(name)) return Wearable::Yes;
    // SAMPLED BEFORE THE PROBE, and the order is the whole point. `GetSkinMesh` REFRESHES
    // the throttle stamp when it asks and fails, so asking afterwards always says "throttled"
    // -- which made this function answer `Unknown` forever for a genuinely absent skin and
    // `No` never. Measured on a real run: a host whose ini named a missing pak never degraded
    // its body and never told the player.
    const bool meshDeclined = ProbeWasThrottled(g_meshCache, name);
    if (!GetSkinMesh(name)) return meshDeclined ? Wearable::Unknown : Wearable::No;
    // THE ATOMIC PAIR the apply insists on -- see ApplySkinToBody: a pak skin's mesh without
    // its atlas renders in the kel material, so the apply defers, and a gate that stopped at
    // the mesh would promise something the apply refuses.
    const bool texDeclined = ProbeWasThrottled(g_texCache, name);
    if (!GetSkinTexture(name)) return texDeclined ? Wearable::Unknown : Wearable::No;
    return Wearable::Yes;
}

bool ApplySkinToBody(void* mainPlayerActor, const std::string& name, void* nativeMesh) {
    namespace E = ue_wrap::engine;
    namespace Pup = ue_wrap::puppet;
    if (!mainPlayerActor) return false;

    void* comps[2] = { Pup::GetMeshPlayerVisibleComponent(mainPlayerActor),
                       Pup::GetNativeBodyMeshComponent(mainPlayerActor) };

    if (IsNativeSkin(name)) {
        if (!nativeMesh) {
            UE_LOGW("client_model: dr_kel apply on %p but no native mesh captured yet -- skipped",
                    mainPlayerActor);
            return false;
        }
        int done = 0;
        for (void* comp : comps) {
            if (!comp) continue;
            if (E::SetSkeletalMesh(comp, nativeMesh)) ++done;
            // Clear a previous skin's MID override so kel renders its own material.
            E::SetComponentMaterial(comp, 0, nullptr);
        }
        UE_LOGI("client_model: %p -> native dr_kel body (%d/2 slots, material override cleared)",
                mainPlayerActor, done);
        // Tear down a previous builtin skin's effect rig (face actor / light /
        // particles) -- dr_kel wears none.
        if (done > 0) coop::skin_effects::Apply(mainPlayerActor, name);
        return done > 0;
    }

    void* mesh = GetSkinMesh(name);
    if (!mesh) return false;  // pak missing here -- keep the current body (logged in resolver)
    // ATOMIC pair for pak skins: a pak skin's mesh without its atlas
    // texture is the "wrong texture / wrong UV" field report -- the mesh swap
    // landed and the tex miss cleared the slot-0 override, so the model rendered
    // in the kel material. Builtins carry their own materials (no tex by design);
    // for a pak skin, defer the WHOLE apply until both halves resolve -- the
    // caller keeps the previous body and the throttled retry heals the pair.
    if (!coop::skins::BuiltinSkinPath(name) && !GetSkinTexture(name)) {
        UE_LOGW("client_model: skin '%s' mesh ready but atlas tex not yet loadable -- "
                "deferring the apply (retry heals; no mesh-without-tex render)", name.c_str());
        return false;
    }
    int done = 0;
    for (void* comp : comps) {
        if (!comp) continue;
        if (E::SetSkeletalMesh(comp, mesh)) ++done;
    }
    // Slot-0 MID 'tex' override on both slots (inst_kel4_body is a MIC of
    // mat_object_sk whose diffuse is the 'tex' param -- no cooked material needed).
    // No texture (builtin kerfur skins carry their OWN materials) -> CLEAR the
    // slot-0 override instead, or a previous pak skin's MID atlas stays painted
    // over the builtin's material.
    int bound = 0;
    void* tex = GetSkinTexture(name);
    for (void* comp : comps) {
        if (!comp) continue;
        if (tex) {
            void* mid = E::CreateDynamicMaterialInstance(comp, 0);
            if (mid && E::SetTextureParameterValue(mid, L"tex", tex)) ++bound;
        } else {
            E::SetComponentMaterial(comp, 0, nullptr);
        }
    }
    UE_LOGI("client_model: %p -> skin '%s' (mesh %d/2 slots, %s)",
            mainPlayerActor, name.c_str(), done,
            tex ? "atlas tex bound" : "own materials (override cleared)");
    // The skin is more than the mesh for builtin kerfur skins: rebuild the
    // variant's effect rig (RT face / alive glow / particles / step FX) --
    // AFTER the material override pass above so the rig's slot writes land on
    // the final material state. Non-builtins tear a previous rig down.
    if (done > 0) coop::skin_effects::Apply(mainPlayerActor, name);
    return done > 0;
}

}  // namespace coop::client_model
