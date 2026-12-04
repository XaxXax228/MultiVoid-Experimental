#include "coop/interactables/build_wall_hit.h"
#include "coop/interactables/build_wall_wire.h"
#include "coop/net/intent_bucket.h"
#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/player/hit_intent.h"
#include "coop/player/hit_judge.h"
#include "coop/player/puppet_drive.h"
#include "coop/player/remote_player.h"
#include "coop/session/net_pump.h"
#include "ue_wrap/actors/build_wall.h"
#include "ue_wrap/actors/int_objects.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"
#include <array>

namespace coop::build_wall_hit {
namespace {
namespace BW = ue_wrap::build_wall;
namespace SG = ue_wrap::script_gate;
namespace wire = build_wall_sync::wire;
namespace W = ue_wrap::world_identity;
UE_FACT_FN(kStrike, "build_wall_hit", L"customWall_C", L"addDamage", Declared);
UE_FACT_FN(kChange, "build_wall_hit", L"customWall_C", L"damage", Declared);
struct Strike {
    uint8_t op = kOperation;
    uint8_t reserved[3]{};
    uint32_t seq = 0;
    net::WireKey key{};
    float damage = 0;
    ue_wrap::FVector point{};
};
static_assert(sizeof(Strike) == 56 && sizeof(Strike) <= net::kMaxReliablePayload);
struct Sender { uint32_t last = 0; net::IntentBucket budget; };
std::array<Sender,net::kMaxPeers> g_senders;
net::Session* g_session = nullptr;
uint32_t g_world = 0, g_sequence = 0;
bool g_installed = false;

void CheckWorld() {
    if (g_world == W::Generation()) return;
    g_world = W::Generation();
    g_senders = {};
}
bool Observing(void* actor) {
    return g_session && g_session->connected() && g_session->role() == net::Role::Client &&
           W::CurrentWorldKind() == W::WorldKind::Gameplay && W::CurrentWorld() &&
           W::WorldOf(actor) == W::CurrentWorld();
}
SG::Verdict OnStrike(const SG::Call& c) {
    if (!Observing(c.object)) return SG::Verdict::Run;
    hit_intent::Swing swing{};
    if (net_pump::IsInAnnouncedWorld(c.object) && hit_intent::ReadLocalSwing(c, swing)) {
        const auto key = ue_wrap::prop::GetActorSaveKeyString(c.object);
        Strike hit{};
        net::WireKeyFromString(key, hit.key);
        if (wire::Text(hit.key) && net::StringFromWireKey(hit.key) == key && key != L"None") {
            if (++g_sequence == 0) ++g_sequence;
            hit.seq = g_sequence;
            hit.damage = swing.damage;
            hit.point = swing.hitLoc;
            g_session->SendReliableToSlot(0, net::ReliableKind::WallBuildRequest, &hit, sizeof(hit));
        }
    }
    return SG::Verdict::Cancel;
}
SG::Verdict OnDamage(const SG::Call& c) {
    // All environmental, explosion and physics damage runs on the host. A mirror has no independent health pool.
    return Observing(c.object) ? SG::Verdict::Cancel : SG::Verdict::Run;
}
}  // namespace
void Install(net::Session* s) {
    if (g_session != s) { Reset(); g_session = s; }
    if (!g_installed)
        g_installed = SG::WatchName(kStrike, 0x57484954, &OnStrike, nullptr) &&
                      SG::WatchName(kChange, 0x57484954, &OnDamage, nullptr);
}
void Reset() {
    g_session = nullptr;
    g_senders = {};
    g_world = W::Generation();
}
void ResetSlot(int slot) {
    if (slot > 0 && slot < net::kMaxPeers) g_senders[slot] = {};
}
void OnMessage(const void* data, size_t bytes, int sender) {
    if (!g_session || !g_session->connected() || g_session->role() != net::Role::Host ||
        sender <= 0 || sender >= net::kMaxPeers || !g_session->IsSlotWorldReady(sender) ||
        W::CurrentWorldKind() != W::WorldKind::Gameplay || !data || bytes != sizeof(Strike)) return;
    Strike hit{};
    std::memcpy(&hit, data, bytes);
    if (hit.op != kOperation || hit.reserved[0] || hit.reserved[1] || hit.reserved[2] ||
        !hit.seq || !wire::Text(hit.key) || !(hit.damage > 0.f) || !std::isfinite(hit.damage) ||
        !std::isfinite(hit.point.X) || !std::isfinite(hit.point.Y) || !std::isfinite(hit.point.Z)) return;
    CheckWorld();
    auto& from = g_senders[sender];
    if (from.last && !wire::Newer(hit.seq, from.last)) return;
    from.last = hit.seq;
    if (!from.budget.Take({4.f, 2.f}, net::NowMs())) return;
    auto& puppet = puppet_drive::Puppet(sender);
    ue_wrap::FVector eye{};
    if (!puppet.valid() || !puppet.HasPose() || !puppet.TryGetEyePosition(eye)) return;
    auto key = net::StringFromWireKey(hit.key);
    std::vector<void*> walls;
    BW::List(walls);
    void* target = nullptr;
    for (auto* a : walls) {
        if (ue_wrap::prop::GetActorSaveKeyString(a) != key) continue;
        BW::Stage stage{};
        if (target || !BW::TypeOf(a, stage) || stage == BW::Stage::Unfinished) return;
        target = a;
    }
    if (!target) return;
    float damage = 0;
    const char* reason = nullptr;
    if (!hit_judge::JudgeHit(sender, eye, puppet.GetLatestAimDirection(), hit.point, target,
                             hit.damage, damage, reason, true) || !(damage > 0.f)) return;
    // The native wall consumes damage, hit location and normal. It derives its own effects and debris.
    if (ue_wrap::int_objects::InvokeAddDamage(target, puppet.GetActor(), damage, hit.point, {}))
        UE_LOGI("build_wall: slot=%d struck '%ls', native damage %.1f", sender, key.c_str(), damage);
}
}  // namespace coop::build_wall_hit
