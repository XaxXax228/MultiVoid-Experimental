#include "salt_pile.h"
#include "world_actor_detail.h"

#include "coop/element/registry.h"
#include "coop/net/protocol.h"
#include "coop/world/world_actor_sync.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"

#include <cmath>
#include <string>
#include <vector>

namespace coop::salt_pile {
namespace {
namespace OI = ue_wrap::object_index;

}  // namespace

void EnrollFromWorld() {
    // Save loads bypass the eventer's spawn site. The class index restricts a recovery pass to
    // this one class, and only previously unbound actors enter the host's birth path.
    for (void* actor : coop::world_actor_sync::detail::UnboundInCurrentWorld(OI::ClassByName(kClass)))
        coop::world_actor_sync::HostEnrollExSpawn(actor);
}

void CopySaveKey(void* actor, coop::net::WorldActorSpawnPayload& payload) {
    const auto key = ue_wrap::prop::GetActorSaveKeyString(actor);
    if (key.empty() || key == L"None" || key.size() > sizeof(payload.birth)) return;
    for (wchar_t c : key) if (c < 32 || c > 126) return;
    for (size_t i = 0; i < key.size(); ++i) payload.birth[i] = static_cast<uint8_t>(key[i]);
    payload.birthLen = static_cast<uint8_t>(key.size());
}

bool FindSavedTwin(void* cls, const coop::net::WorldActorSpawnPayload& payload, void*& twin) {
    // A join snapshot can arrive alongside an object the client's copy of the save already
    // restored. Its save key survives a load. A fresh or unkeyed pile is interchangeable with
    // an unbound one at its exact event transform. One candidate can answer only one host eid.
    twin = nullptr;
    // A partial or re-entrant index cannot prove the local pile absent. A retry through the
    // normal spawn wait will see every birth. A destroy cancels that wait through the same eid.
    if (OI::DrainAll() == SIZE_MAX) return false;
    std::wstring key(payload.birth, payload.birth + payload.birthLen);
    void* unkeyedMatch = nullptr;
    for (void* actor : coop::world_actor_sync::detail::UnboundInCurrentWorld(cls)) {
        const auto local = ue_wrap::prop::GetActorSaveKeyString(actor);
        if (!key.empty() && local == key) { twin = actor; return true; }
        if (!key.empty() && !local.empty() && local != L"None") continue;
        ue_wrap::FVector loc{};
        if (ue_wrap::engine::TryGetActorLocation(actor, loc) &&
            std::fabs(loc.X - payload.locX) < 0.5f && std::fabs(loc.Y - payload.locY) < 0.5f &&
            std::fabs(loc.Z - payload.locZ) < 0.5f)
            unkeyedMatch = actor;
    }
    twin = unkeyedMatch;
    return true;
}
}  // namespace coop::salt_pile
