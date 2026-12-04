#include "coop/creatures/kerfur_visual_sync.h"

#include "coop/element/mirror_manager.h"
#include "coop/element/mirror_managers.h"
#include "coop/element/npc.h"
#include "coop/element/registry.h"
#include "coop/net/net_clock.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "ue_wrap/actors/kerfur.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace coop::kerfur_visual_sync {
namespace {

namespace V = ue_wrap::kerfur_visual;
using coop::net::KerfurAccessoriesPayload;
using coop::net::ReliableKind;

constexpr uint8_t kHasBody = 0x01, kHasFace = 0x02, kFaceActive = 0x04, kHasGrab = 0x08;
constexpr uint8_t kHasAtv = 0x10, kOnAtv = 0x20, kHasAnimating = 0x40, kAnimating = 0x80;
constexpr uint64_t kPoseMs = 50;
constexpr uint64_t kSampleMs = 250;
constexpr uint64_t kRefreshMs = 5000;
constexpr uint64_t kPendingMs = 15000;
constexpr size_t kPendingMax = 256;

struct HostAccessories {
    ue_wrap::CachedObjRef actor;
    coop::net::KerfurVisualPose pose{};
    V::AccessoryRows sent{};
    uint64_t nextPose = 0, nextSample = 0, refreshAt = 0;
};
std::unordered_map<uint32_t, HostAccessories> g_host;
uint64_t g_nextCleanup = 0;

struct PendingAccessories {
    V::AccessoryRows rows;
    uint64_t expires;
};
std::unordered_map<uint32_t, PendingAccessories> g_client;

KerfurAccessoriesPayload WireAccessories(uint32_t eid, const V::AccessoryRows& rows) {
    KerfurAccessoriesPayload p{};
    p.elementId = eid;
    static_assert(sizeof(p.rows) == V::kAccessoryCount);
    std::copy(rows.begin(), rows.end(), p.rows);
    return p;
}

coop::net::KerfurVisualPose SamplePose(void* actor) {
    const auto v = V::ReadVisual(actor);
    coop::net::KerfurVisualPose p{};
    if (v.hasBody) {
        p.flags |= kHasBody;
        p.bodyMontage = static_cast<uint8_t>(v.body.montage);
        p.bodyTimeCs = V::MontageTimeCs(v.body);
        p.bodyRateQ = static_cast<uint8_t>(std::lround(std::clamp(v.body.rate, 0.125f, 4.f) * 8.f));
    }
    if (v.hasFace) {
        p.flags |= kHasFace;
        if (v.face.montage == V::Montage::Face) {
            p.flags |= kFaceActive;
            p.faceTimeCs = V::MontageTimeCs(v.face);
        }
    }
    if (v.hasGrab) {
        p.flags |= kHasGrab;
        p.grabQ = static_cast<uint8_t>(std::lround(std::clamp(v.grab, 0.f, 1.f) * 255.f));
    }
    if (v.hasAtv) p.flags |= kHasAtv | (v.onAtv ? kOnAtv : 0);
    if (v.hasAnimating) p.flags |= kHasAnimating | (v.animating ? kAnimating : 0);
    return p;
}

}  // namespace

V::VisualState DecodePose(const coop::net::KerfurVisualPose& p) {
    V::VisualState v;
    // The time caps come from the three cooked montage assets. Drop malformed lanes before
    // calling native seek/play, independently of the other pose data.
    if (p.flags & kHasBody) {
        const auto kind = static_cast<V::Montage>(p.bodyMontage);
        if (kind == V::Montage::None) v.hasBody = true;
        if (((kind == V::Montage::Body && p.bodyTimeCs < 3742) ||
             (kind == V::Montage::Subaction && p.bodyTimeCs < 100)) && p.bodyRateQ >= 1 && p.bodyRateQ <= 32) {
            v.hasBody = true;
            v.body = {kind, p.bodyTimeCs * 0.01f, p.bodyRateQ * 0.125f};
        }
    }
    if ((p.flags & kHasFace) && (!(p.flags & kFaceActive) || p.faceTimeCs < 309)) {
        v.hasFace = true;
        if (p.flags & kFaceActive) v.face = {V::Montage::Face, p.faceTimeCs * 0.01f, 1.f};
    }
    v.hasGrab = (p.flags & kHasGrab) != 0;
    v.grab = p.grabQ / 255.f;
    v.hasAtv = (p.flags & kHasAtv) != 0;
    v.onAtv = (p.flags & kOnAtv) != 0;
    v.hasAnimating = (p.flags & kHasAnimating) != 0;
    v.animating = (p.flags & kAnimating) != 0;
    return v;
}

coop::net::KerfurVisualPose HostTick(coop::net::Session& session, uint32_t eid, void* actor) {
    const uint64_t now = coop::net::NowMs();
    if (now >= g_nextCleanup) {
        std::erase_if(g_host, [](const auto& entry) { return !entry.second.actor.Alive(); });
        g_nextCleanup = now + kRefreshMs;
    }
    auto& state = g_host[eid];
    if (!state.actor.Is(actor)) {
        state = {};
        state.actor.Set(actor);
    }
    if (now >= state.nextPose) {
        state.pose = SamplePose(actor);
        state.nextPose = now + kPoseMs;
    }
    if (now < state.nextSample) return state.pose;
    state.nextSample = now + kSampleMs;
    V::AccessoryRows live;
    if (!V::ReadAccessories(actor, live)) return state.pose;
    const bool changed = !state.refreshAt || live != state.sent;
    if (!changed && now < state.refreshAt) return state.pose;
    const auto p = WireAccessories(eid, live);
    if (session.SendReliable(ReliableKind::KerfurAccessories, &p, sizeof(p))) {
        if (changed) UE_LOGI("kerfur_visual: published accessory state eid=%u", eid);
        state.sent = live;
        state.refreshAt = now + kRefreshMs;
    }
    return state.pose;
}

void HostSnapshot(coop::net::Session& session, int slot, uint32_t eid, void* actor) {
    V::AccessoryRows live;
    if (!V::ReadAccessories(actor, live)) return;
    const auto p = WireAccessories(eid, live);
    session.SendReliableToSlot(slot, ReliableKind::KerfurAccessories, &p, sizeof(p));
}

void OnAccessories(const KerfurAccessoriesPayload& p) {
    if (!coop::element::Registry::IsAllowedHostAllocatedEid(p.elementId)) return;
    V::AccessoryRows rows;
    std::copy_n(p.rows, rows.size(), rows.begin());
    if (!V::ValidAccessoryRows(rows)) return;
    if (g_client.size() >= kPendingMax && !g_client.count(p.elementId)) return;
    g_client.insert_or_assign(p.elementId, PendingAccessories{rows, coop::net::NowMs() + kPendingMs});
}

void ClientTick() {
    if (g_client.empty()) return;
    const uint64_t now = coop::net::NowMs();
    for (auto it = g_client.begin(); it != g_client.end();) {
        const uint32_t eid = it->first;
        auto* elem = coop::element::NpcMirrors().Get(eid);
        void* actor = elem && elem->IsMirror() ? elem->LiveActor() : nullptr;
        if (now >= it->second.expires || (actor && !ue_wrap::kerfur::IsKerfurActor(actor))) {
            it = g_client.erase(it);
        } else if (actor && V::DriveAccessories(actor, it->second.rows)) {
            it = g_client.erase(it);
        } else {
            ++it;  // the class-load/adoption barrier can postpone a mirror beyond its spawn message
        }
    }
}

void Retire(uint32_t eid) {
    g_host.erase(eid);
    g_client.erase(eid);
}

void OnDisconnect() {
    g_host.clear();
    g_client.clear();
    g_nextCleanup = 0;
}

}  // namespace coop::kerfur_visual_sync
