// coop/world/world_sound_sync.cpp -- see coop/world/world_sound_sync.h.

#include "coop/world/world_sound_sync.h"
#include "coop/world/black_fog_sync.h"

#include "coop/config/config.h"
#include "coop/config/config_registry.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/props/prop_sound.h"
#include "coop/session/join_progress.h"
#include "coop/session/net_pump.h"

#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/core/ufunction_hook.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_audio.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/world/keyed_objects.h"
#include "ue_wrap/world/world_singleton.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>

namespace coop::world_sound_sync {
namespace {

namespace R = ue_wrap::reflection;
namespace H = ue_wrap::ufunction_hook;

UE_FACT_FN(kRowPlaySound2D, "world_sound_sync", L"GameplayStatics", L"PlaySound2D", Dispatch);
UE_FACT_FN(kRowKnock, "world_sound_sync", L"kocker_C", L"knock", Declared);
UE_FACT_FN(kRowRoar, "world_sound_sync", L"trigger_bigmRoar_C", L"runTrigger", Declared);
UE_FACT_FN(kRowPlacedSound, "world_sound_sync", L"trigger_sound_C", L"runTrigger", Declared);
UE_FACT_FN(kAttachedSound, "world_sound_sync", L"GameplayStatics", L"SpawnSoundAttached", Declared);

// As the sky's own calls play them.
constexpr float kEarthVolume = 1.5f;
constexpr float kEarthPitch = 0.f;
// The sounds load with the sky's class, so a world is asked every few seconds at first; a world that lacks them is asked at
// a growing gap up to a minute (each ask is a search of the object array), and its third miss is said once.
constexpr int kResolveSaidAt = 3;
constexpr int kResolveGapSec = 5;
constexpr int kResolveGapMaxSec = 60;
using Clock = std::chrono::steady_clock;

std::atomic<coop::net::Session*> g_session{nullptr};
H::PreNativeCallback g_cb = nullptr;
void* g_fn = nullptr;       // PlaySound2D, once the hook is on
int32_t g_offSound = -1;
int32_t g_offVolume = -1;
bool g_armed = false;
// The two sounds' objects, found per world: the hook compares the Sound argument's pointer and never reads it, a client
// hands one to the engine to play.
ue_wrap::CachedObjRef g_soundIn;
ue_wrap::CachedObjRef g_soundOut;
uint32_t g_soundsWorld = 0;
int g_tries = 0;
Clock::time_point g_nextTry{};
Counts g_c;

bool g_knockWatch = false;
uint32_t g_lastKnockSent = 0;
uint32_t g_lastKnockReceived = 0;
ue_wrap::CachedObjRef g_knockSound;
ue_wrap::CachedObjRef g_knockAttenuation;
bool g_roarWatch = false;
bool g_placedSoundWatch = false;
constexpr uint32_t kFirstPlacedSoundCue = 123;  // 123/124 toe trap, 125 shack howl
constexpr uint32_t kHoofprintsSound = 2;
constexpr const wchar_t* kHoofprintsBoxKey = L"Qq7kBcfAC7lwu3eckjDH3g";
constexpr const wchar_t* kPlacedSoundKeys[] = {
    L"Wdo_w8zkMfhMS4t_OTnddw", L"vibiRAzZMlcJgp8d0xBnqQ", L"Fx4kclR7D-t9gbcAVP2J_w",
};
uint32_t g_lastPlacedSound[std::size(kPlacedSoundKeys)]{};
uint32_t g_hoofprintsSent = 0;
void* g_applyingRoar = nullptr;
uint32_t g_lastRoar = 0, g_earthSent = 0, g_lastEarth = 0;
constexpr uint32_t kAlienJumpSound = 105;
UE_FACT_FN(kVehicleTeleport,"world_sound_sync",L"ATV_C",L"teleportVehicle",Declared);
constexpr uint32_t kVehicleDeparts=114, kVehicleArrives=115, kThunder=117;
uint32_t thunderSent=0,thunderReceived=0,thunderPlayed=0;
uint32_t vehicleSent=0,vehicleReceived=0;
bool vehicleWatch=false;
constexpr uint32_t kEggKnock = 109, kSolarDown = 110;
uint32_t g_eggSent = 0, g_eggReceived = 0, g_solarSent = 0, g_solarReceived = 0;
uint32_t g_jumpSent = 0, g_jumpReceived = 0;
bool g_jumpHook = false;
constexpr uint32_t kFleshStep = 106, kFleshArrival = 107, kFleshShake = 108;
uint32_t g_fleshSent = 0, g_fleshReceived = 0;

bool Newer(uint32_t value, uint32_t previous) {
    const uint32_t delta = value - previous;
    return value && (!previous || (delta && delta < 0x80000000u));
}

// The cooked alienJump has one attached one-shot. Capture the actual audio component's
// position so each listener gets the game's attenuation from the selected ambush location.
void OnAttachedSound(void*, void* source, void* audio) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!ue_wrap::game_thread::IsGameThread() || !s || !s->connected() ||
        s->role() != coop::net::Role::Host || !source || !audio || !s->AnyWorldReadyPeer() ||
        ue_wrap::world_identity::WorldOf(source) != ue_wrap::world_identity::CurrentWorld()) return;
    const auto cls = R::NameOf(R::ClassOf(source));
    const bool egg = R::NameEquals(cls,L"trigger_arirEgg_C");
    if (!egg && !R::NameEquals(cls,L"alienJump_C")) return;
    ue_wrap::FVector at{};
    if (!ue_wrap::engine::TryGetComponentLocation(audio, at)) return;
    auto& sequence = egg ? g_eggSent : g_jumpSent;
    if (!++sequence) ++sequence;
    const coop::net::EventCuePayload p{egg ? kEggKnock : kAlienJumpSound,at.X,at.Y,at.Z,sequence};
    if (s->SendReliable(coop::net::ReliableKind::EventCue,&p,sizeof(p)))
        UE_LOGI("world_sound: %s sound %u sent at %.0f %.0f %.0f",egg ? "arirEgg" : "alienJump",p.occurrence,at.X,at.Y,at.Z);
}
// Only the placed vehicle prank calls teleportVehicle between its two spatial sounds.
void VehicleSound(const ue_wrap::script_gate::Call& call,bool arrives) {
    auto* session=g_session.load(std::memory_order_acquire);
    if (!session || session->role()!=coop::net::Role::Host || !session->AnyWorldReadyPeer() ||
        !call.callerObject || !R::IsLive(call.callerObject) || R::ClassNameOf(call.callerObject)!=L"trigger_vehtp_C" ||
        ue_wrap::world_identity::WorldOf(call.object)!=ue_wrap::world_identity::CurrentWorld()) return;
    ue_wrap::FVector at{};
    if (!ue_wrap::engine::TryGetActorLocation(call.object,at)) return;
    if (!++vehicleSent) ++vehicleSent;
    const coop::net::EventCuePayload p{arrives?kVehicleArrives:kVehicleDeparts,at.X,at.Y,at.Z,vehicleSent};
    session->SendReliable(coop::net::ReliableKind::EventCue,&p,sizeof(p));
}
ue_wrap::script_gate::Verdict BeforeVehicle(const ue_wrap::script_gate::Call& call) {
    VehicleSound(call,false); return ue_wrap::script_gate::Verdict::Run;
}
void AfterVehicle(const ue_wrap::script_gate::Call& call) { VehicleSound(call,true); }

void PlayAlienJump(const coop::net::EventCuePayload& p) {
    if (!Newer(p.occurrence,g_jumpReceived) || !(std::fabs(p.x)<=coop::net::kMaxCoord &&
        std::fabs(p.y)<=coop::net::kMaxCoord && std::fabs(p.z)<=coop::net::kMaxCoord)) return;
    void* local = coop::players::Registry::Get().Local();
    if (!local || !coop::net_pump::IsInAnnouncedWorld(local)) return;
    g_jumpReceived = p.occurrence;
    void* sound = ue_wrap::asset_load::LoadObjectByPath(L"/Game/audio/effects/outsideAlien-08.outsideAlien-08");
    void* attenuation = ue_wrap::asset_load::LoadObjectByPath(L"/Game/audio/misc/att_default.att_default");
    if (sound && attenuation && ue_wrap::engine::PlaySoundAtLocation(local,sound,{p.x,p.y,p.z},attenuation,3.f,1.f))
        UE_LOGI("world_sound: alienJump sound %u played at %.0f %.0f %.0f",p.occurrence,p.x,p.y,p.z);
}

// TB_event_bigmRoar fires runTrigger after its armed overlap. The entire body plays
// s_call2 at its fixed world position and shakes the viewer's local camera.
ue_wrap::script_gate::Verdict OnRoarPre(const ue_wrap::script_gate::Call& call) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (s && s->connected() && s->role() == coop::net::Role::Client &&
        call.object != g_applyingRoar && coop::net_pump::IsInAnnouncedWorld(call.object))
        return ue_wrap::script_gate::Verdict::Cancel;
    return ue_wrap::script_gate::Verdict::Run;
}

void OnRoarPost(const ue_wrap::script_gate::Call& call) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->connected() || s->role() != coop::net::Role::Host || !s->AnyWorldReadyPeer() ||
        ue_wrap::world_identity::WorldOf(call.object) != ue_wrap::world_identity::CurrentWorld()) return;
    if (++g_c.roarsSent == 0) ++g_c.roarsSent;
    const coop::net::EventCuePayload p{kCueRoar, 0.f, 0.f, 0.f, g_c.roarsSent};
    if (s->SendReliable(coop::net::ReliableKind::EventCue, &p, sizeof(p)))
        UE_LOGI("world_sound: host roar %u fired", p.occurrence);
}

void PlayRoar(const coop::net::EventCuePayload& p) {
    if (!Newer(p.occurrence, g_lastRoar)) return;
    void* actor = ue_wrap::world_singleton::Find(L"trigger_bigmRoar_C");
    if (!actor || !coop::net_pump::IsInAnnouncedWorld(actor)) return;
    void* fn = R::FindFunction(R::ClassOf(actor), L"runTrigger");
    if (!fn) return;
    ue_wrap::ParamFrame frame(fn);
    if (!frame.valid()) return;
    g_lastRoar = p.occurrence;
    g_applyingRoar = actor;
    const bool played = ue_wrap::Call(actor, frame);
    g_applyingRoar = nullptr;
    if (played) {
        ++g_c.roarsPlayed;
        UE_LOGI("world_sound: client roar %u dispatched", p.occurrence);
    }
}

// The placed audio components own the position, pitch and attenuation. Replay each native
// activation edge, including the toe trap's delayed sound and the shack box's one shot.
void OnPlacedSoundPost(const ue_wrap::script_gate::Call& call) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || s->role() != coop::net::Role::Host || !s->AnyWorldReadyPeer() ||
        ue_wrap::world_identity::WorldOf(call.object) != ue_wrap::world_identity::CurrentWorld()) return;
    static R::ParamOffset index(L"index");
    const int offset = index.Of(call.function);
    if (offset < 0 || !call.locals || *reinterpret_cast<const int32_t*>(call.locals + offset) != 0) return;
    const auto name = R::NameOf(call.object);
    const bool hoofprints = R::NameEquals(name, L"trigger_sound3_2");
    if (!hoofprints && !R::NameEquals(name, L"trigger_sound2") && !R::NameEquals(name, L"trigger_sound_2")) return;
    if (hoofprints) {
        static R::ParamOffset owner(L"owner");
        const int offset = owner.Of(call.function);
        void* box = ue_wrap::keyed_objects::Resolve(kHoofprintsBoxKey);
        if (offset < 0 || !box || *reinterpret_cast<void* const*>(call.locals + offset) != box) return;
    }
    for (uint32_t i = 0; i < std::size(kPlacedSoundKeys); ++i) {
        if ((i == kHoofprintsSound) != hoofprints ||
            call.object != ue_wrap::keyed_objects::Resolve(kPlacedSoundKeys[i])) continue;
        auto& sequence = hoofprints ? g_hoofprintsSent : g_c.toeSent[i];
        if (!++sequence) ++sequence;
        const coop::net::EventCuePayload cue{kFirstPlacedSoundCue + i, 0.f, 0.f, 0.f, sequence};
        if (s->SendReliable(coop::net::ReliableKind::EventCue, &cue, sizeof(cue))) {
            if (hoofprints) UE_LOGI("world_sound: Howling Hoofprints sound sent (%u)", sequence);
            else UE_LOGI("world_sound: toeStab native sound %u sent (%u)", i, sequence);
        }
        return;
    }
}

void PlayPlacedSound(const coop::net::EventCuePayload& p) {
    const auto i = p.cueId - kFirstPlacedSoundCue;
    if (!Newer(p.occurrence, g_lastPlacedSound[i])) return;
    void* actor = ue_wrap::keyed_objects::Resolve(kPlacedSoundKeys[i]);
    if (!actor || !R::NameEquals(R::NameOf(R::ClassOf(actor)), L"trigger_sound_C") ||
        !coop::net_pump::IsInAnnouncedWorld(actor)) {
        UE_LOGW("world_sound: placed sound %u (%u) could not resolve key '%ls' in the ready world",
                i, p.occurrence, kPlacedSoundKeys[i]);
        return;
    }
    ue_wrap::ParamFrame frame(R::FindDispatchFunctionCached(R::ClassOf(actor), L"runTrigger"));
    if (!frame.valid() || !frame.Set<int32_t>(L"index", 0)) return;
    g_lastPlacedSound[i] = p.occurrence;
    if (ue_wrap::Call(actor, frame)) {
        if (i == kHoofprintsSound) {
            UE_LOGI("world_sound: Howling Hoofprints sound dispatched (%u)", p.occurrence);
        } else {
            ++g_c.toePlayed[i];
            UE_LOGI("world_sound: toeStab native sound %u dispatched (%u)", i, p.occurrence);
        }
    }
}

// kocker_C::knock plays one positional cue. Observe each actual call, including ones
// after a peer joins mid-sequence. The actor's overlap and delays run on the host.
void OnKnockPost(const ue_wrap::script_gate::Call& call) {
    auto* session = g_session.load(std::memory_order_acquire);
    if (!session || !session->connected() || session->role() != coop::net::Role::Host) return;
    ue_wrap::FVector at{};
    if (!ue_wrap::engine::TryGetActorLocation(call.object, at)) return;
    if (++g_lastKnockSent == 0) ++g_lastKnockSent;
    const coop::net::EventCuePayload cue{kCueVentKnock, at.X, at.Y, at.Z, g_lastKnockSent};
    if (session->SendReliable(coop::net::ReliableKind::EventCue, &cue, sizeof(cue))) {
        g_c.knockSentId = cue.occurrence;
        UE_LOGI("vent_knock: sent %u at %.1f %.1f %.1f", cue.occurrence, at.X, at.Y, at.Z);
    }
}

void PlayKnock(const coop::net::EventCuePayload& p) {
    // The reliable lane is ordered. A duplicate or an old knock cannot start a second sound.
    if (!Newer(p.occurrence, g_lastKnockReceived)) return;
    if (!(std::fabs(p.x) <= coop::net::kMaxCoord && std::fabs(p.y) <= coop::net::kMaxCoord &&
          std::fabs(p.z) <= coop::net::kMaxCoord)) return;
    g_lastKnockReceived = p.occurrence;
    void* local = coop::players::Registry::Get().Local();
    if (!local || ue_wrap::world_identity::CurrentWorldKind() != ue_wrap::world_identity::WorldKind::Gameplay)
        return;
    if (!g_knockSound.Alive())
        g_knockSound.Set(ue_wrap::asset_load::LoadObjectByPath(L"/Game/audio/effects/metalDoorKnock_Cue.metalDoorKnock_Cue"));
    if (!g_knockAttenuation.Alive())
        g_knockAttenuation.Set(ue_wrap::asset_load::LoadObjectByPath(L"/Game/audio/misc/att_default_noAO.att_default_noAO"));
    void* sound = g_knockSound.Get();
    void* attenuation = g_knockAttenuation.Get();
    if (!sound || !attenuation) {
        UE_LOGW("vent_knock: could not resolve the sound and attenuation for %u", p.occurrence);
        return;
    }
    if (!ue_wrap::engine::PlaySoundAtLocation(local, sound, {p.x, p.y, p.z}, attenuation, 1.f, 0.5f)) {
        UE_LOGW("vent_knock: failed audio dispatch for %u", p.occurrence);
        return;
    }
    g_c.knockPlayedId = p.occurrence;
    ++g_c.knocksPlayed;
    UE_LOGI("vent_knock: dispatched %u at %.1f %.1f %.1f", p.occurrence, p.x, p.y, p.z);
}

// The drill's red arms: the host sends no cue for the sky's sounds, and no faucet click is played here.
bool EarthOff() {
    static const bool off = coop::config::ResolveFlag(coop::config_registry::rows::world_sound_earth_off);
    return off;
}
bool FaucetOff() {
    static const bool off = coop::config::ResolveFlag(coop::config_registry::rows::world_sound_faucet_off);
    return off;
}

// Before the original plays: the sky's tp plays earthTP_in and, twenty seconds on, earthTP_out, each 2D, so only the
// machine whose scheduler ran tp hears them. The Sound argument is the identity; the caller is the sky's own Blueprint.
ue_wrap::script_gate::Verdict OnPlaySound2DPre(void* /*context*/, void* source, const uint8_t* parms) {
    void* const sound = *reinterpret_cast<void* const*>(parms + g_offSound);
    auto* owner = g_session.load(std::memory_order_acquire);
    const bool thunder = sound && source && ue_wrap::game_thread::IsGameThread() &&
        R::NameEquals(R::NameOf(sound),L"thunder_Cue") && R::IsLive(source) &&
        R::NameEquals(R::NameOf(R::ClassOf(source)),L"daynightCycle_C") &&
        ue_wrap::world_identity::WorldOf(source)==ue_wrap::world_identity::CurrentWorld();
    if (thunder && owner && owner->running()) {
        if (owner->role()==coop::net::Role::Client) return ue_wrap::script_gate::Verdict::Cancel;
        if (owner->AnyWorldReadyPeer()) {
            if (!++thunderSent) ++thunderSent;
            const coop::net::EventCuePayload cue{kThunder,0.f,0.f,0.f,thunderSent};
            owner->SendReliable(coop::net::ReliableKind::EventCue,&cue,sizeof(cue));
            UE_LOGI("storm: host native thunder %u",thunderSent);
        }
        return ue_wrap::script_gate::Verdict::Run;
    }
    const bool solar = sound && source && ue_wrap::game_thread::IsGameThread() && R::NameEquals(R::NameOf(sound),L"powerDown") &&
        R::IsLive(source) && R::NameEquals(R::NameOf(R::ClassOf(source)),L"trigger_solarBoom_C") &&
        ue_wrap::world_identity::WorldOf(source)==ue_wrap::world_identity::CurrentWorld();
    // The direct solar replay still runs its deterministic grid branch. Its sound is the same host edge as a nested crystal blackout.
    if (owner && owner->role()==coop::net::Role::Client)
        return solar ? ue_wrap::script_gate::Verdict::Cancel : ue_wrap::script_gate::Verdict::Run;
    if (solar) {
        auto* session=owner;
        if (session && session->role()==coop::net::Role::Host && session->AnyWorldReadyPeer()) {
            if (!++g_solarSent) ++g_solarSent;
            const coop::net::EventCuePayload cue{kSolarDown,0.f,0.f,0.f,g_solarSent};
            session->SendReliable(coop::net::ReliableKind::EventCue,&cue,sizeof(cue));
        }
    }
    if (sound && g_offVolume>=0 && R::NameEquals(R::NameOf(sound),L"blackFog_thump"))
        coop::black_fog_sync::HostThump(source,*reinterpret_cast<const float*>(parms+g_offVolume));
    if (sound && source && ue_wrap::game_thread::IsGameThread() && R::IsLive(source) &&
        R::NameEquals(R::NameOf(R::ClassOf(source)),L"event_fleshRain_C")) {
        auto* s = g_session.load(std::memory_order_acquire);
        if (s && s->role()==coop::net::Role::Host && s->AnyWorldReadyPeer() &&
            ue_wrap::world_identity::WorldOf(source)==ue_wrap::world_identity::CurrentWorld()) {
            const auto name=R::NameOf(sound);
            const auto cue=R::NameEquals(name,L"piramid_step_far-01") ? kFleshStep :
                (R::NameEquals(name,L"chamberAppear") ? kFleshArrival : 0);
            if (cue) {
                if (!++g_fleshSent) ++g_fleshSent;
                const coop::net::EventCuePayload p{cue,0.f,0.f,0.f,g_fleshSent};
                if (s->SendReliable(coop::net::ReliableKind::EventCue,&p,sizeof(p)))
                    UE_LOGI("world_sound: flesh rain sound %u sent",cue);
                // The very next native call shakes around the host camera at this instant.
                if (cue==kFleshArrival) {
                    void* camera=ue_wrap::world_singleton::Find(L"PlayerCameraManager");
                    ue_wrap::FVector at{};
                    if (camera && ue_wrap::engine::TryGetActorLocation(camera,at)) {
                        if (!++g_fleshSent) ++g_fleshSent;
                        const coop::net::EventCuePayload shake{kFleshShake,at.X,at.Y,at.Z,g_fleshSent};
                        s->SendReliable(coop::net::ReliableKind::EventCue,&shake,sizeof(shake));
                    }
                }
            }
        }
        return ue_wrap::script_gate::Verdict::Run;
    }
    if (!sound || (!g_soundIn.Is(sound) && !g_soundOut.Is(sound))) return ue_wrap::script_gate::Verdict::Run;
    if (!source || !R::IsLive(source) || R::ClassNameOf(source) != L"newsky_C") return ue_wrap::script_gate::Verdict::Run;
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->connected() || s->role() != coop::net::Role::Host) return ue_wrap::script_gate::Verdict::Run;
    ++g_c.matched;
    if (EarthOff()) return ue_wrap::script_gate::Verdict::Run;
    const bool in = g_soundIn.Is(sound);
    coop::net::EventCuePayload p{};
    p.cueId = in ? kCueEarthIn : kCueEarthOut;
    if (++g_earthSent == 0) ++g_earthSent;
    p.occurrence = g_earthSent;
    if (s->SendReliable(coop::net::ReliableKind::EventCue, &p, sizeof(p))) ++g_c.sent;
    UE_LOGI("world_sound: the sky's %hs sound -- EventCue sent (#%u)", in ? "earthTP_in" : "earthTP_out", g_c.sent);
    return ue_wrap::script_gate::Verdict::Run;
}

bool Play2D(const wchar_t* soundName, void* asset, float volume=kEarthVolume, float pitch=kEarthPitch) {
    void* const local = coop::players::Registry::Get().Local();
    void* const statics = R::FindClassDefaultObject(L"GameplayStatics");
    void* const fn = statics ? R::FindDispatchFunctionCached(R::ClassOf(statics), L"PlaySound2D") : nullptr;
    if (!local || !asset || !fn) {
        UE_LOGW("world_sound: %ls did not resolve -- no sound", soundName);
        return false;
    }
    ue_wrap::ParamFrame f(fn);
    if (!f.valid() || !f.Set<void*>(L"WorldContextObject", local) || !f.Set<void*>(L"Sound", asset) ||
        !f.Set<float>(L"VolumeMultiplier", volume) || !f.Set<float>(L"PitchMultiplier", pitch))
        return false;
    return ue_wrap::Call(statics, f);
}

// The hook goes on once for the process; the host arms it while its session runs, so a client and a single-player game
// pay one load and a branch on every sound. A row that is not resolved yet is asked again each tick; a refusal after it
// is definite (the function has no Sound parameter, or the hook cannot go on) and ends the asking, said once.
bool g_installFailed = false;
void InstallHook() {
    if (g_fn || g_installFailed) return;
    const ue_wrap::facts::Resolved fn = ue_wrap::facts::Resolve(kRowPlaySound2D);
    if (!fn) return;
    const int32_t off = R::FindParamOffset(fn.Fn(), L"Sound");
    if (off < 0 || !H::InstallPreHook(fn, &OnPlaySound2DPre, /*armed=*/false)) {
        g_installFailed = true;
        UE_LOGE("world_sound: no pre hook on PlaySound2D (Sound offset %d) -- the sky's sounds stay the host's", off);
        return;
    }
    g_cb = &OnPlaySound2DPre;
    g_offSound = off;
    g_offVolume = R::FindParamOffset(fn.Fn(),L"VolumeMultiplier");
    g_fn = fn.Fn();
}

// A new world forgets the assets of the one before and its asking schedule.
void ForgetOtherWorld() {
    const uint32_t world = ue_wrap::world_identity::Generation();
    if (world == g_soundsWorld) return;
    g_soundsWorld = world;
    g_soundIn.Reset();
    g_soundOut.Reset();
    g_tries = 0;
    g_nextTry = {};
}

bool HaveSounds() { return g_soundIn.Alive() && g_soundOut.Alive(); }

// One search of the object array for whichever of the two is not held. True when both are.
bool FindSounds() {
    if (!g_soundIn.Alive()) g_soundIn.Set(R::FindObject(L"earthTP_in", L"SoundWave"));
    if (!g_soundOut.Alive()) g_soundOut.Set(R::FindObject(L"earthTP_out", L"SoundWave"));
    return HaveSounds();
}

// The two sounds' objects, asked at a gap that grows while the world's sky has not loaded them.
void ResolveSounds() {
    ForgetOtherWorld();
    if (HaveSounds()) return;
    const Clock::time_point now = Clock::now();
    if (now < g_nextTry) return;
    const int gapSec = std::min(kResolveGapMaxSec, kResolveGapSec << std::min(g_tries, 4));
    g_nextTry = now + std::chrono::seconds(gapSec);
    ++g_tries;
    if (!FindSounds() && g_tries == kResolveSaidAt)
        UE_LOGW("world_sound: earthTP_in or earthTP_out is not in this world yet (in=%p out=%p) -- asked again at a growing gap",
                g_soundIn.Raw(), g_soundOut.Raw());
}

}  // namespace

void Install(coop::net::Session* session) {
    g_session.store(session, std::memory_order_release);
    if (!vehicleWatch && session && session->role()==coop::net::Role::Host)
        vehicleWatch=ue_wrap::script_gate::WatchName(kVehicleTeleport,0x56545053,&BeforeVehicle,&AfterVehicle);
    if (!g_jumpHook && session && session->role() == coop::net::Role::Host) {
        const auto fn = ue_wrap::facts::Resolve(kAttachedSound);
        if (fn) g_jumpHook = H::InstallPostHook(fn, &OnAttachedSound);
    }
    if (!g_knockWatch && session && session->role() == coop::net::Role::Host)
        g_knockWatch = ue_wrap::script_gate::WatchName(kRowKnock, 0x4b4e4f43, nullptr, &OnKnockPost);
    if (!g_roarWatch)
        g_roarWatch = ue_wrap::script_gate::WatchName(kRowRoar, 0x524f4152, &OnRoarPre, &OnRoarPost);
    if (!g_placedSoundWatch && session && session->role() == coop::net::Role::Host)
        g_placedSoundWatch = ue_wrap::script_gate::WatchName(kRowPlacedSound, 0x544f4553, nullptr, &OnPlacedSoundPost);
    InstallHook();
    const bool connected = session && session->connected();
    // The two sounds are found on either role: the host compares them in its hook, a client plays them for a cue.
    if (connected) ResolveSounds();
    if (!g_fn) return;
    const bool want = connected;
    if (want != g_armed && H::SetArmed(g_fn, g_cb, want)) g_armed = want;
}

unsigned ThunderCount(bool host) { return host?thunderSent:thunderPlayed; }
bool OnCue(const coop::net::EventCuePayload& p) {
    if (p.cueId==kThunder) {
        auto* session=g_session.load(std::memory_order_acquire);
        void* local=coop::players::Registry::Get().Local();
        if (!session || session->role()!=coop::net::Role::Client || !local || !coop::net_pump::IsInAnnouncedWorld(local) ||
            !Newer(p.occurrence,thunderReceived)) return true;
        thunderReceived=p.occurrence;
        auto* sound=ue_wrap::asset_load::LoadObjectByPath(L"/Game/audio/ambience/thunder_Cue.thunder_Cue");
        if (sound && Play2D(L"thunder_Cue",sound,1.f,1.f)) {
            ++thunderPlayed;
            UE_LOGI("storm: client played native thunder %u",p.occurrence);
        }
        return true;
    }
    if (p.cueId==kVehicleDeparts || p.cueId==kVehicleArrives) {
        auto* session=g_session.load(std::memory_order_acquire);
        void* local=coop::players::Registry::Get().Local();
        if (!session || session->role()!=coop::net::Role::Client || !local || !coop::net_pump::IsInAnnouncedWorld(local) ||
            !Newer(p.occurrence,vehicleReceived) || !(std::fabs(p.x)<=coop::net::kMaxCoord && std::fabs(p.y)<=coop::net::kMaxCoord &&
            std::fabs(p.z)<=coop::net::kMaxCoord)) return true;
        vehicleReceived=p.occurrence;
        void* sound=ue_wrap::asset_load::LoadObjectByPath(L"/Game/audio/effects/vehicletp.vehicletp");
        void* att=ue_wrap::asset_load::LoadObjectByPath(L"/Game/audio/misc/att_far_noAO.att_far_noAO");
        if (sound && att && ue_wrap::engine::PlaySoundAtLocation(local,sound,{p.x,p.y,p.z},att,2.f,1.f))
            UE_LOGI("world_sound: vehtp %s at %.1f %.1f %.1f",p.cueId==kVehicleArrives?"arrival":"departure",p.x,p.y,p.z);
        return true;
    }
    if (p.cueId == kSolarDown || p.cueId == kEggKnock) {
        auto* session=g_session.load(std::memory_order_acquire);
        void* local=coop::players::Registry::Get().Local();
        if (!session || session->role()!=coop::net::Role::Client || !local || !coop::net_pump::IsInAnnouncedWorld(local)) return true;
        const bool egg=p.cueId==kEggKnock;
        auto& last=egg ? g_eggReceived : g_solarReceived;
        if (!Newer(p.occurrence,last)) return true;
        last=p.occurrence;
        bool played=false;
        if (egg && std::fabs(p.x)<=coop::net::kMaxCoord && std::fabs(p.y)<=coop::net::kMaxCoord && std::fabs(p.z)<=coop::net::kMaxCoord) {
            void* sound=ue_wrap::asset_load::LoadObjectByPath(L"/Game/audio/effects/metalDoorKnock_Cue.metalDoorKnock_Cue");
            void* att=ue_wrap::asset_load::LoadObjectByPath(L"/Game/audio/misc/att_far_noAO.att_far_noAO");
            played=sound && att && ue_wrap::engine::PlaySoundAtLocation(local,sound,{p.x,p.y,p.z},att,1.f,1.f);
        } else if (!egg) {
            void* sound=ue_wrap::asset_load::LoadObjectByPath(L"/Game/audio/effects/powerDown.powerDown");
            played=sound && Play2D(L"powerDown",sound,2.f,1.f);
        }
        if (played) UE_LOGI("world_sound: %s sound %u played",egg ? "arirEgg" : "solar",p.occurrence);
        return true;
    }
    if (p.cueId >= kFleshStep && p.cueId <= kFleshShake) {
        auto* s = g_session.load(std::memory_order_acquire);
        void* local = coop::players::Registry::Get().Local();
        if (!s || !s->connected() || s->role()!=coop::net::Role::Client || !local ||
            !coop::net_pump::IsInAnnouncedWorld(local) || !Newer(p.occurrence,g_fleshReceived)) return true;
        g_fleshReceived=p.occurrence;
        if (p.cueId == kFleshShake) {
            if (!(std::fabs(p.x)<=coop::net::kMaxCoord && std::fabs(p.y)<=coop::net::kMaxCoord &&
                  std::fabs(p.z)<=coop::net::kMaxCoord)) return true;
            void* statics=R::FindClassDefaultObject(L"GameplayStatics");
            void* shake=ue_wrap::asset_load::LoadObjectByPath(L"/Game/meshes/piramid/piramidPingShake.piramidPingShake_C");
            if (!statics || !shake) return true;
            ue_wrap::ParamFrame f(R::FindDispatchFunctionCached(R::ClassOf(statics),L"PlayWorldCameraShake"));
            const ue_wrap::FVector at{p.x,p.y,p.z};
            if (f.valid() && f.Set<void*>(L"WorldContextObject",local) && f.Set<void*>(L"Shake",shake) &&
                f.SetRaw(L"Epicenter",&at,sizeof(at)) && f.Set<float>(L"InnerRadius",10000.f) &&
                f.Set<float>(L"OuterRadius",10000.f) && f.Set<float>(L"Falloff",1.f))
                ue_wrap::Call(statics,f);
            return true;
        }
        const bool step=p.cueId==kFleshStep;
        void* asset=ue_wrap::asset_load::LoadObjectByPath(step ?
            L"/Game/audio/effects/piramid_step_far-01.piramid_step_far-01" :
            L"/Game/audio/effects/chamberAppear.chamberAppear");
        if (asset) {
            ue_wrap::engine::PlaySound2D(local,asset,step?10.f:1.f,step?0.f:0.5f,0.f,true);
            UE_LOGI("world_sound: flesh rain sound %u dispatched",p.cueId);
        }
        return true;
    }
    if (p.cueId == kAlienJumpSound) {
        auto* s = g_session.load(std::memory_order_acquire);
        if (s && s->connected() && s->role() == coop::net::Role::Client) PlayAlienJump(p);
        return true;
    }
    if (p.cueId == kCueRoar) {
        auto* s = g_session.load(std::memory_order_acquire);
        if (s && s->connected() && s->role() == coop::net::Role::Client) PlayRoar(p);
        return true;
    }
    if (p.cueId >= kFirstPlacedSoundCue && p.cueId < kFirstPlacedSoundCue + std::size(kPlacedSoundKeys)) {
        auto* s = g_session.load(std::memory_order_acquire);
        if (s && s->connected() && s->role() == coop::net::Role::Client) PlayPlacedSound(p);
        return true;
    }
    if (p.cueId == kCueVentKnock) {
        auto* s = g_session.load(std::memory_order_acquire);
        if (s && s->connected() && s->role() == coop::net::Role::Client) PlayKnock(p);
        return true;
    }
    if (p.cueId != kCueEarthIn && p.cueId != kCueEarthOut) return false;
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || s->role() != coop::net::Role::Client) return true;
    if (!Newer(p.occurrence, g_lastEarth)) return true;
    g_lastEarth = p.occurrence;
    ++g_c.received;
    const bool in = p.cueId == kCueEarthIn;
    const wchar_t* const name = in ? L"earthTP_in" : L"earthTP_out";
    // A cue is an event: a world that is up gets one search now when an asset is not held, and the asset it plays is
    // this world's.
    const bool worldUp = ue_wrap::world_identity::CurrentWorldKind() == ue_wrap::world_identity::WorldKind::Gameplay;
    if (worldUp) {
        ForgetOtherWorld();
        if (!HaveSounds()) FindSounds();
    } else {
        UE_LOGW("world_sound: the cue came while no gameplay world is up -- not played");
    }
    const bool played = worldUp && Play2D(name, (in ? g_soundIn : g_soundOut).Get());
    if (played) ++g_c.played;
    UE_LOGI("world_sound: %ls %hs (#%u)", name, played ? "played" : "NOT played", g_c.played);
    return true;
}

void OnFaucetChanged(void* faucet) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->connected() || FaucetOff()) return;
    // A joiner's first states are the host's world arriving, not a press: the connect replay the host sends at the
    // announce lands inside the join's own window, from the announce to the host's SnapshotComplete, in which the join
    // cover is up.
    if (s->role() == coop::net::Role::Client &&
        (!coop::net_pump::HasAnnouncedWorldReady() || coop::join_progress::Active()))
        return;
    if (!coop::prop_sound::PlayFaucetClick(faucet)) return;   // the said refusal; no click is counted for it
    ++g_c.clicks;
    UE_LOGI("world_sound: faucet click played (#%u)", g_c.clicks);
}

Counts GetCounts() { return g_c; }

void OnDisconnect() {
    thunderSent=thunderReceived=thunderPlayed=0;
    vehicleSent=vehicleReceived=0;
    g_eggSent = g_eggReceived = g_solarSent = g_solarReceived = 0;
    g_fleshSent = g_fleshReceived = 0;
    g_jumpSent = g_jumpReceived = 0;
    g_lastRoar = g_lastEarth = g_earthSent = 0;
    std::fill_n(g_lastPlacedSound, std::size(g_lastPlacedSound), 0u);
    g_hoofprintsSent = 0;
    g_lastKnockSent = 0;
    g_lastKnockReceived = 0;
    g_knockSound.Reset();
    g_knockAttenuation.Reset();
    if (g_c.sent || g_c.received || g_c.played || g_c.clicks)
        UE_LOGI("world_sound: session end -- sent=%u received=%u played=%u clicks=%u", g_c.sent, g_c.received, g_c.played,
                g_c.clicks);
    g_c = Counts{};
    // The hook stays on the process but is disarmed: a single-player game after a host session pays only the forwarder.
    if (g_fn && g_armed && H::SetArmed(g_fn, g_cb, false)) g_armed = false;
    g_session.store(nullptr, std::memory_order_release);
}

}  // namespace coop::world_sound_sync
