// Guest presses go to the microwave's native host. The body snapshot carries its preset,
// paused or running countdown, and panel/FX state. The child hinge uses the container lane.

#include "coop/interactables/microwave_sync.h"

#include "coop/element/intent_authority.h"
#include "coop/net/intent_bucket.h"
#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/net/wire_key_util.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/props/prop_key_index.h"
#include "coop/props/prop_save_data.h"
#include "coop/session/net_pump.h"

#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/devices/appliance.h"
#include "ue_wrap/devices/microwave.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace coop::microwave_sync {
namespace {

namespace M = ue_wrap::microwave;
namespace OI = ue_wrap::object_index;
namespace R = ue_wrap::reflection;
namespace SG = ue_wrap::script_gate;
namespace W = ue_wrap::world_identity;

UE_FACT_FN(kRowAction, "microwave_sync", L"prop_microwave_C", L"actionOptionIndex", Declared);
UE_FACT_FN(kRowWave, "microwave_sync", L"prop_microwave_C", L"wave", Declared);
UE_FACT_FN(kRowPopcorn, "microwave_sync", L"prop_popcorn_C", L"microwave", Declared);

constexpr uint64_t kSampleMs = 150;
constexpr uint64_t kRefreshMs = 10000;
constexpr uint64_t kMissingActorMs = 30000;
constexpr size_t kMaxPending = 256;
constexpr float kReach = 400.f;
constexpr net::IntentBudget kPressBudget{8.f, 8.f};

enum class Op : uint8_t { State, CyclePreset, Start };
constexpr uint8_t kPowered = 1u << 0;
constexpr uint8_t kActive = 1u << 1;
constexpr uint8_t kOpened = 1u << 2;
constexpr uint8_t kStateFlags = kPowered | kActive | kOpened;

#pragma pack(push, 1)
struct Frame {
    net::WireKey key;
    Op op;
    uint8_t flags;
    uint8_t mode;
    float preset;
    float remaining;
};
#pragma pack(pop)
static_assert(sizeof(Frame) == 43);

struct SentState {
    M::State state;
    uint64_t at;
};

struct HostRow {
    ue_wrap::CachedObjRef actor;
    std::array<std::optional<SentState>, net::kMaxPeers> sent;
};

struct Mirror {
    M::State received;
    M::State applied;
    ue_wrap::CachedObjRef actor;
    uint64_t receivedAt = 0;
};

struct Popcorn {
    ue_wrap::CachedObjRef actor;
    float inflation = 0.f;
    bool pending = false;
};

net::Session* g_session = nullptr;
uint32_t g_world = 0;
uint64_t g_nextSample = 0;
uint64_t g_lastSpin = 0;
bool g_registered = false;
std::unordered_map<std::wstring, HostRow> g_host;
std::unordered_map<std::wstring, Mirror> g_mirrors;
std::unordered_map<void*, Popcorn> g_popcorn;
std::array<net::IntentBucket, net::kMaxPeers> g_incoming;
R::ParamOffset g_action{L"action"};

void ClearWorld() {
    g_world = W::Generation();
    g_host.clear();
    g_mirrors.clear();
    g_popcorn.clear();
    g_incoming = {};
    g_nextSample = 0;
    g_lastSpin = 0;
}

bool InWorld(void* actor) {
    if (!actor || !g_session) return false;
    if (g_session->role() == net::Role::Client) return net_pump::IsInAnnouncedWorld(actor);
    void* world = W::CurrentWorld();
    return world && W::WorldOf(actor) == world;
}

bool InClientWorld(void* actor) {
    return g_session && g_session->connected() && g_session->role() == net::Role::Client && InWorld(actor);
}

bool ValidKey(const std::wstring& key) {
    return !key.empty() && key != L"None" && key.size() <= sizeof(net::WireKey::data) &&
           std::all_of(key.begin(), key.end(), [](wchar_t c) { return c >= L'!' && c <= L'~'; });
}

void* ResolveMicrowave(const std::wstring& key) {
    void* actor = prop_key_index::Find(key);
    return actor && M::IsMicrowave(actor) && InWorld(actor) &&
           prop_key_index::AnotherHolder(key, actor) == prop_key_index::Read::Miss ? actor : nullptr;
}

void SendIntent(void* actor, Op op) {
    const auto key = ue_wrap::prop::GetKeyString(actor);
    if (!ValidKey(key)) return;
    Frame request{};
    request.op = op;
    net::WireKeyFromString(key, request.key);
    if (!g_session->SendReliable(net::ReliableKind::Microwave, &request, sizeof(request)))
        UE_LOGW("microwave_sync: could not send control for '%ls'", key.c_str());
}

SG::Verdict BeforeAction(const SG::Call& call) {
    if (!M::IsMicrowave(call.object) || !InClientWorld(call.object)) return SG::Verdict::Run;
    const int32_t offset = g_action.Of(call.function);
    if (!call.locals || offset < 0) return SG::Verdict::Cancel;
    const uint8_t action = call.locals[offset];
    if (action == M::kCyclePreset) SendIntent(call.object, Op::CyclePreset);
    else if (action == M::kStart) SendIntent(call.object, Op::Start);
    else return SG::Verdict::Run;
    return SG::Verdict::Cancel;
}

SG::Verdict BeforeWave(const SG::Call& call) {
    // The UE4 latent action lives inside wave's ubergraph. It also invokes microwaveElec on props.
    return M::IsMicrowave(call.object) && InClientWorld(call.object) ? SG::Verdict::Cancel : SG::Verdict::Run;
}

void AfterPopcorn(const SG::Call& call) {
    if (!g_session || !g_session->connected() || g_session->role() != net::Role::Host ||
        !g_session->AnyWorldReadyPeer() || !R::IsLive(call.object) || !InWorld(call.object)) return;

    // Popcorn is a plain prop_C. Its own save record carries inflat/eatenPerc and repaints on load;
    // ordinary prop_food_C condition is already covered by FoodState.
    float inflation = 0.f;
    if (!M::ReadPopcornInflation(call.object, inflation)) return;
    auto& tracked = g_popcorn[call.object];
    if (!tracked.actor.Is(call.object)) {
        tracked = {};
        tracked.actor.Set(call.object);
    }
    if (inflation == tracked.inflation) return;
    tracked.inflation = inflation;
    tracked.pending = true;
}

void FlushPopcorn(net::Session& session) {
    std::erase_if(g_popcorn, [](const auto& entry) { return !entry.second.actor.Get(); });
    // Snapshot the pending weak references before getData runs more script via ProcessEvent.
    std::vector<ue_wrap::CachedObjRef> pending;
    for (const auto& entry : g_popcorn) {
        if (entry.second.pending) pending.push_back(entry.second.actor);
    }
    for (const auto& target : pending) {
        if (g_session != &session || g_world != W::Generation()) return;
        void* actor = target.Get();
        if (!InWorld(actor)) continue;
        const auto key = ue_wrap::prop::GetKeyString(actor);
        if (!ValidKey(key)) continue;
        const auto observed = g_popcorn.find(actor);
        if (observed == g_popcorn.end()) continue;
        const float inflation = observed->second.inflation;
        size_t bodyBytes = 0;
        prop_save_data::Publish(&session, actor, key, &bodyBytes);
        // Leave capture failures pending. PropSaveData handles transport retries from the live actor.
        if (!bodyBytes || !target.Get()) continue;
        const auto row = g_popcorn.find(actor);
        if (row != g_popcorn.end() && row->second.inflation == inflation) row->second.pending = false;
    }
}

void ExecuteIntent(net::Session& session, const std::wstring& key, Op op, uint8_t slot) {
    if (!session.IsSlotWorldReady(slot) || !g_incoming[slot].Take(kPressBudget, net::NowMs())) return;
    auto& registry = players::Registry::Get();
    if (registry.LifeOf(slot) != players::PuppetLife::Alive) return;
    void* actor = ResolveMicrowave(key);
    if (!actor) return;
    const auto subject = element::IntentTarget::ForClientIntent(session, slot, kReach).Authorize(actor);
    if (!subject) {
        UE_LOGI("microwave_sync: refused slot=%u key='%ls' reason=%s", static_cast<unsigned>(slot), key.c_str(),
                element::OutcomeName(subject.outcome));
        return;
    }
    auto* player = registry.Puppet(slot);
    const uint8_t action = op == Op::CyclePreset ? M::kCyclePreset : M::kStart;
    if (player && player->valid() && ue_wrap::appliance::CallAction(actor, player->GetActor(), action)) {
        g_nextSample = 0;
        UE_LOGI("microwave_sync: host ran action=%u from slot=%u key='%ls'", static_cast<unsigned>(action),
                static_cast<unsigned>(slot), key.c_str());
    }
}

void Publish(net::Session& session, void* actor, const std::wstring& key) {
    M::State state{};
    if (!M::Read(actor, state)) return;
    Frame frame{};
    frame.op = Op::State;
    net::WireKeyFromString(key, frame.key);
    frame.flags = static_cast<uint8_t>((state.powered ? kPowered : 0) | (state.active ? kActive : 0) |
                                       (state.opened ? kOpened : 0));
    frame.mode = state.mode;
    frame.preset = state.preset;
    frame.remaining = state.remaining;
    auto& row = g_host[key];
    if (!row.actor.Is(actor)) {
        row = {};
        row.actor.Set(actor);
    }
    const uint64_t now = net::NowMs();
    for (int slot = 1; slot < net::kMaxPeers; ++slot) {
        if (!session.IsSlotWorldReady(slot)) continue;
        auto& sent = row.sent[slot];
        // A guest may resolve the appliance only after the join snapshot has expired.
        if (sent && sent->state == state && now - sent->at < kRefreshMs) continue;
        if (session.SendReliableToSlot(slot, net::ReliableKind::Microwave, &frame, sizeof(frame)))
            sent = SentState{state, now};
    }
}

void SampleHost(net::Session& session) {
    if (void* cls = OI::ClassByName(M::kClass)) {
        OI::ForEachInstance(cls, [](void* context, void* actor, int32_t) {
            if (!InWorld(actor)) return;
            const auto key = ue_wrap::prop::GetKeyString(actor);
            if (ValidKey(key) && ResolveMicrowave(key) == actor)
                Publish(*static_cast<net::Session*>(context), actor, key);
        }, &session);
    }
    std::erase_if(g_host, [](const auto& entry) { return !entry.second.actor.Get(); });
    FlushPopcorn(session);
}

void ApplyMirrors(uint64_t now) {
    for (auto it = g_mirrors.begin(); it != g_mirrors.end();) {
        auto& row = it->second;
        void* actor = ResolveMicrowave(it->first);
        if (!actor && now - row.receivedAt >= kMissingActorMs) {
            it = g_mirrors.erase(it);
            continue;
        }
        if (!actor) row.actor.Reset();
        else {
            const bool first = !row.actor.Is(actor);
            M::State local{};
            if (first || row.applied != row.received || !M::Read(actor, local) || local != row.received) {
                const bool ding = !first && row.applied.active && !row.received.active;
                if (M::Apply(actor, row.received, first, ding)) {
                    row.actor.Set(actor);
                    row.applied = row.received;
                    if (first) UE_LOGI("microwave_sync: client applied '%ls' timer=%.0f remaining=%.1f powered=%d active=%d",
                                       it->first.c_str(), row.applied.preset, row.applied.remaining,
                                       row.applied.powered, row.applied.active);
                }
            }
        }
        ++it;
    }
}

void SpinMirrors(uint64_t now) {
    const float elapsed = g_lastSpin ? static_cast<float>(std::min<uint64_t>(now - g_lastSpin, 100)) * 0.001f : 0.f;
    g_lastSpin = now;
    for (auto& entry : g_mirrors) {
        auto& row = entry.second;
        if (row.applied.active && row.applied.powered) {
            if (void* actor = row.actor.Get()) M::SpinPlate(actor, elapsed);
        }
    }
}

}  // namespace

void Install(net::Session* session) {
    if (g_session != session) ClearWorld();
    g_session = session;
    if (g_registered) return;
    g_registered = true;
    const bool action = SG::WatchName(kRowAction, 0x4D5701, &BeforeAction, nullptr);
    const bool wave = SG::WatchName(kRowWave, 0x4D5702, &BeforeWave, nullptr);
    const bool popcorn = SG::WatchName(kRowPopcorn, 0x4D5703, nullptr, &AfterPopcorn);
    if (!action || !wave || !popcorn) UE_LOGE("microwave_sync: one or more native watches could not be registered");
}

void Tick() {
    if (!g_session || !g_session->connected()) return;
    if (g_world != W::Generation()) ClearWorld();
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay) return;
    const uint64_t now = net::NowMs();
    const bool host = g_session->role() == net::Role::Host;
    if (now >= g_nextSample) {
        g_nextSample = now + kSampleMs;
        if (host && g_session->AnyWorldReadyPeer()) SampleHost(*g_session);
        else if (!host && net_pump::HasAnnouncedWorldReady()) ApplyMirrors(now);
    }
    if (!host && net_pump::HasAnnouncedWorldReady()) SpinMirrors(now);
}

void QueueConnectBroadcastForSlot(int slot) {
    if (!g_session || g_session->role() != net::Role::Host || slot <= 0 || slot >= net::kMaxPeers) return;
    for (auto& entry : g_host) entry.second.sent[slot].reset();
    g_incoming[slot].Reset();
    g_nextSample = 0;
}

void OnDisconnect() {
    ClearWorld();
    g_session = nullptr;
}

void OnMessage(net::Session& session, const uint8_t* payload, int payloadBytes, uint8_t senderSlot) {
    if (!payload || payloadBytes != static_cast<int>(sizeof(Frame)) || !session.connected() ||
        W::CurrentWorldKind() != W::WorldKind::Gameplay) return;
    Frame frame{};
    std::memcpy(&frame, payload, sizeof(frame));
    if (frame.key.len == 0 || frame.key.len > sizeof(frame.key.data)) return;
    const auto key = net::StringFromWireKey(frame.key);
    if (!ValidKey(key)) return;
    if (g_world != W::Generation()) ClearWorld();

    if (session.role() == net::Role::Host) {
        if (senderSlot == 0 || senderSlot >= net::kMaxPeers ||
            (frame.op != Op::CyclePreset && frame.op != Op::Start) ||
            frame.flags != 0 || frame.mode != 0 || frame.preset != 0.f || frame.remaining != 0.f) return;
        ExecuteIntent(session, key, frame.op, senderSlot);
        return;
    }

    if (senderSlot != 0 || frame.op != Op::State || (frame.flags & ~kStateFlags) != 0) return;
    const M::State state{frame.preset, frame.remaining, frame.mode, (frame.flags & kPowered) != 0,
                         (frame.flags & kActive) != 0, (frame.flags & kOpened) != 0};
    if (!M::Valid(state)) return;
    if (g_mirrors.size() >= kMaxPending && !g_mirrors.contains(key) && !ResolveMicrowave(key)) return;
    auto& row = g_mirrors[key];
    row.received = state;
    row.receivedAt = net::NowMs();
    g_nextSample = 0;
}

}  // namespace coop::microwave_sync
