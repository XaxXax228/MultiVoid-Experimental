#include "coop/world/black_fog_sync.h"
#include "coop/net/session.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/ufunction_hook.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_audio.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/world_singleton.h"
#include "ue_wrap/facts/function_row.h"
#include <algorithm>
#include <chrono>
#include <cmath>

namespace coop::black_fog_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace W = ue_wrap::world_identity;
namespace E = ue_wrap::engine;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr unsigned kCue = 53;
constexpr unsigned kThump = 54, kWhisper = 55;
UE_FACT_FN(kSpawnSound,"black_fog_sync",L"GameplayStatics",L"SpawnSoundAtLocation",Dispatch);
UE_FACT_FN(kDelay,"black_fog_sync",L"KismetSystemLibrary",L"Delay",Declared);
net::Session* session = nullptr;
ue_wrap::CachedObjRef mirror;
uint32_t generation = 0, sequence = 0, received = 0;
bool spawning = false, targetActive = false, lastActive = false, sent = false;
float targetAlpha = 0, lastAlpha = 0;
float whisperGain = 0;
uint32_t soundSent = 0, soundReceived = 0;
bool soundHook = false;
void* delayFunction = nullptr;
float appliedAlpha = -1;
bool warnedGate=false;
Clock::time_point next{}, refresh{}, retry{};

void* ObjectField(void* obj, R::InstanceOffset& field) {
    if (!obj) return nullptr;
    const int off = field.Of(obj);
    if (off < 0) return nullptr;
    void* value = *reinterpret_cast<void**>(static_cast<uint8_t*>(obj) + off);
    return value && R::IsLive(value) ? value : nullptr;
}
void* HostActor() {
    static R::InstanceOffset field(L"blackFog");
    void* fog = ObjectField(ue_wrap::world_singleton::Gamemode(), field);
    return fog && R::NameEquals(R::NameOf(R::ClassOf(fog)), L"blackFog_C") &&
        W::WorldOf(fog) == W::CurrentWorld() ? fog : nullptr;
}
bool ReadMaterial(void* actor, float& alpha) {
    static R::InstanceOffset material(L"dynmat");
    static R::FName parameter{};
    if (!parameter.ComparisonIndex) parameter = ue_wrap::fname_utils::StringToFName(L"alpha");
    void* mid = ObjectField(actor, material);
    return mid && parameter.ComparisonIndex && E::GetScalarParameterValue(mid, parameter, alpha) &&
           std::isfinite(alpha);
}
bool Project(void* actor, float alpha) {
    static R::InstanceOffset scalar(L"a"), material(L"dynmat"), mode(L"gamemode");
    const int off = scalar.Of(actor);
    if (off < 0 || !ObjectField(actor, material) || !ObjectField(actor, mode)) return false;
    ue_wrap::ParamFrame set(R::FindDispatchFunctionCached(R::ClassOf(actor), L"set"));
    if (!set.valid()) return false;
    *reinterpret_cast<float*>(static_cast<uint8_t*>(actor) + off) = alpha;
    // The native setter updates the postprocess, bird gate and every local ambience trigger.
    return ue_wrap::Call(actor, set);
}
ue_wrap::script_gate::Verdict OnDelay(void*,void* source,const uint8_t*) {
    return spawning && source && R::NameEquals(R::NameOf(R::ClassOf(source)),L"blackFog_C")
        ? ue_wrap::script_gate::Verdict::Cancel : ue_wrap::script_gate::Verdict::Run;
}
bool ArmClockGate() {
    if (!delayFunction) {
        const auto fn=ue_wrap::facts::Resolve(kDelay);
        if (!fn || !ue_wrap::ufunction_hook::InstallPreHook(fn,&OnDelay,false)) return false;
        delayFunction=fn.Fn();
    }
    return ue_wrap::ufunction_hook::SetArmed(delayFunction,&OnDelay,true);
}
void ClearMirror() {
    void* actor = mirror.Get();
    if (actor && mirror.StampedWorld() == W::CurrentWorld()) {
        Project(actor,0);
        void* cdo = R::FindClassDefaultObject(L"GameplayStatics");
        ue_wrap::ParamFrame f(cdo ? R::FindFunction(R::ClassOf(cdo),L"DeactivateReverbEffect") : nullptr);
        if (f.valid() && f.Set<void*>(L"WorldContextObject",actor) &&
            f.Set<R::FName>(L"TagName",ue_wrap::fname_utils::StringToFName(L"blackfog")))
            ue_wrap::Call(cdo,f);
        E::DestroyActor(actor);
    }
    mirror.Reset();
    appliedAlpha=-1;
}
void ChangeWorld() {
    (void)W::CurrentWorld();
    if (generation == W::Generation()) return;
    generation = W::Generation();
    mirror.Reset(); received = 0; targetActive = sent = false;
    retry = next = {};
}
bool Send(int slot, bool present, float alpha) {
    if (!++sequence) ++sequence;
    float gain=0;
    if (present) {
        static R::InstanceOffset timer(L"a");
        void* actor=HostActor();
        const int off=actor ? timer.Of(actor) : -1;
        if (off>=0) gain=std::clamp(*reinterpret_cast<float*>(static_cast<uint8_t*>(actor)+off),0.f,3.f);
    }
    const net::EventCuePayload p{kCue,float(present),std::clamp(alpha,0.f,1.f),gain,sequence};
    return slot < 0 ? session->SendReliable(net::ReliableKind::EventCue,&p,sizeof(p)) :
        session->SendReliableToSlot(slot,net::ReliableKind::EventCue,&p,sizeof(p));
}
bool HostSound(void* source) {
    return ue_wrap::game_thread::IsGameThread() && session && session->role()==net::Role::Host &&
        session->AnyWorldReadyPeer() && source && R::NameEquals(R::NameOf(R::ClassOf(source)),L"blackFog_C") &&
        W::WorldOf(source)==W::CurrentWorld();
}
void Pulse(unsigned cue,float x,float y,float z) {
    if (!++soundSent) ++soundSent;
    const net::EventCuePayload p{cue,x,y,z,soundSent};
    session->SendReliable(net::ReliableKind::EventCue,&p,sizeof(p));
}
void Whisper(void*,void* source,void* audio) {
    if (!audio || !HostSound(source)) return;
    static R::InstanceOffset volume(L"VolumeMultiplier");
    const int off=volume.Of(audio);
    if (off<0 || !(*reinterpret_cast<float*>(static_cast<uint8_t*>(audio)+off)>0)) return;
    void* camera=ue_wrap::world_singleton::Find(L"PlayerCameraManager");
    ue_wrap::FVector at{},origin{};
    if (camera && E::TryGetActorLocation(camera,origin) && E::TryGetComponentLocation(audio,at))
        Pulse(kWhisper,at.X-origin.X,at.Y-origin.Y,at.Z-origin.Z);
}
void Apply(Clock::time_point now) {
    void* actor = mirror.Get();
    if (!targetActive) { if (actor) ClearMirror(); return; }
    if (!actor) {
        if (now < retry) return;
        retry = now + 2s;
        void* cls = ue_wrap::asset_load::LoadObjectByPath(L"/Game/objects/blackFog.blackFog_C");
        if (!cls || !ArmClockGate()) {
            if (!warnedGate) UE_LOGW("black_fog: material mirror unavailable (class=%d delay hook=%d)",int(cls!=nullptr),int(delayFunction!=nullptr));
            warnedGate=true;return;
        }
        spawning = true;
        actor = E::SpawnActor(cls,{});
        spawning = false;
        ue_wrap::ufunction_hook::SetArmed(delayFunction,&OnDelay,false);
        if (!actor || !R::IsLive(actor)) return;
        mirror.Set(actor);
        appliedAlpha=-1;
        UE_LOGI("black_fog: client created the native postprocess with its local weather clock disabled");
        // BeginPlay created the dynamic material, but scheduled no local weather
        // clock. Its native tick keeps reverb in step with the received density.
    }
    if (appliedAlpha!=targetAlpha && Project(actor,targetAlpha)) appliedAlpha=targetAlpha;
}
}
bool Inspect(bool& present, float& alpha) {
    present = false; alpha = 0;
    if (!W::CurrentWorld() || W::CurrentWorldKind()!=W::WorldKind::Gameplay) return false;
    void* actor = session && session->role()==net::Role::Client ? mirror.Get() : HostActor();
    present = actor != nullptr;
    return !actor || ReadMaterial(actor,alpha);
}
bool MirrorBirth() { return spawning; }
void HostThump(void* source,float volume) {
    if (volume>0 && volume<=16 && HostSound(source)) Pulse(kThump,volume,0,0);
}
void Tick(net::Session* s) {
    session=s; ChangeWorld();
    const auto now=Clock::now();
    if (!s || now < next || W::CurrentWorldKind()!=W::WorldKind::Gameplay) return;
    next=now+150ms;
    if (s->role()==net::Role::Client) {
        if (s->connected() && received) Apply(now);
        return;
    }
    if (s->role()!=net::Role::Host || !s->AnyWorldReadyPeer()) return;
    if (!soundHook) {
        auto fn=ue_wrap::facts::Resolve(kSpawnSound);
        if (fn) soundHook=ue_wrap::ufunction_hook::InstallPostHook(fn,&Whisper);
    }
    bool active=false; float alpha=0;
    if (!Inspect(active,alpha)) return;
    if ((!sent || active!=lastActive || std::abs(alpha-lastAlpha)>0.005f ||
         (active && now>=refresh)) && Send(-1,active,alpha)) {
        sent=true; lastActive=active; lastAlpha=alpha; refresh=now+3s;
    }
}
bool OnCue(const net::EventCuePayload& p) {
    if (p.cueId==kThump || p.cueId==kWhisper) {
        ChangeWorld();
        if (!session || session->role()!=net::Role::Client || !session->connected() ||
            W::CurrentWorldKind()!=W::WorldKind::Gameplay || !p.occurrence ||
            (soundReceived && int32_t(p.occurrence-soundReceived)<=0)) return true;
        soundReceived=p.occurrence;
        void* camera=ue_wrap::world_singleton::Find(L"PlayerCameraManager");
        if (!camera) return true;
        if (p.cueId==kThump && p.x>0 && p.x<=16) {
            void* sound=ue_wrap::asset_load::LoadObjectByPath(L"/Game/audio/effects/blackFog_thump.blackFog_thump");
            if (sound) E::PlaySound2D(camera,sound,p.x,1,0,true);
        } else if (p.cueId==kWhisper && std::fabs(p.x)<=41000 && std::fabs(p.y)<=41000 && std::fabs(p.z)<=1100) {
            ue_wrap::FVector origin{};
            if (!E::TryGetActorLocation(camera,origin)) return true;
            void* sound=ue_wrap::asset_load::LoadObjectByPath(L"/Game/audio/effects/blackFog_whispers_Cue.blackFog_whispers_Cue");
            void* att=ue_wrap::asset_load::LoadObjectByPath(L"/Game/audio/misc/att_sfar.att_sfar");
            if (sound && att) E::PlaySoundAtLocation(camera,sound,{origin.X+p.x,origin.Y+p.y,origin.Z+p.z},att,whisperGain,1);
        }
        return true;
    }
    if (p.cueId!=kCue) return false;
    ChangeWorld();
    if (!session || session->role()!=net::Role::Client || !session->connected() ||
        W::CurrentWorldKind()!=W::WorldKind::Gameplay || !p.occurrence ||
        (received && int32_t(p.occurrence-received)<=0) || !(p.x==0 || p.x==1) ||
        !(p.y>=0 && p.y<=1) || !(p.z>=0 && p.z<=3)) return true;
    received=p.occurrence; targetActive=p.x!=0; targetAlpha=p.y; whisperGain=p.z; next={};
    return true;
}
void OnJoin(int slot) {
    if (!session || session->role()!=net::Role::Host) return;
    ChangeWorld(); bool active=false; float alpha=0;
    if (Inspect(active,alpha)) Send(slot,active,alpha);
}
void Reset() {
    if (ue_wrap::game_thread::IsGameThread()) ClearMirror();
    mirror.Reset(); session=nullptr; received=sequence=soundReceived=soundSent=0; targetActive=sent=spawning=false;
    warnedGate=false; retry=next={};
}
}
