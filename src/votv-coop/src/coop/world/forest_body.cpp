#include "forest_body.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/capsule_overlap.h"


namespace coop::forest_body {
namespace {
namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
void* Member(void* owner, R::InstanceOffset& field) {
    const int offset = owner ? field.Of(owner) : -1;
    if (offset < 0) return nullptr;
    void* value = *reinterpret_cast<void**>(static_cast<uint8_t*>(owner) + offset);
    return value && R::IsLive(value) ? value : nullptr;
}
float Scalar(void* obj, const wchar_t* name) {
    ue_wrap::ParamFrame f(R::FindDispatchFunctionCached(R::ClassOf(obj), name));
    return f.valid() && ue_wrap::Call(obj,f) ? f.Get<float>(L"ReturnValue") : -1.f;
}
}
void CheckRemoteOverlap(void* body) {
    // Remote player puppets can have their physics collision parked. The
    // native body accepts any Pawn and only destroys itself after a 5 s delay.
    static R::InstanceOffset sphereField(L"Sphere"), capsuleField(L"CapsuleComponent");
    auto* sphere = Member(body, sphereField);
    if (!sphere) return;
    auto& registry = players::Registry::Get();
    for (uint8_t slot = 1; slot < players::kMaxPeers; ++slot) {
        auto* player = registry.Puppet(slot);
        if (!player || registry.LifeOf(slot) != players::PuppetLife::Alive) continue;
        void* capsule = Member(player->GetActor(), capsuleField);
        if (!E::PlayerTouchesSphere(capsule, sphere).value_or(false)) continue;
        const float remaining = Scalar(body,L"GetLifeSpan");
        if (remaining == 0.f || remaining > 5.f) E::SetActorLifeSpan(body,5.f);
        return;
    }
}
}
