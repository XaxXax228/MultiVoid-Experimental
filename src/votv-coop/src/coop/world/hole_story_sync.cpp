#include "coop/world/hole_story_sync.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/capsule_overlap.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/engine/engine_pawn.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/keyed_objects.h"
#include "ue_wrap/world/world_singleton.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cwchar>
#include <vector>

namespace coop::hole_story_sync {
namespace {
namespace E = ue_wrap::engine;
namespace R = ue_wrap::reflection;
namespace W = ue_wrap::world_identity;
namespace SG = ue_wrap::script_gate;
using Clock = std::chrono::steady_clock;

UE_FACT_FN(kOverlap, "hole_story_sync", L"event_bottomHoleController_C",
           L"BndEvt__event_bottomHoleController_Box_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature",
           Declared);

constexpr int kOverlapTag = 0x484F4C45;
constexpr uint32_t kRoomOpen = 0x484F4C45, kRoomClosed = 0x484F4C43;
constexpr auto kRoomClass = L"holeBottom_C";
constexpr auto kRoomAsset = L"/Game/objects/holeBottom.holeBottom_C";
constexpr ue_wrap::FVector kRoomOrigin{-61825.f, -2750.f, -34210.f};
constexpr ue_wrap::FVector kGrateOrigin{-61825.f, -2750.f, 17290.f};
R::InstanceOffset boxField(L"Box"), capsuleField(L"CapsuleComponent"), roomField(L"room");

net::Session* session = nullptr;
uint32_t worldGeneration = 0, hostSequence = 0, clientSequence = 0;
std::array<uint32_t, net::kMaxPeers> sent{};
ue_wrap::FVector roomLocation{};
bool hostOpen = false, clientOpen = false;
ue_wrap::CachedObjRef ownedRoom, visitorController;
Clock::time_point nextPoll{};
Clock::time_point nextGrateCheck{};
struct GrateState {
    ue_wrap::CachedObjRef actor;
    bool hidden = false;
    bool collision = false;
};
std::vector<GrateState> grates;

void* Part(void* actor, R::InstanceOffset& field) {
    const auto offset = actor ? field.Of(actor) : -1;
    auto* part = offset >= 0 ? *reinterpret_cast<void**>(static_cast<uint8_t*>(actor) + offset) : nullptr;
    return part && R::IsLive(part) ? part : nullptr;
}

bool AtChamber(const ue_wrap::FVector& p) {
    return std::abs(p.X - kRoomOrigin.X) < 64.f && std::abs(p.Y - kRoomOrigin.Y) < 64.f &&
           std::abs(p.Z - kRoomOrigin.Z) < 64.f;
}

bool ReadFlag(void* actor, const wchar_t* name, bool& value) {
    int32_t byte = 0;
    uint8_t mask = 0;
    if (!R::FindBoolProperty(R::ClassOf(actor), name, byte, mask)) return false;
    value = (static_cast<const uint8_t*>(actor)[byte] & mask) != 0;
    return true;
}

void RestoreGrate() {
    for (auto& grate : grates) {
        if (void* actor = grate.actor.Get()) {
            E::SetActorHiddenInGame(actor, grate.hidden);
            E::SetActorEnableCollision(actor, grate.collision);
        }
    }
    grates.clear();
    nextGrateCheck = {};
}

void ClearMirror() {
    if (void* actor = ownedRoom.Get()) E::DestroyActor(actor);
    ownedRoom.Reset();
    RestoreGrate();
}

bool InGameplay() {
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay) return false;
    const auto generation = W::Generation();
    if (generation != worldGeneration) {
        worldGeneration = generation;
        sent.fill(0);
        hostSequence = clientSequence = 0;
        hostOpen = clientOpen = false;
        ownedRoom.Reset();
        visitorController.Reset();
        grates.clear();
        nextGrateCheck = {};
        nextPoll = {};
    }
    return true;
}

void TryGuestEntry(net::Session& host) {
    void* controller = ue_wrap::world_singleton::Find(kOverlap.Class());
    if (!controller || visitorController.Is(controller) || Part(controller, roomField)) return;
    void* box = Part(controller, boxField);
    if (!box) return;
    auto& registry = players::Registry::Get();
    for (uint8_t slot = 1; slot < players::kMaxPeers; ++slot) {
        if (!host.IsSlotWorldReady(slot) || registry.LifeOf(slot) != players::PuppetLife::Alive) continue;
        auto* player = registry.Puppet(slot);
        void* pawn = player && player->HasPose() ? player->GetActor() : nullptr;
        void* capsule = Part(pawn, capsuleField);
        if (!capsule || !E::PlayerTouchesBox(capsule, box).value_or(false)) continue;
        ue_wrap::ParamFrame call(ue_wrap::facts::ResolveOn(kOverlap, R::ClassOf(controller)).Fn());
        if (call.valid() && call.Set<void*>(L"OverlappedComponent", box) &&
            call.Set<void*>(L"OtherActor", pawn) && call.Set<void*>(L"OtherComp", capsule) &&
            ue_wrap::Call(controller, call)) {
            visitorController.Set(controller);
            UE_LOGI("hole_story: guest slot %u entered the host's trigger", slot);
        }
        return;
    }
}

void SampleHost(net::Session& host) {
    void* room = ue_wrap::world_singleton::Find(kRoomClass);
    if (!room) {
        TryGuestEntry(host);
        // The native spawn may precede the object index's add on the next batch.
        void* controller = ue_wrap::world_singleton::Find(kOverlap.Class());
        room = Part(controller, roomField);
    }
    ue_wrap::FVector location{};
    const bool open = room && E::TryGetActorLocation(room, location) && AtChamber(location);
    if (hostSequence && open == hostOpen) return;
    if (!++hostSequence) {
        hostSequence = 1;
        sent.fill(0);
    }
    hostOpen = open;
    roomLocation = location;
    UE_LOGI("hole_story: host chamber %s seq=%u", open ? "open" : "closed", hostSequence);
}

void Send(net::Session& host, int slot) {
    if (!hostSequence || !host.IsSlotWorldReady(slot) || sent[slot] == hostSequence) return;
    const net::EventCuePayload state{hostOpen ? kRoomOpen : kRoomClosed,
        roomLocation.X, roomLocation.Y, roomLocation.Z, hostSequence};
    if (host.TrySendReliableToSlot(slot, net::ReliableKind::EventCue, &state, sizeof(state)))
        sent[slot] = hostSequence;
}

void OpenGrate(void* intact, void* propClass) {
    if (!intact || !R::IsLive(intact) || R::ClassOf(intact) != propClass ||
        W::WorldOf(intact) != W::CurrentWorld() ||
        std::any_of(grates.begin(), grates.end(), [intact](const auto& g) { return g.actor.Is(intact); }))
        return;
    ue_wrap::FVector pos{};
    if (!E::TryGetActorLocation(intact, pos) || std::abs(pos.X-kGrateOrigin.X) > 2.f ||
        std::abs(pos.Y-kGrateOrigin.Y) > 2.f || std::abs(pos.Z-kGrateOrigin.Z) > 2.f ||
        !R::NameEquals(ue_wrap::prop::GetPropName(intact), L"holegrate") ||
        _wcsicmp(ue_wrap::prop::GetShownMeshName(intact).c_str(), L"holeGrate_whole") != 0) return;
    bool hidden = false, collision = false;
    if (!ReadFlag(intact, L"bHidden", hidden) || !ReadFlag(intact, L"bActorEnableCollision", collision)) return;
    if (!E::SetActorEnableCollision(intact, false)) return;
    if (!E::SetActorHiddenInGame(intact, true)) {
        E::SetActorEnableCollision(intact, collision);
        return;
    }
    auto& grate = grates.emplace_back();
    grate.actor.Set(intact);
    grate.hidden = hidden;
    grate.collision = collision;
    UE_LOGI("hole_story: guest opened the stock grate seq=%u", clientSequence);
}

void ApplyOpen() {
    void* room = ownedRoom.Get();
    if (!room) room = ue_wrap::world_singleton::Find(kRoomClass);
    if (!room) {
        auto* cls = ue_wrap::object_index::ClassByName(kRoomClass);
        if (!cls) cls = ue_wrap::asset_load::LoadObjectByPath(kRoomAsset);
        if (!(cls && R::NameEquals(R::NameOf(cls), kRoomClass))) return;
        room = E::SpawnActor(cls, roomLocation);
        if (!room) return;
        ownedRoom.Set(room);
        UE_LOGI("hole_story: guest spawned the native chamber seq=%u", clientSequence);
    }

    const auto now = Clock::now();
    if (now < nextGrateCheck) return;
    nextGrateCheck = now + std::chrono::seconds(1);
    auto* propClass = ue_wrap::object_index::ClassByName(L"prop_C");
    if (!propClass) return;
    std::erase_if(grates, [](const auto& g) { return !g.actor.Alive(); });
    OpenGrate(ue_wrap::keyed_objects::Resolve(L"holeGrate"), propClass);
    OpenGrate(ue_wrap::keyed_objects::Resolve(L"CV_tAEL3l-36l6Y0CQHjSw"), propClass);
    // A rejoin can temporarily carry both the placed and the keyed copy. The native
    // whole grate is WorldDynamic, with scaled half-extents (165,165,7.5).
    std::array<void*, 16> nearby{};
    const auto count = E::OverlapDynamicBox(room, propClass, kGrateOrigin, {168.f,168.f,12.f}, nearby);
    for (size_t i = 0; i < count; ++i) OpenGrate(nearby[i], propClass);
}
} // namespace

void Tick(net::Session* current) {
    session = current;
    static const bool armed = SG::WatchName(kOverlap, kOverlapTag, [](const SG::Call&) {
        return session && session->running() && session->role() == net::Role::Client ?
            SG::Verdict::Cancel : SG::Verdict::Run;
    }, nullptr);
    (void)armed;
    if (!session || !session->running() || !InGameplay()) return;
    const auto now = Clock::now();
    if (now < nextPoll) return;
    nextPoll = now + std::chrono::milliseconds(125);

    if (session->role() == net::Role::Host) {
        SampleHost(*session);
        for (int slot = 1; slot < net::kMaxPeers; ++slot) Send(*session, slot);
    } else if (session->role() == net::Role::Client && session->connected() && clientOpen) {
        ApplyOpen();
    }
}

bool OnCue(const net::EventCuePayload& payload) {
    if (payload.cueId != kRoomOpen && payload.cueId != kRoomClosed) return false;
    if (!session || session->role() != net::Role::Client || !session->connected() || !InGameplay() ||
        !payload.occurrence || payload.occurrence <= clientSequence) return true;
    const ue_wrap::FVector location{payload.x, payload.y, payload.z};
    const bool open = payload.cueId == kRoomOpen;
    if (open && !AtChamber(location)) return true;

    clientSequence = payload.occurrence;
    clientOpen = open;
    roomLocation = location;
    if (open) ApplyOpen();
    else ClearMirror();
    return true;
}

void OnJoin(int slot) {
    if (session && session->role() == net::Role::Host && slot > 0 && slot < net::kMaxPeers)
        sent[slot] = 0;
}

void Reset() {
    if (W::CurrentWorldKind() == W::WorldKind::Gameplay && W::Generation() == worldGeneration)
        ClearMirror();
    session = nullptr;
    worldGeneration = 0;
    sent.fill(0);
    hostSequence = clientSequence = 0;
    hostOpen = clientOpen = false;
    ownedRoom.Reset();
    visitorController.Reset();
    grates.clear();
    nextGrateCheck = {};
    nextPoll = {};
}
}
