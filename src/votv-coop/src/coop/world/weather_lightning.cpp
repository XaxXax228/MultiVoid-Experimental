// coop/world/weather_lightning.cpp -- see coop/world/weather_lightning.h.

#include "coop/world/weather_lightning.h"
#include "coop/world/agrav_sync.h"

#include "coop/element/element.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/sdk_profile.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/engine.h"

#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/world_singleton.h"
#include <chrono>
#include <atomic>
#include <cstdint>

namespace coop::weather_lightning {
namespace {

namespace P = ue_wrap::profile;
namespace R = ue_wrap::reflection;
namespace GT = ue_wrap::game_thread;

// Atomic session pointer -- the POST observer is registered once but fires for the session
// lifetime; on Stop/Start the harness re-stores the new pointer via SetSession so the observer's
// role/connected checks read the current session. Acquire/release matches weather_sync's g_session
// pattern.
std::atomic<coop::net::Session*> g_session{nullptr};

UE_FACT_FN(kStrikeBegin, "weather_lightning", L"lightningStrike_C", L"ReceiveBeginPlay", Declared);
constexpr int kStrikeWatch=0x5354524b;
bool strikeWatch=false;
void OnStrikeStarted(const ue_wrap::script_gate::Call& call) {
    auto* session=g_session.load(std::memory_order_acquire);
    if (!session || session->role()!=coop::net::Role::Host || !session->AnyWorldReadyPeer()) return;
    ue_wrap::FVector at{};
    if (!call.object || ue_wrap::world_identity::WorldOf(call.object)!=ue_wrap::world_identity::CurrentWorld() ||
        !ue_wrap::engine::TryGetActorLocation(call.object,at)) return;
    net::LightningStrikePayload strike{};
    auto id=coop::players::Registry::Get().LocalPlayerElementId();
    strike.senderElementId=id==coop::element::kInvalidId?0u:id;
    strike.locX=at.X;strike.locY=at.Y;strike.locZ=at.Z;
    if (session->SendReliable(net::ReliableKind::LightningStrike,&strike,sizeof(strike)))
        UE_LOGI("weather: host lightning strike at %.0f %.0f %.0f",at.X,at.Y,at.Z);
}

// In 0.9.0n the strike tests these two game rules synchronously in BeginPlay,
// before branching to damage, loot and explosion creation. Its other branches
// drive the original per-camera flash, attenuated audio and light timeline.
struct StrikeRule {
    uint8_t* value=nullptr;
    uint8_t mask=0, previous=0;
    bool Resolve(void* mode,const wchar_t* name) {
        int off=-1;
        if (!mode || !R::FindBoolProperty(R::ClassOf(mode),name,off,mask)) return false;
        value=static_cast<uint8_t*>(mode)+off;
        previous=*value&mask;
        return true;
    }
    void Enable() const { *value|=mask; }
    ~StrikeRule() { if (value) *value=(*value&~mask)|previous; }
};

}  // namespace

void SetSession(coop::net::Session* session) {
    g_session.store(session, std::memory_order_release);
}

void RegisterHostObserver() {
    if (!strikeWatch) strikeWatch=ue_wrap::script_gate::WatchName(kStrikeBegin,kStrikeWatch,nullptr,&OnStrikeStarted);
}

namespace {
using FlashClock=std::chrono::steady_clock;
constexpr uint32_t kFlashCue=116;
ue_wrap::CachedObjRef cycleRef, skyPart, boltPart;
uint32_t flashWorld=0, flashSerial=0, lastFlash=0;
bool sendingFlash=false, showingFlash=false, delayedEnd=false;
bool oldSky=true, oldBolt=false, endSky=true, endBolt=false;
FlashClock::time_point flashUntil{};
FlashClock::time_point maskedUntil{};
bool sawUnlitBolt = false;
FlashCounts counts{};
bool Visible(void* part,bool& result) {
    if (!part) return false;
    static int off=-1; static uint8_t mask=0;
    if (off<0 && !R::FindBoolProperty(R::ClassOf(part),L"bVisible",off,mask)) return false;
    result=(static_cast<uint8_t*>(part)[off]&mask)!=0;
    return true;
}
bool Parts() {
    if (cycleRef.Get() && skyPart.Get() && boltPart.Get()) return true;
    auto* cycle=ue_wrap::world_singleton::Find(P::name::DaynightCycleClass);
    if (!cycle || ue_wrap::world_identity::WorldOf(cycle)!=ue_wrap::world_identity::CurrentWorld()) return false;
    static R::InstanceOffset sky(L"SkyLight_A"),bolt(L"lightning");
    auto component=[&](int off) -> void* {
        if (off<0) return nullptr;
        void* c=*reinterpret_cast<void**>(static_cast<char*>(cycle)+off);
        return c && R::IsLive(c)?c:nullptr;
    };
    void* a=component(sky.Of(cycle)),*b=component(bolt.Of(cycle));
    if (!a || !b) return false;
    cycleRef.Set(cycle); skyPart.Set(a); boltPart.Set(b);
    return true;
}
bool SetVisible(void* c,bool state) {
    bool current=false;
    if (!Visible(c,current)) return false;
    if (current==state) return true;
    ue_wrap::ParamFrame f(R::FindDispatchFunctionCached(R::ClassOf(c),L"SetVisibility"));
    return f.valid() && f.Set<bool>(L"bNewVisibility",state) && ue_wrap::Call(c,f) &&
           Visible(c,current) && current==state;
}
void EndFlash(bool sky,bool bolt) {
    if (SetVisible(skyPart.Get(),sky) && SetVisible(boltPart.Get(),bolt)) {
        ++counts.ends;
        UE_LOGI("storm: client flash cleared sky=%d bolt=%d",sky,bolt);
    }
    showingFlash=delayedEnd=false;
}
void ResetFlash() {
    if (showingFlash && cycleRef.Get() && ue_wrap::world_identity::WorldOf(cycleRef.Get())==ue_wrap::world_identity::CurrentWorld())
        EndFlash(oldSky,oldBolt);
    cycleRef.Reset();skyPart.Reset();boltPart.Reset();
    sendingFlash=showingFlash=delayedEnd=false;
    maskedUntil={};sawUnlitBolt=false;
    flashSerial=lastFlash=0;counts={};
}
void CheckFlashWorld() {
    (void)ue_wrap::world_identity::CurrentWorld();
    const auto world=ue_wrap::world_identity::Generation();
    if (world!=flashWorld) {ResetFlash();flashWorld=world;}
}
void SendFlash(net::Session& session,int slot,bool sky,bool bolt) {
    if (!++flashSerial) ++flashSerial;
    const net::EventCuePayload p{kFlashCue,sky?1.f:0.f,bolt?1.f:0.f,0.f,flashSerial};
    if (slot<0) session.SendReliable(net::ReliableKind::EventCue,&p,sizeof(p));
    else session.SendReliableToSlot(static_cast<uint8_t>(slot),net::ReliableKind::EventCue,&p,sizeof(p));
}
}
FlashCounts ObservedFlash() { return counts; } // game-thread counters after reading the actual components
void TickFlash() {
    auto* s=g_session.load(std::memory_order_acquire);
    if (!s || !s->running()) return;
    CheckFlashWorld();
    const bool client = s->role() == net::Role::Client;
    if (client && delayedEnd && FlashClock::now() >= flashUntil) EndFlash(endSky,endBolt);
    if ((client ? !s->connected() : !s->AnyWorldReadyPeer()) || !Parts()) return;
    bool sky,bolt;
    if (!Visible(skyPart.Get(),sky) || !Visible(boltPart.Get(),bolt)) return;
    // At the base blackout the native world can hide its sky components together
    // and then show every light, including the previously unlit 15-intensity
    // storm lamp. The native ligh() flash instead sets sky=false, bolt=true.
    // Restore only a bolt known to have been off before this ship encounter.
    const auto now = FlashClock::now();
    if (sky && !bolt) {
        sawUnlitBolt = true;
        maskedUntil = {};
    } else if (!sky && !bolt && sawUnlitBolt) {
        maskedUntil = now + std::chrono::seconds(2);
    } else if (!sky && bolt) {
        sawUnlitBolt = false;
        maskedUntil = {};
    } else if (sky && bolt && !showingFlash && now < maskedUntil) {
        coop::agrav_sync::View ship{};
        if (coop::agrav_sync::Inspect(ship) && ship.light && ship.hover && SetVisible(boltPart.Get(), false)) {
            bolt = false;
            maskedUntil = {};
            UE_LOGI("agrav: restored the pre-blackout storm lamp after the ship appeared");
        }
    }
    if (client) return;
    const bool active=!sky && bolt;
    if (active==sendingFlash) return;
    sendingFlash=active;
    if (active) ++counts.starts; else ++counts.ends;
    UE_LOGI("storm: host flash %s sky=%d bolt=%d",active?"visible":"cleared",sky,bolt);
    SendFlash(*s,-1,sky,bolt);
}
void SendActiveFlash(int slot) {
    CheckFlashWorld();
    auto* s=g_session.load(std::memory_order_acquire);
    bool sky,bolt;
    if (s && s->role()==net::Role::Host && Parts() && Visible(skyPart.Get(),sky) && Visible(boltPart.Get(),bolt) && !sky && bolt) {
        if (!sendingFlash) {sendingFlash=true;++counts.starts;SendFlash(*s,-1,sky,bolt);}
        else SendFlash(*s,slot,sky,bolt);
    }
}
bool ApplyFlash(const net::EventCuePayload& p) {
    if (p.cueId!=kFlashCue) return false;
    CheckFlashWorld();
    auto* s=g_session.load(std::memory_order_acquire);
    if (!s || s->role()!=net::Role::Client || !s->connected() || !p.occurrence ||
        (lastFlash && static_cast<int32_t>(p.occurrence-lastFlash)<=0) ||
        (p.x!=0.f && p.x!=1.f) || (p.y!=0.f && p.y!=1.f) || !Parts()) return true;
    lastFlash=p.occurrence;
    const bool sky=p.x==1.f,bolt=p.y==1.f;
    if (!sky && bolt) {
        if (!showingFlash && (!Visible(skyPart.Get(),oldSky) || !Visible(boltPart.Get(),oldBolt))) return true;
        if (!SetVisible(skyPart.Get(),false) || !SetVisible(boltPart.Get(),true)) {
            SetVisible(skyPart.Get(),oldSky);SetVisible(boltPart.Get(),oldBolt);return true;
        }
        if (!showingFlash) ++counts.starts;
        showingFlash=true; delayedEnd=false;
        flashUntil=FlashClock::now()+std::chrono::milliseconds(35);
        UE_LOGI("storm: client flash visible sky=0 bolt=1");
    } else if (showingFlash) {
        if (FlashClock::now()>=flashUntil) EndFlash(sky,bolt);
        else {endSky=sky;endBolt=bolt;delayedEnd=true;}
    }
    return true;
}

void OnDisconnect() {
    ResetFlash();
    if (strikeWatch) ue_wrap::script_gate::UnwatchName(kStrikeBegin,kStrikeWatch,nullptr,&OnStrikeStarted);
    strikeWatch=false;
    g_session.store(nullptr, std::memory_order_release);
}

void Apply(const coop::net::LightningStrikePayload& payload) {
    if (!GT::IsGameThread()) {
        UE_LOGW("weather: lightning Apply off-game-thread -- dropping");
        return;
    }
    auto* session=g_session.load(std::memory_order_acquire);
    if (!session || !session->connected() || session->role()!=net::Role::Client) return;
    auto* cls=ue_wrap::object_index::ClassByName(P::name::LightningStrikeClass);
    auto* mode=ue_wrap::world_singleton::Gamemode();
    StrikeRule explosion,environment;
    if (!cls || !explosion.Resolve(mode,L"debugLight_noExplosion") ||
        !environment.Resolve(mode,L"debugLight_noEnvDamage")) {
        UE_LOGW("weather: could not isolate lightning presentation in this world");
        return;
    }
    explosion.Enable();
    environment.Enable();
    const ue_wrap::FVector at{payload.locX,payload.locY,payload.locZ};
    if (ue_wrap::engine::SpawnActor(cls,at))
        UE_LOGI("weather: client lightning presentation at %.0f %.0f %.0f",at.X,at.Y,at.Z);
}

}  // namespace coop::weather_lightning
