#include "prop_collision_sync.h"

#include "coop/element/registry.h"
#include "coop/net/session.h"
#include "coop/props/active_drive.h"
#include "coop/props/prop_drive_host.h"
#include "coop/props/prop_drive_stream.h"
#include "coop/props/prop_syncer.h"
#include "coop/session/net_pump.h"
#include "prop_drive_rows.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/sdk_profile.h"
#include "ue_wrap/engine/capsule_overlap.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_attach.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace coop::prop_collision_sync {
namespace {
namespace E = ue_wrap::engine;
using ue_wrap::FVector;

constexpr size_t kSourceBudget = 24;
constexpr size_t kNeighborBudget = 16;
constexpr size_t kContactBudget = 96;
constexpr uint64_t kSampleMs = 33;
constexpr uint64_t kApproachMs = 160;
constexpr uint64_t kGrantWaitMs = 900;
constexpr float kMarginCm = 20.f;
constexpr float kSourceMotionCmS = 5.f;
constexpr float kTargetMotionCmS = 7.f;

struct Contact {
    ue_wrap::CachedObjRef source, target, targetRoot;
    uint32_t sourceEid = 0, targetEid = 0;
    uint64_t seenMs = 0, approachUntil = 0, grantUntil = 0;
    FVector lastVelocity{};
    bool sampled = false;
};
std::vector<Contact> g_contacts;
uint64_t g_nextSample = 0;
size_t g_hostCursor = 0;

float Dot(const FVector& a, const FVector& b) { return a.X*b.X + a.Y*b.Y + a.Z*b.Z; }

bool AvailableTarget(void* actor, uint32_t eid, bool isHost) {
    return !prop_drive_host::InAHand(actor) && !prop_drive_stream::IsParked(actor) &&
        (isHost ? prop_drive_host::FindByEid(eid) == nullptr : !prop_syncer::AuthorsActorHere(actor));
}

Contact* ContactFor(void* source, void* target, uint32_t sourceEid, uint32_t targetEid) {
    for (Contact& c : g_contacts) {
        if (c.sourceEid == sourceEid && c.targetEid == targetEid && c.source.Is(source) && c.target.Is(target))
            return &c;
    }
    if (g_contacts.size() >= kContactBudget) return nullptr;
    Contact& c = g_contacts.emplace_back();
    c.source.Set(source);
    c.target.Set(target);
    c.sourceEid = sourceEid;
    c.targetEid = targetEid;
    return &c;
}

void SampleNeighbor(void* source, uint32_t sourceEid, const FVector& from, const FVector& sourceVelocity,
                    void* target, uint64_t now, bool isHost) {
    const auto id = element::Registry::Get().EidForActor(target);
    if (!element::Registry::IsAllowedHostAllocatedEid(id) || !AvailableTarget(target, id, isHost)) return;
    Contact* c = ContactFor(source, target, sourceEid, id);
    if (!c || c->grantUntil) return;
    c->seenMs = now;

    FVector at{}, velocity{};
    if (!E::TryGetRootLocationRaw(target, at) || !E::GetActorRootLinearVelocity(c->targetRoot, target, velocity)) return;
    FVector axis{at.X - from.X, at.Y - from.Y, at.Z - from.Z};
    const float length = std::sqrt(Dot(axis, axis));
    if (!(length >= 1.f && std::isfinite(length))) return;
    axis.X /= length;
    axis.Y /= length;
    axis.Z /= length;
    if (Dot(sourceVelocity, axis) >= kSourceMotionCmS) c->approachUntil = now + kApproachMs;
    const float speed = Dot(velocity, axis);
    const bool changed = !c->sampled || speed - Dot(c->lastVelocity, axis) >= 4.f;
    c->lastVelocity = velocity;
    c->sampled = true;
    // An expanding collision query finds candidates shortly before contact. A candidate needs
    // a fresh transfer of motion away from the source. An old body sliding nearby stays local.
    if (now < c->approachUntil && speed >= kTargetMotionCmS && changed && E::IsActorRootSimulatingPhysics(target))
        c->grantUntil = now + kGrantWaitMs;
}

void ScanSource(void* actor, uint32_t eid, ue_wrap::CachedObjRef& root, void* propClass, uint64_t now, bool isHost) {
    if (!actor || prop_drive_host::InAHand(actor) || prop_drive_stream::IsParked(actor)) return;
    FVector v{}, from{}, center{}, extent{};
    if (!E::GetActorRootLinearVelocity(root, actor, v) || !E::TryGetRootLocationRaw(actor, from)) return;
    const bool wasApproaching = std::any_of(g_contacts.begin(), g_contacts.end(), [eid, now](const Contact& c) {
        return c.sourceEid == eid && c.approachUntil > now;
    });
    if (Dot(v, v) < kSourceMotionCmS*kSourceMotionCmS && !wasApproaching) return;
    if (!E::GetActorBounds(actor, /*onlyColliding=*/true, center, extent) ||
        !(extent.X > 0.f && extent.Y > 0.f && extent.Z > 0.f)) return;
    // Include one sample's travel (bounded) to observe the target before the solver moves it.
    const auto pad = [](float half, float speed) {
        return std::min(half, 350.f) + kMarginCm + std::min(std::abs(speed) * .033f, 50.f);
    };
    const FVector search{pad(extent.X, v.X), pad(extent.Y, v.Y), pad(extent.Z, v.Z)};
    std::array<void*, kNeighborBudget> neighbors{};
    const size_t count = E::OverlapDynamicBox(actor, propClass, center, search, neighbors);
    for (size_t i = 0; i < count; ++i)
        SampleNeighbor(actor, eid, from, v, neighbors[i], now, isHost);
}

bool DrainContact(Contact& c, uint64_t now, bool isHost) {
    if (!c.grantUntil) return now - c.seenMs > kApproachMs;
    if (c.grantUntil <= now) return true;
    void* target = c.target.Get();
    void* source = c.source.Get();
    const auto& registry = element::Registry::Get();
    if (!target || !source || registry.EidForActor(target) != c.targetEid ||
        registry.EidForActor(source) != c.sourceEid || !AvailableTarget(target, c.targetEid, isHost))
        return true;
    if (!isHost) return prop_syncer::ClaimCollision(target, c.sourceEid);
    const auto* row = prop_drive_host::FindByEid(c.sourceEid);
    if (row && row->syncer == 0) prop_drive_host::Coast(target, "prop collision");
    return true;
}
}

void Tick(net::Session& session, bool isHost) {
    if (!(isHost ? session.AnyWorldReadyPeer() : net_pump::HasAnnouncedWorldReady())) {
        if (!g_contacts.empty()) Reset();
        return;
    }
    const uint64_t now = active_drive::NowMs();
    if (now < g_nextSample) return;
    g_nextSample = now + kSampleMs;
    void* propClass = ue_wrap::object_index::ClassByName(ue_wrap::profile::name::PropClass);
    if (!propClass) return;

    if (isHost) {
        auto& rows = prop_drive_host::Rows();
        size_t count = 0, examined = 0;
        while (examined < rows.size() && count < kSourceBudget) {
            auto& row = rows[(g_hostCursor + examined++) % rows.size()];
            if (row.dead || row.syncer != 0) continue;
            ++count;
            ScanSource(row.ref.Get(), row.eid, row.rootComp, propClass, now, isHost);
        }
        if (!rows.empty()) g_hostCursor = (g_hostCursor + examined) % rows.size();
    } else {
        std::array<void*, kSourceBudget> actors{};
        const size_t count = prop_syncer::CollectLocalActors(actors);
        for (size_t i = 0; i < count; ++i) {
            ue_wrap::CachedObjRef root;
            ScanSource(actors[i], element::Registry::Get().EidForActor(actors[i]), root, propClass, now, isHost);
        }
    }
    // Opening a host row can reallocate its table, so only drain after finishing the source walk.
    std::erase_if(g_contacts, [now, isHost](Contact& c) { return DrainContact(c, now, isHost); });
}

void Reset() {
    g_contacts.clear();
    g_nextSample = 0;
    g_hostCursor = 0;
}
}
