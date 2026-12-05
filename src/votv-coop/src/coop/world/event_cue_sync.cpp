// coop/world/event_cue_sync.cpp -- see coop/world/event_cue_sync.h.
//
// The emitter component is the identity shared by the birth notification and
// the join census. Both paths deliver the same host weak serial for its life.

#include "coop/world/event_cue_sync.h"
#include "coop/world/locker_effects.h"
#include "coop/world/ambient_witness.h"
#include "coop/world/treehouse_sync.h"
#include "coop/world/agrav_sync.h"
#include "coop/world/lake_glow_sync.h"
#include "coop/world/arir_visit_sync.h"
#include "coop/world/tower_poof_sync.h"
#include "coop/world/white_door_sync.h"
#include "coop/world/gear_event_sync.h"
#include "coop/world/hole_story_sync.h"
#include "coop/world/black_fog_sync.h"

#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/world/vent_crawler_sync.h"
#include "coop/world/world_sound_sync.h"
#include "coop/world/weather_lightning.h"
#include "coop/world/sleep_event_sync.h"
#include "coop/creatures/orb_authority.h"

#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/component_calls.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/gc_pin.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/core/sdk_profile.h"
#include "ue_wrap/core/types.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>
#include <unordered_map>
#include <unordered_set>

namespace coop::event_cue_sync {
namespace {

namespace P  = ue_wrap::profile;
namespace R  = ue_wrap::reflection;
namespace GT = ue_wrap::game_thread;
namespace W  = ue_wrap::world_identity;

std::atomic<coop::net::Session*> g_session{nullptr};

// ---- the cue registry: cosmetic emitter cues -----------------------------------------
// These templates are unique to their effects. Both use unpooled emitters.
struct CueDef {
    const char* name;
    const wchar_t* templateName;
    const wchar_t* assetPath;
};
constexpr CueDef kCues[] = {
    { "starRain", L"eff_shootingStar_rain", L"/Game/particles/eff_shootingStar_rain.eff_shootingStar_rain" },
    { "stolasHeal", L"eff_stolasHeal", L"/Game/particles/eff_stolasHeal.eff_stolasHeal" },
};
constexpr int kCueCount = static_cast<int>(sizeof(kCues) / sizeof(kCues[0]));
constexpr uint32_t kEmitterEnd = 50;  // the host weak serial in occurrence identifies the exact component

// Resolved on demand (a cue's particle asset loads with the eventer's class): the templates for the
// replay and the join snapshot, the rows' names for the watch. Game thread. A template is held by a GC pin once it
// is found or loaded: the cue exists for the case that nothing else here references its emitter, and a raw pointer
// to an unreferenced asset dangles after the next collection.
ue_wrap::GcPin g_cueTemplates[kCueCount];
std::unordered_set<uint32_t> g_seen;
uint32_t g_seenWorld = 0;
struct Emitter {
    ue_wrap::CachedObjRef component;
    ue_wrap::CachedObjRef asset;
    int cue = 0;
    void Remember(void* psc, void* tmpl, int id) {
        component.Set(psc);
        asset.Set(tmpl);
        cue = id;
    }
    void* Current(void* world) const {
        void* psc = component.Get();
        void* tmpl = asset.Get();
        if (!world || !psc || !tmpl || W::WorldOf(psc) != world) return nullptr;
        return ue_wrap::engine::GetParticleSystemTemplate(psc) == tmpl ? psc : nullptr;
    }
};
std::unordered_map<uint32_t, Emitter> g_hostEmitters, g_clientEmitters;

bool ExpectedAsset(void* tmpl, int id) {
    if (!tmpl || !R::NameEquals(R::NameOf(tmpl), kCues[id].templateName)) return false;
    void* outer = R::OuterOf(tmpl);
    if (!outer) return false;
    const std::wstring& path = kCues[id].assetPath;
    const auto pkg = path.substr(0, path.find_last_of(L'.'));
    return R::NameEquals(R::NameOf(outer), pkg.c_str());
}

bool Active(void* component) {
    // A short lived unpooled PSC can still occupy its object-array slot after deactivation.
    static int32_t offset = -1;
    static uint8_t mask = 0;
    if (offset < 0) {
        void* cls = ue_wrap::object_index::ClassByName(P::name::ActorComponentClass);
        if (!cls || !R::FindBoolProperty(cls, L"bIsActive", offset, mask)) return true;
    }
    return (static_cast<const uint8_t*>(component)[offset] & mask) != 0;
}

bool StopClientEmitter(const Emitter& e) {
    // A late copy may have both running emitters and visible particles when the host's system
    // is already gone. K2_DestroyComponent checks the owner passed as its calling context.
    void* psc = e.Current(W::CurrentWorld());
    if (!psc) return true;
    ue_wrap::engine::SetComponentVisible(psc, false, false);
    if (!e.component.Alive()) return true;
    ue_wrap::component_calls::SetActive(psc, false, false);
    if (!e.component.Alive()) return true;
    void* cls = ue_wrap::object_index::ClassByName(P::name::ActorComponentClass);
    if (void* fn = cls ? R::FindFunction(cls, L"GetOwner") : nullptr) {
        ue_wrap::ParamFrame owner(fn);
        if (owner.valid() && owner.ParamOffset(L"ReturnValue") >= 0 && ue_wrap::Call(psc, owner)) {
            ue_wrap::engine::DestroyComponent(psc, owner.Get<void*>(L"ReturnValue"));
            if (!e.component.Alive()) return true;
        }
    }
    // Some components defer disposal. Read back the engine's visibility bit while it is live.
    int32_t off = -1; uint8_t mask = 0;
    void* sceneClass = ue_wrap::object_index::ClassByName(L"SceneComponent");
    return sceneClass && R::FindBoolProperty(sceneClass, L"bVisible", off, mask) &&
           !(static_cast<const uint8_t*>(psc)[off] & mask);
}

void SyncWorld() {
    (void)W::CurrentWorld();  // refresh Generation before deciding which world owns the tables
    const auto gen = W::Generation();
    if (g_seenWorld == gen) return;
    g_seenWorld = gen;
    g_hostEmitters.clear();
    g_clientEmitters.clear();  // the outgoing world owns these components and disposes of them
    g_seen.clear();
}

// Reflected spawn path (resolved once -- cloned from firefly_sync).
void* g_gameplayStaticsCdo = nullptr;
void* g_spawnEmitterFn     = nullptr;

std::atomic<unsigned> g_replays{0};  // emitters this peer replayed (ReplayCount)
std::atomic<unsigned> g_sent{0};     // cues the host broadcast, to every peer or to one (SentCount)
float g_lastSent[3]   = {};          // the place of the latest of each, written on the game thread
float g_lastReplay[3] = {};

// The born mode: the host's one object-index listener keeps each ParticleSystemComponent birth until the
// next tick, when its template (set after the birth) says whether it is a born cue's emitter.
struct Born { int32_t index; int32_t serial; };
std::vector<Born> g_born;                 // game thread: filled by the listener, emptied by DrainBorn
void* g_pscClass = nullptr;
bool g_listening = false;
bool g_listenRefused = false;
R::FName g_cueNames[kCueCount] = {};      // a born cue's template name, resolved once
bool g_cueNamesResolved = false;

// The template this call may use: the pinned one, else the object found now. A pin the engine's own root set refuses leaves
// the object to that owner and is used for this call only, never kept as a raw pointer.
void* CueTemplate(int cueId) {
    if (g_cueTemplates[cueId].Held()) return g_cueTemplates[cueId].Raw();
    void* found = R::FindObject(kCues[cueId].templateName, L"ParticleSystem");
    if (!ExpectedAsset(found, cueId)) return nullptr;
    g_cueTemplates[cueId].Pin(found);
    return found;
}

// A client whose game has not loaded a cue's emitter (no class that spawns it has stood here yet) loads it by its asset
// path for the replay: the host's cue is not dropped for what the client has not met. A load that found nothing is not
// tried again; one that found it is pinned, so the next replay finds it in CueTemplate.
bool g_loadTried[kCueCount] = {};
void* LoadCueTemplate(int cueId) {
    if (g_loadTried[cueId]) return nullptr;
    void* loaded = ue_wrap::asset_load::LoadObjectByPath(kCues[cueId].assetPath);
    if (loaded && !ExpectedAsset(loaded, cueId)) loaded = nullptr;
    if (loaded) g_cueTemplates[cueId].Pin(loaded);
    else g_loadTried[cueId] = true;
    UE_LOGI("event_cue: cue %d ('%s') emitter was not loaded here; loading %ls by its path %s", cueId, kCues[cueId].name,
            kCues[cueId].assetPath, loaded ? "found it" : "did not find it");
    return loaded;
}

bool ResolveSpawn() {
    if (g_gameplayStaticsCdo && g_spawnEmitterFn) return true;
    if (!g_gameplayStaticsCdo)
        g_gameplayStaticsCdo = R::FindClassDefaultObject(P::name::GameplayStaticsClass);
    if (g_gameplayStaticsCdo && !g_spawnEmitterFn) {
        if (void* cls = R::ClassOf(g_gameplayStaticsCdo))
            g_spawnEmitterFn = R::FindFunction(cls, L"SpawnEmitterAtLocation");
    }
    return g_gameplayStaticsCdo && g_spawnEmitterFn;
}

void Send(coop::net::Session& s, int slot, int cueId, const ue_wrap::FVector& loc, int32_t serial) {
    if (!serial) return;
    coop::net::EventCuePayload p{ static_cast<uint32_t>(cueId), loc.X, loc.Y, loc.Z, static_cast<uint32_t>(serial) };
    if (slot < 0) s.SendReliable(coop::net::ReliableKind::EventCue, &p, sizeof(p));
    else s.SendReliableToSlot(slot, coop::net::ReliableKind::EventCue, &p, sizeof(p));
    g_lastSent[0] = loc.X; g_lastSent[1] = loc.Y; g_lastSent[2] = loc.Z;
    g_sent.fetch_add(1, std::memory_order_relaxed);
}

// A born cue's template is matched by its name: the pointer lookup (CueTemplate) walks the object array
// on a miss, and every component born would ask. False until the string library resolves.
bool BornNamesReady() {
    if (g_cueNamesResolved) return true;
    if (!ue_wrap::fname_utils::Resolved()) return false;
    for (int i = 0; i < kCueCount; ++i)
        g_cueNames[i] = ue_wrap::fname_utils::StringToFName(kCues[i].templateName);
    g_cueNamesResolved = true;
    return true;
}

bool IsBornTemplate(void* tmpl, int cueId) {
    if (!tmpl || !g_cueNamesResolved) return false;
    const R::FName& n = R::NameOf(tmpl);
    return n.ComparisonIndex == g_cueNames[cueId].ComparisonIndex && n.Number == g_cueNames[cueId].Number &&
           ExpectedAsset(tmpl, cueId);
}

// The listener: a pointer compare of the class, and the birth kept. The object is not read here.
void OnBornCreated(void*, void*, void* cls, int32_t index) {
    if (cls != g_pscClass) return;
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || s->role() != coop::net::Role::Host) return;
    if (const int32_t serial = R::AllocateSlotSerial(index)) g_born.push_back({ index, serial });
}

void EnsureBornListener() {
    if (g_listening || g_listenRefused) return;
    if (!g_pscClass) g_pscClass = ue_wrap::object_index::ClassByName(L"ParticleSystemComponent");
    if (!g_pscClass) return;
    g_listening = ue_wrap::object_index::AddListener(
        ue_wrap::object_index::Listener{ nullptr, &OnBornCreated, nullptr });
    if (!g_listening) {
        g_listenRefused = true;
        UE_LOGE("event_cue: the object index has no free listener slot -- born cues are not sent");
    }
}

// HOST, each pump tick: the components born since the last one, each a born cue's emitter or not. With no
// peer connected there is no one to send to, and a joiner meets the live ones in the connect scan.
void DrainBorn(coop::net::Session& s) {
    if (g_born.empty()) return;
    if (!s.connected()) { g_born.clear(); return; }
    void* world = W::CurrentWorld();
    if (!world || !BornNamesReady()) return;
    for (const Born& b : g_born) {
        void* psc = R::ResolveWeakObject(b.index, b.serial);
        if (!psc || (R::SlotFlags(b.index) & R::slot_flags::NotYetReadable)) continue;
        void* tmpl = ue_wrap::engine::GetParticleSystemTemplate(psc);
        for (int i = 0; i < kCueCount; ++i) {
            if (!IsBornTemplate(tmpl, i)) continue;
            if (W::WorldOf(psc) != world || !Active(psc)) break;
            ue_wrap::FVector at;
            if (!ue_wrap::engine::TryGetComponentLocation(psc, at)) {
                UE_LOGW("event_cue: '%s' (cue %d) born, its place did not read -- not sent", kCues[i].name, i);
                break;
            }
            g_hostEmitters[b.serial].Remember(psc, tmpl, i);
            Send(s, -1, i, at, b.serial);
            UE_LOGI("event_cue: host broadcast '%s' (cue %d) born at (%.0f, %.0f, %.0f)", kCues[i].name, i,
                    at.X, at.Y, at.Z);
            break;
        }
    }
    g_born.clear();
}

void SendEnds(coop::net::Session& s) {
    if (!s.connected()) { g_hostEmitters.clear(); return; }
    void* world = W::CurrentWorld();
    if (!world) return;
    for (auto it = g_hostEmitters.begin(); it != g_hostEmitters.end();) {
        void* psc = it->second.Current(world);
        if (psc && Active(psc)) { ++it; continue; }
        const coop::net::EventCuePayload p{kEmitterEnd, 0.f, 0.f, 0.f, it->first};
        if (!s.SendReliable(coop::net::ReliableKind::EventCue, &p, sizeof(p))) { ++it; continue; }
        UE_LOGI("event_cue: host ended '%s' occurrence=%u", kCues[it->second.cue].name, it->first);
        it = g_hostEmitters.erase(it);
    }
}

}  // namespace

void Install(coop::net::Session* session) {
    coop::treehouse_sync::Install(session);
    coop::agrav_sync::Install(session);
    coop::lake_glow_sync::Install(session);
    coop::arir_visit_sync::Tick(session);
    coop::locker_effects::Tick(session);
    coop::ambient_witness::Tick(session);
    coop::tower_poof_sync::Install(session);
    coop::white_door_sync::Tick(session);
    coop::gear_event_sync::Tick(session);
    coop::hole_story_sync::Tick(session);
    coop::black_fog_sync::Tick(session);
    g_session.store(session, std::memory_order_release);
    SyncWorld();
    // The born mode is the host's alone: a client never takes the listener.
    if (session && session->role() == coop::net::Role::Host) {
        EnsureBornListener();
        DrainBorn(*session);
        SendEnds(*session);
    }
}

void OnReliable(const coop::net::EventCuePayload& payload) {
    if (!GT::IsGameThread()) { UE_LOGW("event_cue: OnReliable off-game-thread -- dropping"); return; }
    auto* peer=g_session.load(std::memory_order_acquire);
    if (peer && peer->role()==coop::net::Role::Client && coop::sleep_event_sync::OnCue(payload)) return;
    if (coop::treehouse_sync::OnCue(payload)) return;
    if (coop::agrav_sync::OnCue(payload)) return;
    if (coop::lake_glow_sync::OnCue(payload)) return;
    if (coop::arir_visit_sync::OnCue(payload)) return;
    if (coop::tower_poof_sync::OnCue(payload)) return;
    if (coop::black_fog_sync::OnCue(payload)) return;
    if (coop::hole_story_sync::OnCue(payload)) return;
    if (coop::vent_crawler_sync::OnCue(payload)) return;  // a crawl's start
    if (coop::weather_lightning::ApplyFlash(payload)) return;
    if (coop::world_sound_sync::OnCue(payload)) return;  // a sound cue, not an emitter
    auto* session = g_session.load(std::memory_order_acquire);
    if (!session || !session->connected() || session->role() != coop::net::Role::Client || !payload.occurrence) return;
    SyncWorld();
    void* world = W::CurrentWorld();
    if (!world || W::CurrentWorldKind() != W::WorldKind::Gameplay) return;
    if (payload.cueId == kEmitterEnd) {
        g_seen.insert(payload.occurrence);  // END before BEGIN also prevents replay
        auto it = g_clientEmitters.find(payload.occurrence);
        if (it != g_clientEmitters.end()) {
            void* psc = it->second.Current(world);
            const bool activeHere = psc && Active(psc);
            const bool closed = StopClientEmitter(it->second);
            UE_LOGI("event_cue: client ended '%s' occurrence=%u activeBefore=%d closed=%d", kCues[it->second.cue].name,
                    payload.occurrence, activeHere ? 1 : 0, closed ? 1 : 0);
            g_clientEmitters.erase(it);
        }
        return;
    }
    if (payload.cueId >= static_cast<uint32_t>(kCueCount)) {
        UE_LOGW("event_cue: OnReliable unknown cueId=%u (have %d cues) -- dropping (newer host?)",
                payload.cueId, kCueCount);
        return;
    }
    if (!std::isfinite(payload.x) || !std::isfinite(payload.y) || !std::isfinite(payload.z)) return;
    if (g_seen.count(payload.occurrence)) return;
    if (!ResolveSpawn()) {
        UE_LOGW("event_cue: OnReliable spawn path unresolved (cdo=%p fn=%p) -- dropping",
                g_gameplayStaticsCdo, g_spawnEmitterFn);
        return;
    }
    void* tmpl = CueTemplate(static_cast<int>(payload.cueId));
    if (!tmpl) tmpl = LoadCueTemplate(static_cast<int>(payload.cueId));
    if (!tmpl) {
        UE_LOGW("event_cue: cue %u ('%s') template not loaded on this peer -- dropping",
                payload.cueId, kCues[payload.cueId].name);
        return;
    }
    void* worldCtx = coop::players::Registry::Get().Local();
    if (!worldCtx || !R::IsLive(worldCtx) || W::WorldOf(worldCtx) != world) return;

    ue_wrap::FVector loc{ payload.x, payload.y, payload.z };
    ue_wrap::FVector scale{ 1.f, 1.f, 1.f };
    ue_wrap::FRotator rot{ 0.f, 0.f, 0.f };
    ue_wrap::ParamFrame f(g_spawnEmitterFn);
    if (!f.valid() || f.ParamOffset(L"ReturnValue") < 0) return;
    f.Set<void*>(L"WorldContextObject", worldCtx);
    f.Set<void*>(L"EmitterTemplate", tmpl);
    f.SetRaw(L"Location", &loc, sizeof(loc));
    f.SetRaw(L"Rotation", &rot, sizeof(rot));
    f.SetRaw(L"Scale", &scale, sizeof(scale));
    f.Set<bool>(L"bAutoDestroy", true);
    f.Set<uint8_t>(L"PoolingMethod", 0);       // EPSCPoolMethod::None
    f.Set<bool>(L"bAutoActivateSystem", true);
    if (!ue_wrap::Call(g_gameplayStaticsCdo, f)) {
        UE_LOGW("event_cue: '%s' (cue %u) replay dispatch FAILED", kCues[payload.cueId].name, payload.cueId);
        return;
    }
    g_seen.insert(payload.occurrence);  // a successful spawn is never repeated, even if it finished immediately
    void* psc = f.Get<void*>(L"ReturnValue");
    if (!psc || !R::IsLive(psc) || W::WorldOf(psc) != world || ue_wrap::engine::GetParticleSystemTemplate(psc) != tmpl)
        return;
    g_clientEmitters[payload.occurrence].Remember(psc, tmpl, static_cast<int>(payload.cueId));
    g_lastReplay[0] = payload.x; g_lastReplay[1] = payload.y; g_lastReplay[2] = payload.z;
    g_replays.fetch_add(1, std::memory_order_relaxed);
    UE_LOGI("event_cue: replayed '%s' (cue %u) at (%.0f, %.0f, %.0f)",
            kCues[payload.cueId].name, payload.cueId, payload.x, payload.y, payload.z);
}

void QueueConnectBroadcastForSlot(int peerSlot) {
    // HOST, at the joiner's world-ready. Each live cue emitter was sent when it spawned, and the
    // send gate dropped it for this still-loading slot; the gate opens in the same handler that
    // calls this, so every live one goes out here exactly once and every later one by its own send.
    if (!GT::IsGameThread()) return;
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || s->role() != coop::net::Role::Host) return;
    coop::weather_lightning::SendActiveFlash(peerSlot);
    coop::orb_authority::OnJoin(peerSlot);
    coop::treehouse_sync::OnJoin(peerSlot);
    coop::agrav_sync::OnJoin(peerSlot);
    coop::ambient_witness::OnJoin(peerSlot);
    coop::lake_glow_sync::OnJoin(peerSlot);
    coop::arir_visit_sync::OnJoin(peerSlot);
    coop::tower_poof_sync::OnJoin(peerSlot);
    coop::white_door_sync::OnJoin(peerSlot);
    coop::gear_event_sync::OnJoin(peerSlot);
    coop::hole_story_sync::OnJoin(peerSlot);
    coop::black_fog_sync::OnJoin(peerSlot);
    SyncWorld();
    struct Ctx { coop::net::Session* s; int slot; void* world; };
    Ctx ctx{ s, peerSlot, W::CurrentWorld() };
    if (!ctx.world) return;
    if (!BornNamesReady()) return;
    void* pscCls = ue_wrap::object_index::ClassByName(L"ParticleSystemComponent");
    if (!pscCls) return;
    ue_wrap::object_index::ForEachInstance(pscCls, [](void* c, void* psc, int32_t index) {
        auto& ctx = *static_cast<Ctx*>(c);
        if (!R::IsLiveByIndex(psc, index) || (R::SlotFlags(index) & R::slot_flags::NotYetReadable)) return;
        void* tmpl = ue_wrap::engine::GetParticleSystemTemplate(psc);
        for (int i = 0; i < kCueCount; ++i) {
            if (!IsBornTemplate(tmpl, i)) continue;
            if (W::WorldOf(psc) != ctx.world || !Active(psc)) return;
            ue_wrap::FVector at{};
            if (!ue_wrap::engine::TryGetComponentLocation(psc, at)) {
                UE_LOGW("event_cue: connect-snapshot -- live '%s' (cue %d), its place did not read -- not sent",
                        kCues[i].name, i);
                continue;
            }
            const int32_t serial = R::AllocateSlotSerial(index);
            if (!serial) return;
            g_hostEmitters[serial].Remember(psc, tmpl, i);
            Send(*ctx.s, ctx.slot, i, at, serial);
            UE_LOGI("event_cue: connect-snapshot -- re-sent live '%s' (cue %d) at (%.0f, %.0f, %.0f) to slot %d occurrence=%u",
                    kCues[i].name, i, at.X, at.Y, at.Z, ctx.slot, static_cast<uint32_t>(serial));
        }
    }, &ctx);
    // The common case (no event running) stays silent -- the per-cue line above is the diagnostic.
}

void OnDisconnect() {
    coop::treehouse_sync::Reset();
    coop::agrav_sync::Reset();
    coop::lake_glow_sync::Reset();
    coop::arir_visit_sync::Reset();
    coop::locker_effects::Reset();
    coop::ambient_witness::Reset();
    coop::tower_poof_sync::Reset();
    coop::white_door_sync::Reset();
    coop::gear_event_sync::Reset();
    coop::hole_story_sync::Reset();
    coop::black_fog_sync::Reset();
    g_session.store(nullptr, std::memory_order_release);
    g_born.clear();
    if (GT::IsGameThread()) for (auto& e : g_clientEmitters) StopClientEmitter(e.second);
    g_hostEmitters.clear();
    g_clientEmitters.clear();
    g_seen.clear();
    g_seenWorld = 0;
}

unsigned ReplayCount() { return g_replays.load(std::memory_order_relaxed); }
unsigned SentCount() { return g_sent.load(std::memory_order_relaxed); }

void LastReplayAt(float (&xyz)[3]) { for (int i = 0; i < 3; ++i) xyz[i] = g_lastReplay[i]; }
void LastSentAt(float (&xyz)[3]) { for (int i = 0; i < 3; ++i) xyz[i] = g_lastSent[i]; }

}  // namespace coop::event_cue_sync
