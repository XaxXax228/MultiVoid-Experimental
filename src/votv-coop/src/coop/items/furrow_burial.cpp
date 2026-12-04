#include "coop/items/furrow_burial.h"

#include "coop/element/intent_authority.h"
#include "coop/element/registry.h"
#include "coop/element/world_actor.h"
#include "coop/items/player_inventory_sync.h"
#include "coop/items/save_record_wire.h"
#include "coop/net/blob_chunks.h"
#include "coop/net/intent_bucket.h"
#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/player/hand_item.h"
#include "coop/player/hand_spend.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/props/prop_echo_suppress.h"
#include "coop/props/prop_key_index.h"
#include "coop/props/prop_lifecycle.h"
#include "coop/props/prop_record_wire.h"
#include "coop/props/prop_save_data.h"
#include "coop/session/net_pump.h"
#include "coop/world/world_actor_sync.h"

#include "ue_wrap/actors/broom.h"
#include "ue_wrap/actors/container_inventory.h"
#include "ue_wrap/actors/floppy_disc.h"
#include "ue_wrap/actors/inventory.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/actors/save_record.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/core/ufunction_hook.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/hit_result.h"
#include "ue_wrap/engine/world_identity.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace coop::furrow_burial {
namespace {

namespace E = ue_wrap::engine;
namespace I = ue_wrap::inventory;
namespace P = ue_wrap::prop;
namespace R = ue_wrap::reflection;
namespace SG = ue_wrap::script_gate;
namespace SR = ue_wrap::save_record;
namespace UH = ue_wrap::ufunction_hook;
namespace W = ue_wrap::world_identity;
namespace RC = coop::props::prop_record_wire;
namespace Wire = coop::save_record_wire;

UE_FACT_FN(kUsedOn, "furrow_burial", L"dirthole_C", L"playerUsedOn", Declared);
UE_FACT_FN(kDrop, "furrow_burial", L"mainPlayer_C", L"simulateDrop", Declared);
UE_FACT_FN(kBeginSpawn, "furrow_burial", L"GameplayStatics", L"BeginDeferredActorSpawnFromClass", Declared);
constexpr int kTag = 0x52425552;
constexpr uint64_t kRetryMs = 1500;
constexpr uint64_t kWaitForBodyMs = 4000;
constexpr uint64_t kChunkSweepMs = 1000;
constexpr float kDefaultReach = 300.f;
constexpr net::IntentBudget kBudget{3.f, 2.f};
constexpr uint32_t kMaxWireBytes = sizeof(uint32_t) + sizeof(uint16_t) + RC::kMaxRecordBytes;
constexpr size_t kChunkBytes = sizeof(net::BlobChunkPayload{}.data);

struct ClientPledge {
    uint32_t id = 0;
    uint32_t world = 0;
    uint64_t retryAt = 0;
    std::wstring cls, name, key;
    std::vector<uint8_t> bytes;
};

struct HostRequest {
    element::ElementId eid = element::kInvalidId;
    uint32_t world = 0;
    uint32_t holdGeneration = 0;
    uint64_t expires = 0;
    ue_wrap::CachedObjRef furrow;
    SR::SaveRecord record;
    std::wstring name;
};

struct HostSlot {
    uint32_t id = 0;
    bool accepted = false;
    bool owes = false;
    net::IntentBucket budget;
    std::optional<HostRequest> pending;
};

net::Session* g_session = nullptr;
ClientPledge g_pledge;
uint32_t g_nextId = 0;
blob_chunks::Assembler g_assembler;
std::array<HostSlot, net::kMaxPeers> g_peers;
uint64_t g_sweepAt = 0;
bool g_useWatch = false;
bool g_dropWatch = false;
void* g_spawnFn = nullptr;

// processBuriedItem first creates a prop, then stores it as dirthole_item_C.ac. Its
// Init may try to announce a world prop before it is attached to the buried marker.
struct Buried {
    ue_wrap::CachedObjRef prop;
    ue_wrap::CachedObjRef marker;
};
std::unordered_map<void*, Buried> g_buried;
void* g_nativeFurrow = nullptr;
int g_localUseDepth = 0;
Buried g_birth;

bool Guest() { return g_session && g_session->connected() && g_session->role() == net::Role::Client; }
bool Current(void* actor) {
    void* world = W::CurrentWorld();
    return actor && world && W::WorldOf(actor) == world;
}

bool ValidKey(const std::wstring& key) {
    return !key.empty() && key != L"None" && key.size() <= sizeof(net::WireKey{}.data) &&
           std::all_of(key.begin(), key.end(), [](wchar_t c) {
               return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                      (c >= L'0' && c <= L'9') || c == L'_' || c == L'-';
           });
}

template<typename T>
bool ReadParam(const SG::Call& call, R::ParamOffset& field, T& out) {
    const int32_t offset = field.Of(call.function);
    if (offset < 0 || !call.locals) return false;
    std::memcpy(&out, call.locals + offset, sizeof(out));
    return true;
}

element::WorldActor* FurrowRow(element::ElementId eid) {
    auto* row = element::Registry::Get().Get(eid);
    return row && row->GetType() == element::ElementType::WorldActor ? static_cast<element::WorldActor*>(row) : nullptr;
}

bool BeginNativeBurial(void* furrow);
void FinishNativeBurial();

void RetryPledge() {
    g_pledge.retryAt = net::NowMs() + kRetryMs;
    blob_chunks::SendBlobToSlot(g_session, 0, net::ReliableKind::RakeFurrowBury, g_pledge.id, g_pledge.bytes);
}

SG::Verdict OnUsedOn(const SG::Call& call) {
    if (!g_session || !ue_wrap::broom::IsFurrow(call.object)) return SG::Verdict::Run;
    if (g_session->role() == net::Role::Host) {
        // The local host plays the stock verb as well. Watch only furrows this host authored.
        const auto eid = element::Registry::Get().EidForActor(call.object);
        const auto* row = FurrowRow(eid);
        if (row && !row->IsMirror() && row->GetActor() == call.object && Current(call.object) &&
            BeginNativeBurial(call.object)) g_localUseDepth = call.depth;
        return SG::Verdict::Run;
    }
    if (!Guest() || !world_actor_sync::IsMirroredActor(call.object)) return SG::Verdict::Run;
    if (!Current(call.object) || !net_pump::IsInAnnouncedWorld(call.object) || g_pledge.id ||
        !SG::NameWatchLive(kDrop, kTag)) return SG::Verdict::Cancel;

    static R::ParamOffset playerField(L"player"), heldField(L"holdObject");
    void* player = nullptr;
    void* held = nullptr;
    if (!ReadParam(call, playerField, player) || !ReadParam(call, heldField, held) ||
        !player || player != players::Registry::Get().Local() || !held ||
        held != hand_item::LocalHandActor()) return SG::Verdict::Cancel;

    const auto eid = element::Registry::Get().EidForActor(call.object);
    auto* row = FurrowRow(eid);
    if (!element::Registry::IsAllowedHostAllocatedEid(eid) || !row || !row->IsMirror() ||
        row->GetActor() != call.object) return SG::Verdict::Cancel;
    SR::SaveRecord record;
    std::wstring name;
    if (!SR::CaptureOwnRecord(held, record) || !RC::PutNameOk(record) || !SR::RecordName(record, name) ||
        !ValidKey(record.key) || record.key != I::ReadHeldItemKey()) return SG::Verdict::Cancel;

    std::vector<uint8_t> bytes;
    Wire::AppU32(bytes, static_cast<uint32_t>(eid));
    if (!RC::AppRecord(bytes, record)) return SG::Verdict::Cancel;
    hand_item::AnnounceHeldNow(*g_session, player, held);
    if (++g_nextId == 0) ++g_nextId;
    g_pledge = {g_nextId, W::Generation(), 0, std::move(record.className), std::move(name),
               std::move(record.key), std::move(bytes)};
    RetryPledge();
    UE_LOGI("[FURROW-BURIAL] CLIENT requested eid=%u id=%u", static_cast<unsigned>(eid), g_nextId);
    return SG::Verdict::Cancel;
}

void OnUsedOnDone(const SG::Call& call) {
    if (g_localUseDepth != 0 && g_localUseDepth == call.depth && g_nativeFurrow == call.object) {
        g_localUseDepth = 0;
        FinishNativeBurial();
    }
}

SG::Verdict OnDrop(const SG::Call& call) {
    if (Guest() && g_pledge.id && g_pledge.world == W::Generation() &&
        call.object == players::Registry::Get().Local() && I::ReadHeldItemKey() == g_pledge.key)
        return SG::Verdict::Cancel;
    return SG::Verdict::Run;
}

void OnBurialBirth(void*, void* source, void* spawned) {
    if (!ue_wrap::game_thread::IsGameThread() || !g_nativeFurrow || source != g_nativeFurrow || !spawned) return;
    const auto frame = UH::CurrentCallerFrame();
    if (!frame.function || !R::NameEquals(R::NameOf(frame.function), L"processBuriedItem")) return;
    void* cls = R::ClassOf(spawned);
    if (R::NameEquals(R::NameOf(cls), L"dirthole_item_C")) g_birth.marker.Set(spawned);
    else if (SR::IsPropClass(cls)) g_birth.prop.Set(spawned);
}

void* PointerField(void* object, R::InstanceOffset& field) {
    if (!object) return nullptr;
    const int32_t offset = field.Of(object);
    if (offset < 0) return nullptr;
    void* value = nullptr;
    std::memcpy(&value, static_cast<uint8_t*>(object) + offset, sizeof(value));
    return value;
}

bool BeginNativeBurial(void* furrow) {
    if (g_nativeFurrow || !g_spawnFn || !UH::SetArmed(g_spawnFn, &OnBurialBirth, true)) return false;
    g_birth = {};
    g_nativeFurrow = furrow;
    return true;
}

void FinishNativeBurial() {
    UH::SetArmed(g_spawnFn, &OnBurialBirth, false);
    g_nativeFurrow = nullptr;
    static R::InstanceOffset payloadField(L"ac");
    if (void* prop = g_birth.prop.Get(); prop && PointerField(g_birth.marker.Get(), payloadField) == prop)
        g_buried[prop] = g_birth;
    g_birth = {};
}

// Keep the request's native save data on a temporary held actor, with the original
// key for getData. The engine may destroy the copy, never the host's actual hand.
struct TemporaryHand {
    ue_wrap::CachedObjRef actor;
    void* pawn = nullptr;
    void* previous = nullptr;
    bool equipped = false;

    ~TemporaryHand() {
        if (equipped) E::WriteMainPlayerHoldingActor(pawn, previous);
        if (void* copy = actor.Get()) E::DestroyActor(copy);
    }

    bool Make(void* holder, void* cls, const HostRequest& request) {
        ue_wrap::FVector at{};
        E::MainPlayerGrabState before{};
        if (!E::TryGetActorLocation(holder, at) || !E::ReadMainPlayerGrabState(holder, before)) return false;
        void* copy = nullptr;
        {
            prop_echo_suppress::ScopedMirrorSpawn quiet;
            copy = E::BeginDeferredSpawn(cls, at, {});
        }
        if (!copy) return false;
        actor.Set(copy);
        prop_echo_suppress::MarkMirrorSpawn(copy);
        prop_echo_suppress::MarkIncomingDestroy(copy);
        const auto row = ue_wrap::fname_utils::StringToFName(request.name);
        if (!P::WritePropName(copy, row) || !E::FinishDeferredSpawn(copy, at, {})) return false;
        if (SR::OverridesGetData(cls) && !SR::ApplyRecord(copy, request.record, SR::ClassLoad::LookupOnly)) return false;
        E::SetActorSimulatePhysics(copy, false);
        E::SetActorEnableCollision(copy, false);
        E::SetActorHiddenInGame(copy, true);
        // The temporary actor's key is read by this synchronous native getData only.
        // Do not register it as a stable world prop under the pledged item's key.
        static R::InstanceOffset keyField(L"key");
        const int32_t offset = keyField.Of(copy);
        const auto key = ue_wrap::fname_utils::StringToFName(request.record.key);
        if (offset < 0 || !R::NameEquals(key, request.record.key.c_str())) return false;
        std::memcpy(static_cast<uint8_t*>(copy) + offset, &key, sizeof(key));
        pawn = holder;
        previous = before.holdingActor;
        equipped = E::WriteMainPlayerHoldingActor(holder, copy);
        return equipped;
    }
};

bool ValidRecord(HostRequest& request, void* cls) {
    if (!SR::IsPropClass(cls)) return false;
    if (ue_wrap::floppy_disc::IsDiscClass(cls)) {
        int32_t writes = 0;
        if (!ue_wrap::floppy_disc::ReadDefaultReadWrites(cls, writes) ||
            !ue_wrap::floppy_disc::DiscLeafOk(request.record, writes, nullptr)) return false;
    }
    if (ue_wrap::container_inventory::IsContainerRecord(request.record))
        ue_wrap::container_inventory::ClearInventoryIndex(request.record);
    return true;
}

bool RefuseNative(const char* reason) {
    UE_LOGI("[FURROW-BURIAL] native use refused: %s", reason);
    return false;
}

bool RunNative(HostRequest& request, void* furrow, void* pawn, uint8_t slot) {
    if (!g_spawnFn) return RefuseNative("burial spawn witness unavailable");
    const auto resolved = ue_wrap::class_resolve::ResolveClass(request.record.className.c_str(), P::PropFamily(),
                                                               ue_wrap::class_resolve::Load::LookupOnly);
    if (!ValidRecord(request, resolved.cls)) return RefuseNative("held record did not match a loaded prop");
    TemporaryHand hand;
    if (!hand.Make(pawn, resolved.cls, request)) return RefuseNative("temporary hand could not be equipped");
    auto* copy = hand.actor.Get();
    static R::InstanceOffset holeField(L"hole");
    void* component = PointerField(furrow, holeField);
    const auto use = ue_wrap::facts::Resolve(kUsedOn);
    ue_wrap::ParamFrame frame(use.Fn());
    ue_wrap::FVector at{};
    const auto name = ue_wrap::fname_utils::StringToFName(request.name);
    if (!copy || !component || !E::TryGetActorLocation(furrow, at) ||
        !frame.Set(L"player", pawn) || !frame.Set(L"holdObject", copy) ||
        !frame.Set(L"lookAtComponent", component) || !frame.Set(L"holdPropName", name) ||
        !ue_wrap::hit_result::Write(frame, L"hit", furrow, component, at))
        return RefuseNative("playerUsedOn inputs unavailable");
    // filterItems runs before any native mutation, including the dirtball branch.
    void* filterFn = R::FindDispatchFunctionCached(R::ClassOf(furrow), L"filterItems");
    ue_wrap::ParamFrame filter(filterFn);
    bool blocked = true;
    if (!filter.Set(L"Object", copy) || !ue_wrap::Call(furrow, filter) ||
        !filter.GetRaw(L"blocked", &blocked, sizeof(blocked)) || blocked ||
        !BeginNativeBurial(furrow)) return RefuseNative("stock item filter or native spawn witness rejected use");
    if (!hand_spend::Spend(slot, request.record.className.c_str(), 1)) {
        FinishNativeBurial();
        return RefuseNative("this hold had no spend remaining");
    }
    const bool dispatched = ue_wrap::Call(furrow, frame);
    FinishNativeBurial();
    // Both stock branches retire the furrow and consume its held input on success.
    if (dispatched && !request.furrow.Alive() && !hand.actor.Alive()) return true;
    return RefuseNative("stock use left the furrow or held copy intact");
}

void SendResult(uint8_t slot, HostSlot& host) {
    std::array<uint8_t, 5> payload{};
    std::memcpy(payload.data(), &host.id, sizeof(host.id));
    payload.back() = static_cast<uint8_t>(host.accepted);
    host.owes = !g_session->SendReliableToSlot(slot, net::ReliableKind::RakeFurrowBuryResult,
                                              payload.data(), static_cast<int>(payload.size()));
}

void TickPeer(uint8_t slot) {
    auto& host = g_peers[slot];
    if (!g_session->IsSlotWorldReady(slot)) return;
    if (host.pending) {
        auto& request = *host.pending;
        const auto* puppet = players::Registry::Get().Puppet(slot);
        void* pawn = puppet && puppet->valid() && puppet->HasPose() ? puppet->GetActor() : nullptr;
        if (net::NowMs() < request.expires && request.world == W::Generation() && request.furrow.Alive() &&
            hand_item::HoldGeneration(slot) == request.holdGeneration &&
            hand_item::HeldClassIs(slot, request.record.className.c_str())) {
            if (!Current(pawn)) return;
            float reach = kDefaultReach, nativeReach = 0.f;
            if (E::ReadMainPlayerArmLength(pawn, nativeReach) && std::isfinite(nativeReach) &&
                nativeReach > 0.f && nativeReach < 1000.f) reach = nativeReach;
            const auto target = element::IntentTarget::ForClientIntent(*g_session, slot, reach).Resolve(
                request.eid, element::ElementType::WorldActor);
            if (target.outcome == element::IntentOutcome::NoBody) return;
            host.accepted = target && request.furrow.Is(target.actor) &&
                            RunNative(request, target.actor, pawn, slot);
        }
        UE_LOGI("[FURROW-BURIAL] HOST %s eid=%u id=%u slot=%u", host.accepted ? "committed" : "refused",
                static_cast<unsigned>(request.eid), host.id, slot);
        host.pending.reset();
        host.owes = true;
    }
    if (host.owes) SendResult(slot, host);
}

void ReapBuriedProps() {
    for (auto it = g_buried.begin(); it != g_buried.end();) {
        void* prop = it->second.prop.Get();
        if (!prop) { it = g_buried.erase(it); continue; }
        int32_t off = -1;
        uint8_t mask = 0;
        if (it->second.marker.Alive() || !R::FindBoolProperty(R::ClassOf(prop), L"bHidden", off, mask) ||
            off < 0 || (static_cast<const uint8_t*>(prop)[off] & mask) != 0) {
            ++it;
            continue;
        }
        it = g_buried.erase(it);
        prop_lifecycle::ExpressSpawnedProp(prop);
        prop_save_data::PublishHostBirth(g_session, prop);
    }
}

}  // namespace

bool IsBuriedPayload(void* actor) {
    if (!actor || !ue_wrap::game_thread::IsGameThread()) return false;
    if (g_nativeFurrow && g_birth.prop.Is(actor)) return true;
    const auto it = g_buried.find(actor);
    return it != g_buried.end() && it->second.prop.Is(actor);
}

void Install(net::Session* session) {
    g_session = session;
    if (!g_useWatch) g_useWatch = SG::WatchName(kUsedOn, kTag, &OnUsedOn, &OnUsedOnDone);
    if (!g_dropWatch) g_dropWatch = SG::WatchName(kDrop, kTag, &OnDrop, nullptr);
    if (!g_spawnFn) {
        const auto spawn = ue_wrap::facts::Resolve(kBeginSpawn);
        if (UH::InstallPostHook(spawn, &OnBurialBirth, false)) g_spawnFn = spawn.Fn();
    }
}

void OnChunk(net::Session& session, const net::BlobChunkPayload& chunk, uint8_t slot) {
    if (&session != g_session || session.role() != net::Role::Host || !slot || slot >= g_peers.size() ||
        !session.IsSlotWorldReady(slot) || !chunk.blobSeq ||
        chunk.chunks > (kMaxWireBytes + kChunkBytes - 1) / kChunkBytes) return;
    auto& host = g_peers[slot];
    if (chunk.blobSeq == host.id) {
        if (!host.pending && chunk.chunkIdx == 0) host.owes = true;
        return;
    }
    if (host.pending || (host.id && static_cast<int32_t>(chunk.blobSeq - host.id) <= 0)) return;
    std::vector<uint8_t> bytes;
    if (!g_assembler.OnChunk(chunk, slot, bytes)) return;
    host.id = chunk.blobSeq;
    host.accepted = false;
    host.owes = true;

    HostRequest request;
    size_t off = 0;
    uint32_t eid = 0;
    if (!host.budget.Take(kBudget, net::NowMs()) || !Wire::RdU32(bytes, off, eid) ||
        !element::Registry::IsAllowedHostAllocatedEid(eid) ||
        !RC::RdRecordToEnd(bytes, off, request.record, nullptr) || !ValidKey(request.record.key) ||
        !RC::PutNameOk(request.record) || !SR::RecordName(request.record, request.name)) return;
    hand_item::ApplyOwedNow(session, slot);
    if (!hand_item::HeldClassIs(slot, request.record.className.c_str()) ||
        ::_wcsicmp(hand_item::HeldItem(slot).c_str(), request.name.c_str()) != 0) return;
    request.eid = static_cast<element::ElementId>(eid);
    auto* row = FurrowRow(request.eid);
    if (!row || row->IsMirror()) return;
    void* actor = row->GetActor();
    if (!R::IsLiveByIndex(actor, row->GetInternalIdx()) || !Current(actor) || !ue_wrap::broom::IsFurrow(actor)) return;
    void* duplicate = nullptr;
    if (prop_key_index::Resolve(request.record.key, &duplicate) != prop_key_index::Read::Miss) return;
    request.furrow.Set(actor);
    request.holdGeneration = hand_item::HoldGeneration(slot);
    request.world = W::Generation();
    request.expires = net::NowMs() + kWaitForBodyMs;
    host.pending = std::move(request);
    host.owes = false;
}

void OnResult(net::Session& session, uint32_t requestId, uint8_t accepted) {
    if (&session != g_session || !Guest() || !g_pledge.id || requestId != g_pledge.id ||
        g_pledge.world != W::Generation() || accepted > 1) return;
    ClientPledge paid = std::move(g_pledge);
    g_pledge = {};
    if (!accepted) return;
    void* held = hand_item::LocalHandActor();
    const bool exact = held && I::ReadHeldItemKey() == paid.key && R::ClassNameOf(held) == paid.cls &&
                       P::GetKeyString(held) == paid.key && P::GetPropNameString(held) == paid.name;
    const bool consumed = exact ? E::DestroyActor(held) : I::ConsumeStoredProp(paid.key, paid.cls, paid.name);
    if (consumed) player_inventory_sync::SendProfileNow(&session);
    UE_LOGI("[FURROW-BURIAL] CLIENT %s id=%u", consumed ? "consumed pledged item" : "pledged item no longer owned", requestId);
}

void Tick() {
    if (!g_session) return;
    if (!g_useWatch || !g_dropWatch || !g_spawnFn) Install(g_session);
    const auto now = net::NowMs();
    if (Guest() && g_pledge.id) {
        if (g_pledge.world != W::Generation()) g_pledge = {};
        else if (now >= g_pledge.retryAt) RetryPledge();
    }
    if (g_session->role() != net::Role::Host) return;
    if (now >= g_sweepAt) {
        g_sweepAt = now + kChunkSweepMs;
        g_assembler.Sweep(std::chrono::steady_clock::now(), std::chrono::seconds(5));
        ReapBuriedProps();
    }
    for (uint8_t slot = 1; slot < g_peers.size(); ++slot) TickPeer(slot);
}

void OnPeerLeft(int slot) {
    if (slot <= 0 || slot >= net::kMaxPeers) return;
    g_peers[slot] = {};
    g_assembler.ClearSlot(static_cast<uint8_t>(slot));
}

void OnDisconnect() {
    g_session = nullptr;
    g_peers = {};
    g_pledge = {};
    g_assembler.Clear();
}

}  // namespace coop::furrow_burial
