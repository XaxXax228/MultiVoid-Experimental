#include "coop/interactables/miner_farm.h"
#include "coop/interactables/miner_farm_wire.h"

#include "coop/element/intent_authority.h"
#include "coop/net/intent_bucket.h"
#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/net/wire_key_util.h"
#include "coop/player/hand_item.h"
#include "coop/player/hand_spend.h"
#include "coop/player/remote_player.h"
#include "coop/props/prop_key_index.h"
#include "coop/props/prop_record_gates.h"
#include "coop/props/prop_save_data.h"
#include "coop/session/net_pump.h"

#include "ue_wrap/actors/prop.h"
#include "ue_wrap/actors/prop_fire.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/component_calls.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection_props.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"

#include <array>
#include <cstring>
#include <cwchar>
#include <map>
#include <optional>
#include <string>

namespace coop::miner_farm {
namespace {

namespace R = ue_wrap::reflection;
namespace SG = ue_wrap::script_gate;
namespace OI = ue_wrap::object_index;
namespace W = ue_wrap::world_identity;
using wire::Frame;
using wire::Kind;
using wire::Part;
using wire::State;

constexpr const wchar_t* kClass = L"prop_miner_C";
constexpr uint8_t kCollect = 4;
constexpr float kReach = 200.0f;
constexpr uint64_t kSampleMs = 250;
constexpr size_t kMaxPendingRigs = 512;
constexpr net::IntentBudget kClientBudget{4.0f, 4.0f};
constexpr net::IntentBudget kHostBudget{12.0f, 8.0f};

struct UpgradePart {
    Part part;
    const wchar_t* name;
    const wchar_t* specializedClass;
};
constexpr const wchar_t* kBaseProp = L"prop_C";
// list_props gives all three rows no spawn override, so normal items use prop_C.
constexpr UpgradePart kParts[] = {
    {Part::Gpu, L"miner_gpu", L"prop_gpu_C"},
    {Part::Slot, L"scrap_metal", nullptr},
    {Part::Fan, L"miner_fan", L"prop_cooler_C"},
};

UE_FACT_FN(kRowClaim, "miner_farm", L"prop_miner_C", L"actionOptionIndex", Declared);
UE_FACT_FN(kRowUpgrade, "miner_farm", L"prop_miner_C", L"upgrade", Declared);
UE_FACT_FN(kRowTick, "miner_farm", L"prop_miner_C", L"ReceiveTick", Declared);
UE_FACT_FN(kRowFire, "miner_farm", L"prop_miner_C", L"fireDamage", Declared);
UE_FACT_FN(kRowBreak, "miner_farm", L"prop_miner_C", L"broken", Declared);
UE_FACT_FN(kRowUpd, "miner_farm", L"prop_miner_C", L"upd", Declared);
UE_FACT_FN(kRowPlugged, "miner_farm", L"prop_miner_C", L"plugged", Declared);
UE_FACT_FN(kRowIgnite, "miner_farm", L"prop_C", L"ignite", Declared);
UE_FACT_FN(kRowFlameTick, "miner_farm", L"comp_flammable_C", L"ReceiveTick", Declared);
UE_FACT_FN(kRowFlameSpread, "miner_farm", L"comp_flammable_C", L"spreadFire", Declared);
UE_FACT_FN(kRowExtinguish, "miner_farm", L"comp_flammable_C", L"extinguish", Declared);
UE_FACT_FN(kRowMinerExtinguish, "miner_farm", L"prop_miner_C", L"extinguishFire", Declared);
constexpr int kTagIgnite = 0x4D4E4306, kTagFlameTick = 0x4D4E4307, kTagFlameSpread = 0x4D4E4308;
constexpr int kTagMinerExtinguish = 0x4D4E4309;

struct MinerFields {
    ue_wrap::CachedObjRef cls;
    int32_t tokens = -1, heat = -1, gpus = -1, slots = -1, fans = -1, power = -1;
    uint8_t powerMask = 0;
    bool ready = false;
} g_fields;

struct FlameFields {
    ue_wrap::CachedObjRef cls;
    int32_t burning = -1;
    uint8_t mask = 0;
} g_flameFields;
void* g_paintingFire = nullptr;

struct Published {
    ue_wrap::CachedObjRef actor;
    std::array<std::optional<State>, net::kMaxPeers> sent;
};
struct Received {
    State state;
    ue_wrap::CachedObjRef appliedTo;
    uint64_t seen = 0;
};

net::Session* g_session = nullptr;
uint64_t g_world = 0, g_nextSample = 0;
std::map<std::wstring, Published> g_host;
std::map<std::wstring, Received> g_client;
std::array<net::IntentBucket, net::kMaxPeers> g_incoming;
net::IntentBucket g_outgoing;
bool g_registered = false;

void ClearWorld() {
    g_world = W::Generation();
    g_nextSample = 0;
    g_host.clear();
    g_client.clear();
    g_incoming = {};
    g_outgoing.Reset();
    g_fields = {};
    g_flameFields = {};
}

bool InWorld(void* actor) {
    if (!actor || !g_session || hand_item::IsHandAxisActor(actor)) return false;
    if (g_session->role() == net::Role::Client) return net_pump::IsInAnnouncedWorld(actor);
    void* world = W::CurrentWorld();
    return world && W::WorldOf(actor) == world;
}

void* ResolveRig(const std::wstring& key) {
    if (key.empty() || key == L"None") return nullptr;
    void* actor = prop_key_index::Find(key);
    if (!actor || prop_key_index::AnotherHolder(key, actor) != prop_key_index::Read::Miss ||
        R::ClassOf(actor) != OI::ClassByName(kClass) || !InWorld(actor)) return nullptr;
    return actor;
}

bool ResolveFields(void* cls) {
    if (!cls) return false;
    if (!g_fields.cls.Is(cls)) {
        g_fields = {};
        g_fields.cls.Set(cls);
        g_fields.tokens = R::FindPropertyOffset(cls, L"accumulatedPoints");
        g_fields.heat = R::FindPropertyOffset(cls, L"overheat");
        g_fields.gpus = R::FindPropertyOffset(cls, L"upg_gpu");
        g_fields.slots = R::FindPropertyOffset(cls, L"upg_slots");
        g_fields.fans = R::FindPropertyOffset(cls, L"upg_fans");
        g_fields.ready = g_fields.tokens >= 0 && g_fields.heat >= 0 && g_fields.gpus >= 0 &&
                         g_fields.slots >= 0 && g_fields.fans >= 0 &&
                         R::FindBoolProperty(cls, L"powered", g_fields.power, g_fields.powerMask);
        if (!g_fields.ready) UE_LOGE("miner_farm: required fields unresolved on prop_miner_C");
    }
    return g_fields.ready;
}

template <typename T>
T Field(const uint8_t* actor, int32_t offset) {
    T value;
    std::memcpy(&value, actor + offset, sizeof(value));
    return value;
}

template <typename T>
void Write(uint8_t* actor, int32_t offset, T value) {
    std::memcpy(actor + offset, &value, sizeof(value));
}

bool IsBurning(void* flame) {
    if (!flame) return false;
    void* cls = R::ClassOf(flame);
    if (!g_flameFields.cls.Is(cls)) {
        g_flameFields = {};
        g_flameFields.cls.Set(cls);
        if (!R::FindBoolProperty(cls, L"isBurning", g_flameFields.burning, g_flameFields.mask))
            UE_LOGE("miner_farm: required isBurning field unresolved on native flame");
    }
    return g_flameFields.burning >= 0 && g_flameFields.mask &&
           (static_cast<const uint8_t*>(flame)[g_flameFields.burning] & g_flameFields.mask) != 0;
}

void* FlameOwner(void* flame) {
    static R::InstanceOffset ownerOffset{L"owner"};
    const auto off = ownerOffset.Of(flame);
    if (off < 0) return nullptr;
    return Field<void*>(static_cast<const uint8_t*>(flame), off);
}

bool Extinguish(void* flame) {
    if (!IsBurning(flame)) return true;
    const auto fn = ue_wrap::facts::ResolveOn(kRowExtinguish, R::ClassOf(flame));
    return ue_wrap::component_calls::CallParamless(flame, fn.Fn());
}

bool PaintFlame(void* actor, bool burning) {
    void* flame = ue_wrap::prop::PropFlameBase(actor);
    if (!burning) return Extinguish(flame);
    // The native ignition makes the authentic emitter and audio, including its mesh bounds and
    // attachment. Gate fuel loss, fire spread, and the local weather extinguish before lighting.
    if (!SG::NameWatchLive(kRowIgnite, kTagIgnite) ||
        !SG::NameWatchLive(kRowFlameTick, kTagFlameTick) ||
        !SG::NameWatchLive(kRowFlameSpread, kTagFlameSpread) ||
        !SG::NameWatchLive(kRowMinerExtinguish, kTagMinerExtinguish)) return false;
    if (!IsBurning(flame)) {
        g_paintingFire = actor;
        const bool called = ue_wrap::prop::CallIgnite(actor, 1.0f);
        g_paintingFire = nullptr;
        if (!called) return false;
        flame = ue_wrap::prop::PropFlameBase(actor);
        if (!IsBurning(flame)) return false;
    }
    if (FlameOwner(flame) != actor) {
        Extinguish(flame);
        return false;
    }
    ue_wrap::engine::SetComponentTickEnabled(flame, false);
    return true;
}

bool ReadState(void* actor, State& out) {
    if (!ResolveFields(R::ClassOf(actor))) return false;
    const auto* data = static_cast<const uint8_t*>(actor);
    const int32_t gpus = Field<int32_t>(data, g_fields.gpus);
    const int32_t slots = Field<int32_t>(data, g_fields.slots);
    const int32_t fans = Field<int32_t>(data, g_fields.fans);
    if (gpus < 0 || gpus > wire::kMaxGpu || slots < 0 || slots > wire::kMaxGpu ||
        fans < 0 || fans > wire::kMaxFans) return false;
    out = {Field<int32_t>(data, g_fields.tokens), Field<float>(data, g_fields.heat),
           static_cast<uint8_t>(gpus), static_cast<uint8_t>(slots), static_cast<uint8_t>(fans),
           static_cast<uint8_t>((data[g_fields.power] & g_fields.powerMask) ? wire::kPowered : 0)};
    if (IsBurning(ue_wrap::prop::PropFlameBase(actor))) out.flags |= wire::kBurning;
    return wire::Valid(out);
}

bool Apply(void* actor, const State& row, bool firstApply) {
    State local{};
    const bool read = ReadState(actor, local);
    if (!g_fields.ready) return false;
    if (!firstApply && read && local == row) return true;
    const bool parts = firstApply || !read ||
                       local.gpus != row.gpus || local.slots != row.slots || local.fans != row.fans;
    auto* data = static_cast<uint8_t*>(actor);
    Write(data, g_fields.tokens, row.tokens);
    Write(data, g_fields.heat, row.heat);
    Write(data, g_fields.gpus, static_cast<int32_t>(row.gpus));
    Write(data, g_fields.slots, static_cast<int32_t>(row.slots));
    Write(data, g_fields.fans, static_cast<int32_t>(row.fans));
    const bool power = (data[g_fields.power] & g_fields.powerMask) != 0;
    if (wire::Powered(row)) data[g_fields.power] |= g_fields.powerMask;
    else data[g_fields.power] &= static_cast<uint8_t>(~g_fields.powerMask);
    // upd owns the instance meshes, power material, capacity and audio volumes.
    if (parts) {
        const auto fn = ue_wrap::facts::ResolveOn(kRowUpd, R::ClassOf(actor));
        if (!ue_wrap::component_calls::CallParamless(actor, fn.Fn())) return false;
    } else if (power != wire::Powered(row)) {
        const auto fn = ue_wrap::facts::ResolveOn(kRowPlugged, R::ClassOf(actor));
        if (!ue_wrap::component_calls::CallParamless(actor, fn.Fn())) return false;
    }
    if (firstApply || wire::Burning(local) != wire::Burning(row))
        return PaintFlame(actor, wire::Burning(row));
    return true;
}

bool Send(net::Session& session, int slot, const Frame& frame) {
    return session.SendReliableToSlot(slot, net::ReliableKind::MinerFarm, &frame, sizeof(frame));
}

void Publish(net::Session& session, void* actor, const std::wstring& key) {
    Frame row{};
    if (key.size() > sizeof(row.key.data) || !ReadState(actor, row.state)) return;
    net::WireKeyFromString(key, row.key);
    auto& p = g_host[key];
    if (!p.actor.Is(actor)) {
        p = {};
        p.actor.Set(actor);
    }
    for (int slot = 1; slot < net::kMaxPeers; ++slot) {
        if (session.IsSlotWorldReady(slot) && p.sent[slot] != row.state && Send(session, slot, row))
            p.sent[slot] = row.state;
    }
}

void SearchRigs(net::Session& session) {
    if (void* cls = OI::ClassByName(kClass)) {
        OI::ForEachInstance(cls, [](void* ctx, void* actor, int32_t) {
            if (!InWorld(actor)) return;
            const auto key = ue_wrap::prop::GetKeyString(actor);
            if (ResolveRig(key) == actor) Publish(*static_cast<net::Session*>(ctx), actor, key);
        }, &session);
    }
    std::erase_if(g_host, [](const auto& pair) { return !pair.second.actor.Get(); });
}

void ApplyRigs() {
    for (auto& [key, row] : g_client) {
        void* actor = ResolveRig(key);
        if (!actor) continue;
        const bool firstApply = !row.appliedTo.Is(actor);
        if (!Apply(actor, row.state, firstApply)) {
            row.appliedTo.Reset();
            continue;
        }
        if (!firstApply) continue;
        row.appliedTo.Set(actor);
        UE_LOGI("miner_farm: client key='%ls' gpu=%u slots=%u fans=%u tokens=%d heat=%.2f power=%d burning=%d",
                key.c_str(), row.state.gpus, row.state.slots, row.state.fans, row.state.tokens,
                row.state.heat, wire::Powered(row.state), wire::Burning(row.state));
    }
}

bool IsClientInWorld(void* actor) {
    return g_session && g_session->connected() && g_session->role() == net::Role::Client && InWorld(actor);
}

SG::Verdict HostOnly(const SG::Call& call) {
    return IsClientInWorld(call.object) ? SG::Verdict::Cancel : SG::Verdict::Run;
}

bool IsClientMiner(void* actor) {
    return actor && R::ClassOf(actor) == OI::ClassByName(kClass) && IsClientInWorld(actor);
}

SG::Verdict BeforeIgnite(const SG::Call& call) {
    return call.object != g_paintingFire && IsClientMiner(call.object) ? SG::Verdict::Cancel : SG::Verdict::Run;
}

SG::Verdict BeforeFlameSimulation(const SG::Call& call) {
    void* owner = FlameOwner(call.object);
    return owner && R::IsLive(owner) && IsClientMiner(owner) ? SG::Verdict::Cancel : SG::Verdict::Run;
}

bool SendRequest(const SG::Call& call, Kind kind, Part part) {
    Frame request{};
    request.kind = kind;
    request.part = part;
    const auto key = ue_wrap::prop::GetKeyString(call.object);
    if (key.size() > sizeof(request.key.data) || ResolveRig(key) != call.object ||
        !g_outgoing.Take(kClientBudget, net::NowMs())) return false;
    net::WireKeyFromString(key, request.key);
    return Send(*g_session, 0, request);
}

SG::Verdict BeforeClaim(const SG::Call& call) {
    if (!IsClientInWorld(call.object)) return SG::Verdict::Run;
    const int32_t action = R::FindParamOffset(call.function, L"action");
    if (call.locals && action >= 0 && call.locals[action] != kCollect) return SG::Verdict::Run;
    if (call.locals && action >= 0) SendRequest(call, Kind::Claim, Part::None);
    return SG::Verdict::Cancel;
}

SG::Verdict BeforeUpgrade(const SG::Call& call) {
    if (!IsClientInWorld(call.object)) return SG::Verdict::Run;
    // The native upgrade body is reached only after playerUsedOn verifies the blocking hit.
    // Let valid installs consume the actual hand item through that body. A refused attempt must
    // report false to its caller, which then leaves the item in the player's hand.
    const int32_t nameOff = R::FindParamOffset(call.function, L"upgrade");
    const int32_t okOff = R::FindParamOffset(call.function, L"success");
    auto* success = okOff >= 0 ? SG::OutParamPtr(call, okOff) : nullptr;
    if (success) *success = 0;
    void* held = hand_item::LocalHandActor();
    if (!held || !call.locals || nameOff < 0 || !success) return SG::Verdict::Cancel;
    const auto name = Field<R::FName>(call.locals, nameOff);
    for (const auto& part : kParts) {
        if (!R::NameEquals(name, part.name)) continue;
        const auto cls = R::ToString(R::NameOf(R::ClassOf(held)));
        if ((_wcsicmp(cls.c_str(), kBaseProp) != 0 &&
             (!part.specializedClass || _wcsicmp(cls.c_str(), part.specializedClass) != 0)) ||
            !R::NameEquals(ue_wrap::prop::GetPropName(held), part.name)) return SG::Verdict::Cancel;
        State local{};
        if (!ReadState(call.object, local)) return SG::Verdict::Cancel;
        if (!wire::CanInstall(local, part.part)) return SG::Verdict::Run;  // native rejection hint
        hand_item::AnnounceHeldNow(*g_session, players::Registry::Get().Local(), held);
        if (SendRequest(call, Kind::Upgrade, part.part)) return SG::Verdict::Run;
        return SG::Verdict::Cancel;
    }
    return SG::Verdict::Run;
}

void Refund(const UpgradePart& part, const wchar_t* className, uint8_t sender, void* rig, R::FName name) {
    void* cls = OI::ClassByName(className);
    auto* puppet = players::Registry::Get().Puppet(sender);
    void* body = puppet ? puppet->GetActor() : nullptr;
    ue_wrap::FVector at{};
    const bool placed = (body && ue_wrap::engine::TryGetActorLocation(body, at)) ||
                        ue_wrap::engine::TryGetActorLocation(rig, at);
    if (placed) at.Z += 40.f;
    const bool spawned = cls && placed && name.ComparisonIndex &&
        ue_wrap::engine::SpawnActor(cls, at, false, [](void* p, void* actor) {
            ue_wrap::prop::WritePropName(actor, *static_cast<const R::FName*>(p));
        }, &name);
    if (!spawned) UE_LOGE("miner_farm: could not refund %ls to slot=%u", part.name, sender);
}

bool HostInstall(net::Session& session, uint8_t sender, void* rig, const State& local, Part selected) {
    for (const auto& part : kParts) {
        if (part.part != selected) continue;
        hand_item::ApplyOwedNow(session, sender);
        const wchar_t* cls = hand_item::HeldClassIs(sender, kBaseProp) ? kBaseProp : part.specializedClass;
        if (!cls || !hand_item::HeldClassIs(sender, cls) ||
            _wcsicmp(hand_item::HeldItem(sender).c_str(), part.name) != 0 ||
            !hand_spend::Spend(sender, cls, 1)) return false;
        const R::FName name = ue_wrap::fname_utils::StringToFName(part.name);
        if (wire::CanInstall(local, part.part) && name.ComparisonIndex) {
            ue_wrap::ParamFrame args(ue_wrap::facts::ResolveOn(kRowUpgrade, R::ClassOf(rig)).Fn());
            if (args.Set(L"upgrade", name) && ue_wrap::Call(rig, args) && args.Get<uint8_t>(L"success")) return true;
        }
        Refund(part, cls, sender, rig, name);
        return false;
    }
    return false;
}

void HostRequest(net::Session& session, const Frame& request, const std::wstring& key, uint8_t sender) {
    if (!session.IsSlotWorldReady(sender) || !g_incoming[sender].Take(kHostBudget, net::NowMs())) return;
    void* rig = ResolveRig(key);
    const auto target = element::IntentTarget::ForClientIntent(session, sender, kReach);
    State local{};
    const bool allowed = rig && target.Authorize(rig) && ReadState(rig, local);
    bool accepted = false;
    if (request.kind == Kind::Claim) {
        if (allowed && wire::CanClaim(local)) {
            ue_wrap::ParamFrame args(ue_wrap::facts::ResolveOn(kRowClaim, R::ClassOf(rig)).Fn());
            accepted = args.Set(L"action", kCollect) && ue_wrap::Call(rig, args);
        }
    } else {
        // A reached rig may already have lost the slot to another player. In that case
        // refund the checked hand spend. An unreachable or nonexistent rig buys nothing.
        if (allowed) accepted = HostInstall(session, sender, rig, local, request.part);
    }
    UE_LOGI("miner_farm: host %s slot=%u key='%ls' %s",
            request.kind == Kind::Claim ? "claim" : "upgrade", sender, key.c_str(), accepted ? "applied" : "refused");
    if (rig) {
        // Also send an unchanged result to a guest whose local prediction lost the race.
        const auto it = g_host.find(key);
        if (it != g_host.end()) it->second.sent[sender].reset();
        Publish(session, rig, key);
    }
}

bool AllowBirthRecord(void* actor, uint8_t sender) {
    return prop_save_data::AwaitsRecordFrom(ue_wrap::prop::GetKeyString(actor), sender);
}

}  // namespace

void Install(net::Session* session) {
    if (g_session != session) ClearWorld();
    g_session = session;
    if (g_registered) return;
    g_registered = true;
    const bool claim = SG::WatchName(kRowClaim, 0x4D4E4301, &BeforeClaim, nullptr);
    const bool upgrade = SG::WatchName(kRowUpgrade, 0x4D4E4302, &BeforeUpgrade, nullptr);
    const bool tick = SG::WatchName(kRowTick, 0x4D4E4303, &HostOnly, nullptr);
    const bool fire = SG::WatchName(kRowFire, 0x4D4E4304, &HostOnly, nullptr);
    const bool broken = SG::WatchName(kRowBreak, 0x4D4E4305, &HostOnly, nullptr);
    const bool ignite = SG::WatchName(kRowIgnite, kTagIgnite, &BeforeIgnite, nullptr);
    const bool flameTick = SG::WatchName(kRowFlameTick, kTagFlameTick, &BeforeFlameSimulation, nullptr);
    const bool flameSpread = SG::WatchName(kRowFlameSpread, kTagFlameSpread, &BeforeFlameSimulation, nullptr);
    const bool extinguish = SG::WatchName(kRowMinerExtinguish, kTagMinerExtinguish, &HostOnly, nullptr);
    if (!claim || !upgrade || !tick || !fire || !broken || !ignite || !flameTick || !flameSpread || !extinguish)
        UE_LOGE("miner_farm: one or more native watches could not be registered");
    prop_record_gates::RegisterIntentGate(kClass, &AllowBirthRecord);
}

void Tick() {
    if (!g_session || !g_session->connected()) return;
    if (g_world != W::Generation()) ClearWorld();
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay) return;
    const auto now = net::NowMs();
    if (now < g_nextSample) return;
    g_nextSample = now + kSampleMs;
    if (g_session->role() == net::Role::Host) SearchRigs(*g_session);
    else if (net_pump::HasAnnouncedWorldReady()) ApplyRigs();
}

void Reseed(int slot) {
    if (slot <= 0 || slot >= net::kMaxPeers) return;
    for (auto& [key, row] : g_host) row.sent[slot].reset();
    g_nextSample = 0;
}

void OnPeerLeft(uint8_t slot) {
    if (slot == 0 || slot >= net::kMaxPeers) return;
    g_incoming[slot].Reset();
    Reseed(slot);
}

void Reset() {
    if (g_world == W::Generation()) {
        for (auto& [key, row] : g_client)
            if (void* actor = row.appliedTo.Get())
                Extinguish(ue_wrap::prop::PropFlameBase(actor));
    }
    ClearWorld();
    g_session = nullptr;
}

void OnMessage(net::Session& session, const void* data, size_t bytes, uint8_t sender) {
    if (!data || bytes != sizeof(Frame) || !session.connected() ||
        W::CurrentWorldKind() != W::WorldKind::Gameplay) return;
    Frame frame{};
    std::memcpy(&frame, data, bytes);
    const bool host = session.role() == net::Role::Host;
    if (!wire::Accepts(frame, bytes, host, sender)) return;
    if (g_world != W::Generation()) ClearWorld();
    const auto key = net::StringFromWireKey(frame.key);
    if (host) {
        HostRequest(session, frame, key, sender);
        return;
    }
    if (g_client.size() >= kMaxPendingRigs && !g_client.contains(key)) {
        // Preserve the applied rows and evict the oldest unresolved rig.
        auto oldest = g_client.end();
        for (auto it = g_client.begin(); it != g_client.end(); ++it)
            if (!it->second.appliedTo.Get() &&
                (oldest == g_client.end() || it->second.seen < oldest->second.seen)) oldest = it;
        if (oldest == g_client.end()) return;
        g_client.erase(oldest);
    }
    auto& pending = g_client[key];
    pending.state = frame.state;
    pending.seen = net::NowMs();
}

}  // namespace coop::miner_farm
