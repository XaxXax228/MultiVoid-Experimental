#include "coop/world/locker_effects.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/ufunction_hook.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/core/asset_load.h"

#include <cmath>
#include <cstring>
#include <vector>

namespace coop::locker_effects {
namespace {
namespace R = ue_wrap::reflection;
namespace W = ue_wrap::world_identity;
namespace E = ue_wrap::engine;
constexpr uint32_t kBlood = 121, kSound = 122;
constexpr wchar_t kParticle[] = L"/Game/particles/eff_bloodLimbDetach.eff_bloodLimbDetach";
constexpr wchar_t kSample[] = L"/Game/audio/effects/flesh_bloody_break.flesh_bloody_break";
constexpr wchar_t kFalloff[] = L"/Game/audio/misc/att_default.att_default";
UE_FACT_FN(kEmitter, "locker_effects", L"GameplayStatics", L"SpawnEmitterAtLocation", Declared);
struct Message {
    net::EventCuePayload cue;
    ue_wrap::FRotator rotation;
};
static_assert(sizeof(Message) == 32);
struct Birth { ue_wrap::CachedObjRef component; uint32_t cue; };
std::vector<Birth> pending;
net::Session* session = nullptr;
uint32_t generation = 0, sequence = 0, received = 0;
bool hooked = false;

void CheckWorld() {
    (void)W::CurrentWorld();
    if (generation == W::Generation()) return;
    pending.clear();
    received = 0;
    generation = W::Generation();
}

void Queue(void* component, uint32_t cue) {
    if (!component || !session || session->role() != net::Role::Host || !session->AnyWorldReadyPeer() ||
        pending.size() >= 128 || !R::IsLive(component)) return;
    auto& birth = pending.emplace_back();
    birth.component.Set(component);
    birth.cue = cue;
}

void OnParticle(void*, void* source, void* effect) {
    // The gore template is shared with other actors. Only record the host's
    // own locker graph. The returned component carries the actual random pose.
    if (source && effect && R::NameEquals(R::NameOf(R::ClassOf(source)), L"lockerCorpse_C"))
        Queue(effect, kBlood);
}

bool Play(const Message& msg, void* world) {
    const ue_wrap::FVector at{msg.cue.x, msg.cue.y, msg.cue.z};
    if (msg.cue.cueId == kSound) {
        void* sample = ue_wrap::asset_load::LoadObjectByPath(kSample);
        void* falloff = ue_wrap::asset_load::LoadObjectByPath(kFalloff);
        return sample && falloff && E::PlaySoundAtLocation(world, sample, at, falloff, 1.5f, 0.8f);
    }
    void* asset = ue_wrap::asset_load::LoadObjectByPath(kParticle);
    void* cdo = R::FindClassDefaultObject(L"GameplayStatics");
    ue_wrap::ParamFrame f(ue_wrap::facts::Resolve(kEmitter).Fn());
    const ue_wrap::FVector scale{1.f, 1.f, 1.f};
    return asset && cdo && f.valid() && f.Set<void*>(L"WorldContextObject", world) &&
           f.Set<void*>(L"EmitterTemplate", asset) && f.SetRaw(L"Location", &at, sizeof(at)) &&
           f.SetRaw(L"Rotation", &msg.rotation, sizeof(msg.rotation)) && f.SetRaw(L"Scale", &scale, sizeof(scale)) &&
           f.Set<bool>(L"bAutoDestroy", true) && f.Set<bool>(L"bAutoActivateSystem", true) &&
           ue_wrap::Call(cdo, f) && f.Get<void*>(L"ReturnValue");
}
}

void Tick(net::Session* s) {
    session = s;
    if (!s || s->role() != net::Role::Host) return;
    CheckWorld();
    if (!hooked) {
        const auto fn = ue_wrap::facts::Resolve(kEmitter);
        hooked = fn && ue_wrap::ufunction_hook::InstallPostHook(fn, &OnParticle);
    }
    for (const auto& birth : pending) {
        void* part = birth.component.Get();
        if (!part || W::WorldOf(part) != W::CurrentWorld()) continue;
        ue_wrap::FVector at{};
        ue_wrap::FRotator rot{};
        if (!E::TryGetComponentLocation(part, at) || !E::TryGetComponentWorldRotation(part, rot)) continue;
        if (birth.cue == kBlood) {
            void* tmpl = E::GetParticleSystemTemplate(part);
            if (!tmpl || !R::NameEquals(R::NameOf(tmpl), L"eff_bloodLimbDetach")) continue;
        }
        if (++sequence == 0) ++sequence;
        const Message msg{{birth.cue, at.X, at.Y, at.Z, sequence}, rot};
        if (s->SendReliable(net::ReliableKind::EventCue, &msg, sizeof(msg)))
            UE_LOGI("locker_effects: host cue=%u seq=%u at=(%.0f,%.0f,%.0f)", birth.cue, sequence, at.X, at.Y, at.Z);
    }
    pending.clear();
}

void NoteCorpse(void* actor) {
    static R::InstanceOffset audio(L"Audio");
    const int off = audio.Of(actor);
    if (off >= 0) Queue(*reinterpret_cast<void**>(static_cast<uint8_t*>(actor) + off), kSound);
}

bool Take(const net::EventCuePayload& cue, const void* bytes, size_t length) {
    if (cue.cueId != kBlood && cue.cueId != kSound) return false;
    if (!session || session->role() != net::Role::Client || length != sizeof(Message)) return true;
    CheckWorld();
    if (!cue.occurrence || (received && int32_t(cue.occurrence - received) <= 0)) return true;
    Message msg;
    std::memcpy(&msg, bytes, sizeof(msg));
    for (float v : {cue.x, cue.y, cue.z})
        if (!std::isfinite(v) || std::fabs(v) > net::kMaxCoord) return true;
    for (float v : {msg.rotation.Pitch, msg.rotation.Yaw, msg.rotation.Roll})
        if (!std::isfinite(v) || std::fabs(v) > 360.f) return true;
    void* world = W::CurrentWorld();
    if (world && W::CurrentWorldKind() == W::WorldKind::Gameplay && Play(msg, world)) {
        received = cue.occurrence;
        UE_LOGI("locker_effects: client cue=%u seq=%u at=(%.0f,%.0f,%.0f)", cue.cueId, received, cue.x, cue.y, cue.z);
    }
    return true;
}

void Reset() {
    session = nullptr;
    received = 0;
    pending.clear();
}
}
