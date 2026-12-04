#include "prop_body_push.h"

#include "coop/element/registry.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/props/active_drive.h"
#include "coop/props/prop_drive_host.h"
#include "coop/props/prop_drive_stream.h"
#include "coop/props/prop_syncer.h"
#include "coop/session/net_pump.h"
#include "prop_drive_rows.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/sdk_profile.h"
#include "ue_wrap/engine/capsule_overlap.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_attach.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace coop::prop_body_push {
namespace {
namespace E = ue_wrap::engine;
namespace R = ue_wrap::reflection;
using ue_wrap::FVector;

constexpr uint64_t kSampleMs = 33;
constexpr uint64_t kRecentContactMs = 130;
constexpr float kContactMarginCm = 26.f;
constexpr float kMotionCmS = 9.f;
constexpr size_t kContactLimit = 16;

struct Contact {
    ue_wrap::CachedObjRef body;
    ue_wrap::CachedObjRef root;
    FVector velocity{};
    FVector direction{};
    uint64_t seenMs = 0;
};
std::array<Contact, kContactLimit> g_contacts{};
ue_wrap::CachedObjRef g_pawn;
uint64_t g_nextSample = 0;

float DotXY(const FVector& a, const FVector& b) { return a.X * b.X + a.Y * b.Y; }

bool ReadDirection(void* pawn, FVector& direction) {
    // Velocity can be zero while the player is still walking into a blocking body.
    ue_wrap::ParamFrame f(R::FindDispatchFunctionCached(R::ClassOf(pawn), L"GetLastMovementInputVector"));
    const FVector input = f.valid() && ue_wrap::Call(pawn, f) ? f.Get<FVector>(L"ReturnValue") : FVector{};
    FVector v = input;
    float speed = DotXY(v, v);
    if (!(speed > .01f)) {
        v = E::GetActorVelocity(pawn);
        speed = DotXY(v, v);
        if (!(speed > 8.f * 8.f)) return false;
    }
    if (!std::isfinite(speed)) return false;
    const float inverse = 1.f / std::sqrt(speed);
    direction = {v.X * inverse, v.Y * inverse, 0.f};
    return true;
}

void Sample(Contact& contact, void* actor, const FVector& pawnAt, bool isHost, bool first) {
    const FVector prev = contact.velocity;
    // Existing writers include an item in a hand, an event/throw, or an earlier body push.
    const auto id = element::Registry::Get().EidForActor(actor);
    if (!element::Registry::IsAllowedHostAllocatedEid(id) || prop_drive_host::InAHand(actor) ||
        prop_drive_stream::IsParked(actor) || (isHost && prop_drive_host::FindByEid(id))) {
        contact = {};
        return;
    }
    FVector pos{}, v{};
    if (!E::TryGetRootLocationRaw(actor, pos) || !E::GetActorRootLinearVelocity(contact.root, actor, v)) return;
    contact.velocity = v;
    const FVector toward{pos.X - pawnAt.X, pos.Y - pawnAt.Y, 0.f};
    const float along = DotXY(v, contact.direction);
    // Confirm motion near the actual collider. An already-coasting or falling item next
    // to a walking player must not be picked up by this feeder.
    if (!(DotXY(toward, contact.direction) >= -8.f && along >= kMotionCmS &&
          (first ? along >= 2.f * kMotionCmS : along - DotXY(prev, contact.direction) >= kMotionCmS) &&
          E::IsActorRootSimulatingPhysics(actor))) return;
    if (isHost) prop_drive_host::Coast(actor, "body push");
    else prop_syncer::Claim(actor, net::PropSyncReason::BodyPush);
}
}

void Tick(net::Session& session, bool isHost) {
    void* pawn = players::Registry::Get().Local();
    if (!pawn || (!isHost && !net_pump::HasAnnouncedWorldReady()) || (isHost && !session.connected())) {
        if (g_pawn.Raw()) Reset();
        return;
    }
    if (!g_pawn.Is(pawn)) {
        Reset();
        g_pawn.Set(pawn);
    }
    const uint64_t now = active_drive::NowMs();
    if (now < g_nextSample) return;
    g_nextSample = now + kSampleMs;
    FVector direction{}, at{};
    if (!E::TryGetRootLocationRaw(pawn, at)) return;
    const bool moving = ReadDirection(pawn, direction);
    if (moving) {
        void* propClass = ue_wrap::object_index::ClassByName(ue_wrap::profile::name::PropClass);
        std::array<void*, kContactLimit> actors{};
        const size_t count = E::OverlapCharacterCapsule(pawn, propClass, kContactMarginCm, actors);
        for (size_t i = 0; i < count; ++i) {
            void* actor = actors[i];
            auto found = std::find_if(g_contacts.begin(), g_contacts.end(),
                                      [actor](const Contact& c) { return c.body.Is(actor); });
            const bool first = found == g_contacts.end();
            if (first) {
                found = std::min_element(g_contacts.begin(), g_contacts.end(),
                    [](const Contact& a, const Contact& b) { return a.seenMs < b.seenMs; });
                if (found->seenMs == now) break;
                *found = {};
                found->body.Set(actor);
            }
            found->direction = direction;
            found->seenMs = now;
            Sample(*found, actor, at, isHost, first);
        }
    }
    for (Contact& c : g_contacts) {
        if (!c.seenMs || c.seenMs == now) continue;
        void* actor = c.body.Get();
        if (!actor || now - c.seenMs > kRecentContactMs) c = {};
        else Sample(c, actor, at, isHost, false);   // the collision may already have kicked it beyond the query
    }
}

void Reset() {
    g_pawn = {};
    g_contacts = {};
    g_nextSample = 0;
}
}
