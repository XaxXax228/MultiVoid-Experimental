#include "coop/interactables/camera_name_sync.h"

#include "coop/element/intent_authority.h"
#include "coop/interactables/camera_name_wire.h"
#include "coop/interactables/camera_toggle_intent.h"
#include "coop/interactables/interactable_sync.h"
#include "coop/net/intent_queue.h"
#include "coop/net/session.h"
#include "coop/player/roster_ledger.h"
#include "coop/session/net_pump.h"

#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/devices/security_camera.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"

#include <atomic>
#include <chrono>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace coop::camera_name_sync {
namespace {

namespace sc = ue_wrap::security_camera;
namespace sg = ue_wrap::script_gate;
namespace wire = coop::camera_name_wire;
using Clock = std::chrono::steady_clock;
using coop::element::IntentOutcome;

UE_FACT_FN(kCameraNameCommit, "camera_name_sync", L"uicomp_camSlot_C",
           L"BndEvt__umg_camSlot_EditableTextBox_342_K2Node_ComponentBoundEvent_2_OnEditableTextBoxCommittedEvent__DelegateSignature",
           Declared);
constexpr int kCommitTag = 0x43414d4e;  // CAMN
constexpr net::IntentBudget kRequestBudget{4.0f, 4.0f};
constexpr size_t kRequestsPerSlot = 8;
constexpr size_t kPendingStates = 1024;
constexpr auto kApplyWindow = std::chrono::seconds(15);
constexpr auto kRequestWindow = std::chrono::seconds(4);
constexpr auto kSeedWindow = std::chrono::seconds(5);

struct Request {
    wire::Name row;
    Clock::time_point expires;
    uint32_t world;
};

struct Slot {
    net::IntentQueue<Request> requests;
    uint32_t seedWorld = 0;
    uint64_t seedPass = 0;
    Clock::time_point seedDeadline;
};

struct Parked {
    std::wstring text;
    Clock::time_point expires;
};

struct Published {
    ue_wrap::CachedObjRef camera;
    std::wstring name;
};

struct Edit {
    void* slot = nullptr;
    ue_wrap::CachedObjRef camera;
    std::wstring previous;
};

std::atomic<net::Session*> g_session{nullptr};
roster_ledger::PerSlotState<Slot> g_slots;
std::unordered_map<std::wstring, Parked> g_pending;
std::unordered_map<std::wstring, Published> g_hostNames;
uint64_t g_publishedPass = 0;
uint32_t g_world = 0;
Edit g_edit;
Clock::time_point g_nextPending;
bool g_watchAsked = false;
bool g_watchReady = false;

uint32_t SyncWorld() {
    const uint32_t current = ue_wrap::world_identity::Generation();
    if (g_world != current) {
        g_world = current;
        g_pending.clear();
        g_hostNames.clear();
        g_publishedPass = 0;
    }
    return current;
}

bool SendState(net::Session& session, const std::wstring& key, const std::wstring& name, int slot = -1) {
    wire::Packet packet;
    if (!wire::Encode(key, name, wire::Kind::State, packet)) return false;
    if (slot < 0)
        return session.SendReliable(net::ReliableKind::CameraNameState, packet.bytes.data(), packet.size);
    return session.SendReliableToSlot(slot, net::ReliableKind::CameraNameState, packet.bytes.data(), packet.size);
}

bool ReadHostName(void* cam, std::wstring& name) {
    if (!sc::ReadName(cam, name)) return false;
    if (wire::ValidText(name, wire::Kind::State)) return true;
    std::wstring repaired = wire::NormalizeState(name);
    if (sc::WriteName(cam, repaired)) sc::RefreshNameSlots(cam, name, repaired);
    // A failed engine write can retry on the next index pass. The peer can still receive
    // a valid authoritative reply now, including when its optimistic edit was refused.
    name = std::move(repaired);
    return true;
}

bool Publish(net::Session& session, void* cam, const std::wstring& key, const std::wstring& name) {
    if (!session.AnyWorldReadyPeer() || !SendState(session, key, name)) return false;
    Published& row = g_hostNames[key];
    row.camera.Set(cam);
    row.name = name;
    return true;
}

void ObserveName(net::Session& session, void* cam, const std::wstring& key) {
    std::wstring name;
    if (key.empty() || !ReadHostName(cam, name)) return;
    const auto it = g_hostNames.find(key);
    if (it != g_hostNames.end() && it->second.camera.Is(cam)) {
        if (it->second.name == name) return;
        sc::RefreshNameSlots(cam, it->second.name, name);
    }
    Publish(session, cam, key, name);
}

void PublishIndexChanges(net::Session& session, uint64_t pass) {
    if (pass == g_publishedPass || !session.AnyWorldReadyPeer()) return;
    g_publishedPass = pass;
    std::erase_if(g_hostNames, [](const auto& row) { return !row.second.camera.Alive(); });
    // SaveInit can choose a different local CAM_ number when two cameras are born in a
    // different order. Use the existing sliced camera index and send only the host's new
    // or changed names, including a replacement that kept the old portable key.
    std::vector<std::pair<std::wstring, void*>> cameras;
    interactable_sync::CameraRows(cameras);
    for (const auto& [key, cam] : cameras) ObserveName(session, cam, key);
}

void Seed(net::Session& session, int slot) {
    std::vector<std::pair<std::wstring, void*>> cameras;
    interactable_sync::CameraRows(cameras);
    for (const auto& [key, cam] : cameras) {
        std::wstring name;
        if (ReadHostName(cam, name)) SendState(session, key, name, slot);
    }
}

sg::Verdict OnCommitPre(const sg::Call& call) {
    g_edit = {};
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running()) return sg::Verdict::Run;
    void* cam = sc::SlotCamera(call.object);
    if (!cam) return sg::Verdict::Run;  // the game's drone-row refusal or an empty row
    if (s->role() == net::Role::Client && !net_pump::IsInAnnouncedWorld(cam))
        return sg::Verdict::Run;
    if (sc::ReadName(cam, g_edit.previous)) {
        g_edit.slot = call.object;
        g_edit.camera.Set(cam);
    }
    return sg::Verdict::Run;
}

void OnCommitPost(const sg::Call& call) {
    // The native handler has committed and truncated the draft. Reading its result keeps the
    // game's input path and avoids shipping per-keystroke widget text.
    if (g_edit.slot != call.object) return;
    Edit edit = std::exchange(g_edit, {});
    void* cam = edit.camera.Get();
    auto* s = g_session.load(std::memory_order_acquire);
    if (!cam || !s || !s->running()) return;
    std::wstring changed;
    if (!sc::ReadName(cam, changed) || changed == edit.previous) return;
    const std::wstring key = interactable_sync::CameraKey(cam);
    std::wstring name = wire::NormalizeEdit(changed);
    if (s->role() == net::Role::Host) {
        name = wire::NormalizeState(name);
        if (name != changed) {
            if (!sc::WriteName(cam, name)) return;
            sc::WriteSlotName(call.object, name);
        }
        sc::RefreshNameSlots(cam, edit.previous, name);
        if (Publish(*s, cam, key, name))
            UE_LOGI("camera_name_sync: host commit key=%ls units=%zu", key.c_str(), name.size());
        return;
    }
    // The guest keeps the game's local preview so several rapid commits are compared in order.
    // Only the host's reply establishes the shared value.
    wire::Packet packet;
    const bool sent = wire::Encode(key, name, wire::Kind::Intent, packet) &&
        s->SendReliable(net::ReliableKind::CameraNameIntent, packet.bytes.data(), packet.size);
    if (!sent && sc::WriteName(cam, edit.previous)) sc::WriteSlotName(call.object, edit.previous);
    else if (sent && name != changed && sc::WriteName(cam, name)) sc::WriteSlotName(call.object, name);
    if (sent) UE_LOGI("camera_name_sync: guest commit key=%ls units=%zu", key.c_str(), name.size());
}

net::Served Execute(net::Session& session, const Request& request, uint8_t slot, uint32_t world) {
    if (request.world != world || !session.IsSlotWorldReady(slot)) return net::Served::Done;
    const auto& [key, text] = request.row;
    void* cam = interactable_sync::ResolveCamera(key);
    const bool expired = Clock::now() >= request.expires;
    if (!cam) return expired ? net::Served::Done : net::Served::Wait;
    const IntentOutcome reach = camera_toggle_intent::JudgeScreenReach(session, slot);
    if (reach == IntentOutcome::NoBody && !expired) return net::Served::Wait;
    std::wstring current;
    bool active = false;
    if (!ReadHostName(cam, current)) return net::Served::Done;
    if (reach != IntentOutcome::Ok || !sc::ReadActive(cam, active) || !active ||
        (current != text && !sc::WriteName(cam, text))) {
        SendState(session, key, current, slot);
        return net::Served::Done;
    }
    sc::RefreshNameSlots(cam, current, text);
    const bool published = Publish(session, cam, key, text);
    UE_LOGI("camera_name_sync: accepted slot=%u key=%ls units=%zu published=%d",
            static_cast<unsigned>(slot), key.c_str(), text.size(), published ? 1 : 0);
    return net::Served::Done;
}

bool Apply(const std::wstring& key, const std::wstring& name) {
    void* cam = interactable_sync::ResolveCamera(key);
    if (!cam || !net_pump::IsInAnnouncedWorld(cam)) return false;
    std::wstring current;
    if (!sc::ReadName(cam, current) || (current != name && !sc::WriteName(cam, name))) return false;
    sc::RefreshNameSlots(cam, current, name);
    return true;
}

}  // namespace

void Install(net::Session* session) {
    g_session.store(session, std::memory_order_release);
    if (g_watchAsked) return;
    g_watchAsked = true;
    if (!sg::WatchName(kCameraNameCommit, kCommitTag, &OnCommitPre, &OnCommitPost))
        UE_LOGE("camera_name_sync: camera-list commit watch failed to register");
}

void Tick(net::Session& session) {
    const uint32_t world = SyncWorld();
    if (!g_watchReady && sg::NameWatchLive(kCameraNameCommit, kCommitTag)) {
        g_watchReady = true;
        UE_LOGI("camera_name_sync: camera-list commit watch live");
    }
    if (session.role() == net::Role::Host) {
        const uint64_t pass = interactable_sync::CameraIndexPasses();
        PublishIndexChanges(session, pass);
        for (uint8_t slot = 1; slot < net::kMaxPeers; ++slot) {
            Slot& state = g_slots[slot];
            state.requests.Serve(kRequestBudget, [] {
                return static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
            }, [&](const Request& request) { return Execute(session, request, slot, world); });
            if (!state.seedWorld || !session.IsSlotWorldReady(slot)) continue;
            if (state.seedWorld != world) { state.seedWorld = 0; continue; }
            if (state.seedPass == pass && Clock::now() < state.seedDeadline) continue;
            state.seedWorld = 0;
            Seed(session, slot);
        }
        return;
    }
    if (g_pending.empty() || !net_pump::IsWorldSettled()) return;
    const auto now = Clock::now();
    if (now < g_nextPending) return;
    g_nextPending = now + std::chrono::milliseconds(100);
    for (auto it = g_pending.begin(); it != g_pending.end();) {
        if (Apply(it->first, it->second.text) || now >= it->second.expires) it = g_pending.erase(it);
        else ++it;
    }
}

void OnIntent(net::Session& session, const void* bytes, size_t size, uint8_t senderSlot) {
    if (session.role() != net::Role::Host || senderSlot == 0 || senderSlot >= net::kMaxPeers ||
        !session.IsSlotWorldReady(senderSlot)) return;
    wire::Name row;
    if (!wire::Decode(bytes, size, wire::Kind::Intent, row)) return;
    Request request{std::move(row), Clock::now() + kRequestWindow, SyncWorld()};
    if (g_slots[senderSlot].requests.Push(std::move(request), kRequestsPerSlot)) return;
    // The requester still gets the authoritative name if its commit queue is full.
    std::wstring current;
    if (ReadHostName(interactable_sync::ResolveCamera(request.row.key), current))
        SendState(session, request.row.key, current, senderSlot);
}

void OnState(net::Session& session, const void* bytes, size_t size, uint8_t senderSlot) {
    if (session.role() != net::Role::Client || senderSlot != 0 || !net_pump::IsWorldSettled()) return;
    wire::Name row;
    if (!wire::Decode(bytes, size, wire::Kind::State, row)) return;
    SyncWorld();
    if (Apply(row.key, row.text)) {
        g_pending.erase(row.key);
    } else if (g_pending.size() < kPendingStates || g_pending.contains(row.key)) {
        g_pending.insert_or_assign(std::move(row.key), Parked{std::move(row.text), Clock::now() + kApplyWindow});
    }
}

void OnCursedTick(void* cam) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || s->role() != net::Role::Host || !s->AnyWorldReadyPeer()) return;
    SyncWorld();
    ObserveName(*s, cam, interactable_sync::CameraKey(cam));
}

void QueueConnectBroadcastForSlot(int slot) {
    if (slot <= 0 || slot >= net::kMaxPeers) return;
    Slot& state = g_slots[slot];
    state.seedWorld = SyncWorld();
    state.seedPass = interactable_sync::CameraIndexPasses();
    state.seedDeadline = Clock::now() + kSeedWindow;
}

void OnDisconnect() {
    g_edit = {};
    g_pending.clear();
    g_hostNames.clear();
    g_publishedPass = 0;
    g_nextPending = {};
}

}  // namespace coop::camera_name_sync
