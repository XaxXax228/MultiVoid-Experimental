#include "coop/interactables/cloaking_panel_sync.h"

#include "coop/element/intent_authority.h"
#include "coop/net/blob_chunks.h"
#include "coop/net/intent_queue.h"
#include "coop/net/net_clock.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "coop/net/wire_key_util.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/props/photo_print_wire.h"
#include "coop/props/prop_key_index.h"
#include "coop/session/net_pump.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/component_calls.h"
#include "ue_wrap/core/gc_pin.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/devices/appliance.h"
#include "ue_wrap/devices/drawing_canvas.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace coop::cloaking_panel_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace SG = ue_wrap::script_gate;
namespace W = ue_wrap::world_identity;
namespace Canvas = ue_wrap::drawing_canvas;
namespace Page = photo_print_wire;
using Bytes = std::vector<uint8_t>;
using Image = std::shared_ptr<const Bytes>;

UE_FACT_FN(kPanelUse, "cloaking_panel_sync", L"prop_skypiece_C", L"actionOptionIndex", Declared);

constexpr int kUseTag = 0x534B5055;
constexpr uint8_t kUse = 4;
constexpr uint8_t kSupported = 0x53;
constexpr uint8_t kPresent = 1;
constexpr int32_t kImageSide = 512;
constexpr size_t kImageLimit = kImageSide * kImageSide * 4 + 65536;
constexpr size_t kHeaderSize = sizeof(uint32_t) + sizeof(uint8_t);
constexpr size_t kMaxPanels = 16;
constexpr size_t kMaxRequests = 4;
constexpr int kPagesPerTick = 10;
constexpr uint64_t kReadDelayMs = 130;
constexpr uint64_t kRenderedCopyDelayMs = 70;
constexpr uint64_t kReachWaitMs = 2400;
constexpr uint64_t kFrameTimeoutMs = 30000;
constexpr float kUseReachUU = 400.f;
constexpr net::IntentBudget kBudget{3.f, 2.f};

struct Intent {
    net::CloakingPanelIntentPayload payload{};
    uint64_t expires = 0;
};
struct Outbound {
    std::wstring key;
    ue_wrap::CachedObjRef actor;
    Image image;
    uint64_t hash = 0;
    size_t offset = 0;
    uint32_t seq = 0;
};
struct Peer {
    net::IntentQueue<Intent> intents;
    std::deque<Outbound> outgoing;
    uint32_t lastIntent = 0;
    bool capabilityOwed = false;
    bool capable = false;
};
struct Capture {
    ue_wrap::CachedObjRef actor;
    Image quiet;
    std::bitset<net::kMaxPeers> livePeers;
    uint64_t readAt = 0;
    uint32_t revision = 0;
};
struct Readback {
    std::wstring key;
    uint64_t encodeAt = 0;
    uint32_t revision = 0;
};
struct Mirror {
    Bytes pending;
    uint64_t expires = 0;
    uint32_t revision = 0;
    bool present = false;
};

net::Session* g_session = nullptr;
std::map<std::wstring, Capture> g_host;
std::map<std::wstring, Mirror> g_client;
std::array<Peer, net::kMaxPeers> g_peers;
std::deque<net::CloakingPanelIntentPayload> g_localUses;
Page::Receiver g_input;
ue_wrap::GcPin g_readback;
Readback g_read;
uint64_t g_lastPage = 0, g_nextRead = 0, g_nextApply = 0;
uint32_t g_world = 0, g_outSeq = 0, g_revision = 0, g_localSeq = 0;
bool g_supported = false, g_ack = false, g_watch = false;
R::ParamOffset g_action{L"action"}, g_player{L"player"};

uint32_t Advance(uint32_t& seq) {
    if (!++seq) ++seq;
    return seq;
}

bool Newer(uint32_t seq, uint32_t prior) {
    return seq && (!prior || static_cast<int32_t>(seq - prior) > 0);
}

bool Host() { return g_session && g_session->role() == net::Role::Host; }

void ClearWireState() {
    g_client.clear();
    g_peers = {};
    g_localUses.clear();
    g_input = {};
    g_readback.Release();
    g_read = {};
    g_lastPage = g_nextRead = g_nextApply = 0;
    g_supported = g_ack = false;
}

void ClearWorldState() {
    g_host.clear();
    ClearWireState();
}

void CheckWorld() {
    (void)W::CurrentWorld();
    const auto world = W::Generation();
    if (g_world == world) return;
    ClearWorldState();
    g_world = world;
}

bool GoodKey(const std::wstring& key) {
    return !key.empty() && key != L"None" && key.size() <= sizeof(net::WireKey{}.data) &&
           std::all_of(key.begin(), key.end(), [](wchar_t c) { return c <= 127 && Page::KeyChar(uint8_t(c)); });
}

bool IsPanel(void* actor) {
    if (!actor || !R::IsLive(actor)) return false;
    void* world = W::CurrentWorld();
    return world && W::WorldOf(actor) == world &&
           R::NameEquals(R::NameOf(R::ClassOf(actor)), L"prop_skypiece_C");
}

void* Find(const std::wstring& key) {
    void* actor = prop_key_index::Find(key);
    return IsPanel(actor) && ue_wrap::prop::GetKeyString(actor) == key &&
           prop_key_index::AnotherHolder(key, actor) == prop_key_index::Read::Miss ? actor : nullptr;
}

void* Object(void* actor, R::InstanceOffset& field) {
    const auto offset = field.Of(actor);
    if (offset < 0) return nullptr;
    void* value = nullptr;
    std::memcpy(&value, static_cast<const uint8_t*>(actor) + offset, sizeof(value));
    return value && R::IsLive(value) ? value : nullptr;
}

struct Panel {
    void* current = nullptr;
    void* previous = nullptr;
    void* screen = nullptr;
    void* light = nullptr;
    void* effect = nullptr;
    void* audio = nullptr;

    explicit Panel(void* actor) {
        static R::InstanceOffset rtB{L"rt_b"}, rtA{L"rt_a"}, midScreen{L"dynmat_screen"}, midLight{L"dynmat_light"},
            timeline{L"eff"}, sound{L"Audio"};
        current = Object(actor, rtB);
        previous = Object(actor, rtA);
        screen = Object(actor, midScreen);
        light = Object(actor, midLight);
        effect = Object(actor, timeline);
        audio = Object(actor, sound);
    }

    bool Ready() const { return current && previous && screen && light && effect && audio; }
};

bool IsUse(const SG::Call& call) {
    const auto offset = g_action.Of(call.function);
    return call.locals && offset >= 0 && call.locals[offset] == kUse && IsPanel(call.object);
}

SG::Verdict OnUse(const SG::Call& call) {
    if (!g_session || !g_session->running() || Host() || !g_supported || !IsUse(call) ||
        !net_pump::IsInAnnouncedWorld(call.object)) return SG::Verdict::Run;
    CheckWorld();
    if (!g_supported) return SG::Verdict::Run;

    const auto offset = g_player.Of(call.function);
    void* player = nullptr;
    if (offset >= 0) std::memcpy(&player, call.locals + offset, sizeof(player));
    if (!players::Registry::Get().IsLocal(player)) return SG::Verdict::Run;

    const auto key = ue_wrap::prop::GetKeyString(call.object);
    if (GoodKey(key) && g_localUses.size() < kMaxRequests) {
        net::CloakingPanelIntentPayload packet{};
        net::WireKeyFromString(key, packet.key);
        packet.seq = Advance(g_localSeq);
        g_localUses.push_back(packet);
    }
    return SG::Verdict::Cancel;
}

void OnUsed(const SG::Call& call) {
    if (!Host() || !g_session->running() || !IsUse(call) || !Panel(call.object).Ready()) return;
    CheckWorld();
    const auto key = ue_wrap::prop::GetKeyString(call.object);
    if (!GoodKey(key)) return;
    auto it = g_host.find(key);
    if (it == g_host.end() && g_host.size() >= kMaxPanels) {
        const auto gone = std::find_if(g_host.begin(), g_host.end(), [](const auto& entry) {
            return !entry.second.actor.Get();
        });
        if (gone == g_host.end()) return;
        g_host.erase(gone);
    }
    auto& capture = g_host[key];
    if (capture.actor.Get() != call.object) capture = {};
    capture.actor.Set(call.object);
    capture.revision = Advance(g_revision);
    capture.readAt = net::NowMs() + kReadDelayMs;
    for (int slot = 1; slot < net::kMaxPeers; ++slot)
        capture.livePeers.set(slot, g_peers[slot].capable && g_session->IsSlotWorldReady(slot));
}

net::Served RunIntent(uint8_t slot, const Intent& intent, uint64_t now) {
    if (now >= intent.expires || !g_session->IsSlotWorldReady(slot)) return net::Served::Done;
    auto& roster = players::Registry::Get();
    if (roster.LifeOf(slot) != players::PuppetLife::Alive) return net::Served::Done;
    const auto key = net::StringFromWireKey(intent.payload.key);
    void* actor = Find(key);
    if (!actor || !Panel(actor).Ready()) return net::Served::Done;
    const auto subject = element::IntentTarget::ForClientIntent(*g_session, slot,
                                                                kUseReachUU).Authorize(actor);
    if (subject.outcome == element::IntentOutcome::NoBody) return net::Served::Wait;
    if (!subject) return net::Served::Done;

    auto* player = roster.Puppet(slot);
    if (player && player->valid() && ue_wrap::appliance::CallAction(actor, player->GetActor(), kUse))
        UE_LOGI("cloaking_panel: host ran Use '%ls' for slot %d seq=%u", key.c_str(), slot, intent.payload.seq);
    return net::Served::Done;
}

void* ReadbackTarget(void* owner) {
    if (g_readback.Held()) return g_readback.Raw();
    void* library = R::FindClassDefaultObject(L"KismetRenderingLibrary");
    if (!library) return nullptr;
    ue_wrap::ParamFrame create(R::FindDispatchFunctionCached(R::ClassOf(library), L"CreateRenderTarget2D"));
    const std::array<float, 4> clear{0.f, 0.f, 0.f, 1.f};
    // Same sRGB RGBA8 format the stock panel's init uses for rt_a and rt_b.
    if (!create.valid() || !create.Set(L"WorldContextObject", owner) || !create.Set(L"Width", kImageSide) ||
        !create.Set(L"Height", kImageSide) || !create.Set(L"Format", uint8_t{3}) ||
        !create.Set(L"ClearColor", clear) || !ue_wrap::Call(library, create)) return nullptr;
    return g_readback.Pin(create.Get<void*>(L"ReturnValue")) ? g_readback.Raw() : nullptr;
}

Image Pack(uint32_t revision, uint8_t flags, const Bytes& png) {
    auto packet = std::make_shared<Bytes>(kHeaderSize);
    std::memcpy(packet->data(), &revision, sizeof(revision));
    (*packet)[sizeof(revision)] = flags;
    packet->insert(packet->end(), png.begin(), png.end());
    return packet;
}

void Queue(int slot, const std::wstring& key, const Capture& capture, const Image& data) {
    auto& pending = g_peers[slot].outgoing;
    auto it = std::find_if(pending.begin(), pending.end(), [&](const Outbound& p) {
        return !p.offset && p.key == key;
    });
    Outbound packet{key, capture.actor, data, blob_chunks::Fnv64(*data)};
    if (it != pending.end()) *it = std::move(packet);
    else if (pending.size() < kMaxPanels) pending.push_back(std::move(packet));
}

void PublishReadback(uint64_t now) {
    auto pending = std::exchange(g_read, {});
    const auto found = g_host.find(pending.key);
    if (found == g_host.end() || !found->second.actor.Get() || found->second.revision != pending.revision) return;
    auto& capture = found->second;
    Bytes png;
    if (!Canvas::ReadRenderTargetPng(g_readback.Raw(), png) || png.size() > kImageLimit) {
        UE_LOGW("cloaking_panel: could not read bounded frame '%ls' revision=%u", pending.key.c_str(), capture.revision);
        return;
    }
    capture.quiet = Pack(capture.revision, 0, png);
    Image animate;
    for (int slot = 1; slot < net::kMaxPeers; ++slot) {
        if (!g_peers[slot].capable || !g_session->IsSlotWorldReady(slot)) continue;
        const bool show = capture.livePeers.test(slot);
        if (show && !animate) animate = Pack(capture.revision, kPresent, png);
        Queue(slot, pending.key, capture, show ? animate : capture.quiet);
    }
    UE_LOGI("cloaking_panel: captured '%ls' revision=%u bytes=%zu work_ms=%llu", pending.key.c_str(), capture.revision,
            png.size(), static_cast<unsigned long long>(net::NowMs() - now));
}

void CapturePending(uint64_t now) {
    if (g_read.encodeAt) {
        if (now >= g_read.encodeAt) PublishReadback(now);
        return;
    }
    if (now < g_nextRead) return;
    for (auto& [key, capture] : g_host) {
        if (!capture.readAt || now < capture.readAt) continue;
        capture.readAt = 0;
        void* actor = capture.actor.Get();
        if (!actor) continue;
        g_nextRead = now + kReadDelayMs;
        const auto source = Panel(actor).current;
        void* target = ReadbackTarget(actor);
        if (Canvas::CopyRenderTarget(actor, target, source)) {
            // Let the render thread finish the blit before asking the native PNG exporter to read it.
            g_read = {key, now + kRenderedCopyDelayMs, capture.revision};
        } else {
            UE_LOGW("cloaking_panel: could not stage bounded frame '%ls' revision=%u", key.c_str(), capture.revision);
        }
        return;
    }
}
void Drive(int slot, Peer& peer) {
    for (int budget = 0; budget < kPagesPerTick && !peer.outgoing.empty(); ++budget) {
        auto& next = peer.outgoing.front();
        if (!next.actor.Get()) {
            peer.outgoing.pop_front();
            continue;
        }
        if (!next.seq) next.seq = Advance(g_outSeq);
        net::BlobChunkPayload frame{};
        const auto n = Page::Make(frame, next.seq, next.key, *next.image, next.hash, next.offset);
        if (!n) {
            peer.outgoing.pop_front();
            continue;
        }
        if (!g_session->TrySendReliableToSlot(slot, net::ReliableKind::CloakingPanelImage, &frame, sizeof(frame))) return;
        next.offset += n;
        if (next.offset == next.image->size()) peer.outgoing.pop_front();
    }
}

void ApplyPending(uint64_t now) {
    if (now < g_nextApply || !net_pump::HasAnnouncedWorldReady()) return;
    for (auto& [key, image] : g_client) {
        if (image.pending.empty()) continue;
        if (now >= image.expires) {
            image.pending.clear();
            continue;
        }
        void* actor = Find(key);
        if (!actor) continue;
        const Panel panel(actor);
        if (!panel.Ready()) continue;

        g_nextApply = now + kReadDelayMs;
        const bool present = image.present && Canvas::CopyRenderTarget(actor, panel.previous, panel.current);
        if (!Canvas::WriteRenderTargetPng(actor, panel.current, image.pending, kImageSide, kImageSide)) return;
        image.pending.clear();
        // Keep the stock transition from the previous displayed image, but never start it for a seed.
        const float alpha = present ? 0.f : 1.f;
        ue_wrap::engine::SetScalarParameterValue(panel.screen, L"alpha", alpha);
        ue_wrap::engine::SetScalarParameterValue(panel.light, L"alpha", alpha);
        ue_wrap::component_calls::CallParamlessNamed(panel.effect, present ? L"PlayFromStart" : L"Stop");
        if (present) ue_wrap::engine::PlayAudioComponent(panel.audio);
        UE_LOGI("cloaking_panel: applied '%ls' revision=%u live=%u", key.c_str(), image.revision, present ? 1u : 0u);
        return;
    }
}

}  // namespace

void Install(net::Session* session) {
    if (session && session->role() != net::Role::Host) g_host.clear();
    g_session = session;
    if (!g_watch) g_watch = SG::WatchName(kPanelUse, kUseTag, &OnUse, &OnUsed);
}

void Tick() {
    if (!g_session || !g_session->running()) return;
    CheckWorld();
    const auto now = net::NowMs();
    if (!Host()) {
        if (g_ack && net_pump::HasAnnouncedWorldReady()) {
            const net::CloakingPanelIntentPayload hello{};
            g_ack = !g_session->TrySendReliableToSlot(0, net::ReliableKind::CloakingPanelIntent, &hello, sizeof(hello));
        }
        if (!g_ack && !g_localUses.empty()) {
            const auto& use = g_localUses.front();
            if (g_session->TrySendReliableToSlot(0, net::ReliableKind::CloakingPanelIntent, &use, sizeof(use)))
                g_localUses.pop_front();
        }
        if (g_input.seq && now - g_lastPage > kFrameTimeoutMs) g_input = {};
        ApplyPending(now);
        return;
    }
    for (int slot = 1; slot < net::kMaxPeers; ++slot) {
        if (!g_session->IsSlotWorldReady(slot)) continue;
        auto& peer = g_peers[slot];
        if (peer.capabilityOwed)
            peer.capabilityOwed = !g_session->TrySendReliableToSlot(slot, net::ReliableKind::CloakingPanelImage,
                                                                  &kSupported, sizeof(kSupported));
        if (peer.capable) {
            peer.intents.Serve(kBudget, [&] { return now; }, [&](const Intent& use) { return RunIntent(static_cast<uint8_t>(slot), use, now); });
            Drive(slot, peer);
        }
    }
    CapturePending(now);
}

void OnIntent(const void* payload, size_t size, int sender) {
    if (!Host() || sender <= 0 || sender >= net::kMaxPeers || !g_session->IsSlotWorldReady(sender) ||
        size != sizeof(net::CloakingPanelIntentPayload)) return;
    CheckWorld();
    net::CloakingPanelIntentPayload request{};
    std::memcpy(&request, payload, sizeof(request));
    auto& peer = g_peers[sender];
    if (!request.seq && !request.key.len) {
        if (peer.capable) return;
        peer.capable = true;
        peer.capabilityOwed = false;
        UE_LOGI("cloaking_panel: capability acknowledged by slot %d", sender);
        for (const auto& [key, capture] : g_host)
            if (capture.quiet && capture.actor.Get()) Queue(sender, key, capture, capture.quiet);
        return;
    }
    if (!peer.capable || !Newer(request.seq, peer.lastIntent) || request.key.len > sizeof(request.key.data) ||
        !GoodKey(net::StringFromWireKey(request.key))) return;
    if (peer.intents.Push(Intent{request, net::NowMs() + kReachWaitMs}, kMaxRequests)) peer.lastIntent = request.seq;
}

void OnImage(const void* payload, size_t size, int sender) {
    if (!g_session || Host() || sender != 0) return;
    CheckWorld();
    if (size == sizeof(kSupported) && *static_cast<const uint8_t*>(payload) == kSupported) {
        g_supported = g_ack = true;
        return;
    }
    if (!g_supported || size != sizeof(net::BlobChunkPayload)) return;
    net::BlobChunkPayload frame{};
    std::memcpy(&frame, payload, sizeof(frame));
    Page::Part part;
    if (!Page::Parse(frame, part) || !GoodKey(part.key) ||
        part.size <= kHeaderSize || part.size > kHeaderSize + kImageLimit) return;
    const auto now = net::NowMs();
    g_lastPage = now;
    if (!g_input.Feed(part, frame.blobSeq)) return;
    auto data = std::move(g_input.image);
    g_input = {};
    if (blob_chunks::Fnv64(data) != part.hash || data[sizeof(uint32_t)] > kPresent) return;
    uint32_t revision = 0;
    std::memcpy(&revision, data.data(), sizeof(revision));
    if (!g_client.contains(part.key) && g_client.size() >= kMaxPanels) return;
    auto& image = g_client[part.key];
    if (!Newer(revision, image.revision)) return;
    image.revision = revision;
    image.present = data[sizeof(revision)] == kPresent;
    image.expires = now + kFrameTimeoutMs;
    image.pending.assign(data.begin() + kHeaderSize, data.end());
}

void Reseed(int slot) {
    if (!Host() || slot <= 0 || slot >= net::kMaxPeers) return;
    CheckWorld();
    // The same connection can re-announce a new local world. It needs a quiet seed again.
    ResetSlot(slot);
    g_peers[slot].capabilityOwed = true;
}

void ResetSlot(int slot) {
    if (slot < 0 || slot >= net::kMaxPeers) return;
    g_peers[slot] = {};
    for (auto& [key, capture] : g_host) capture.livePeers.reset(slot);
}

void Reset(bool hostWorldContinues) {
    (void)W::CurrentWorld();
    if (hostWorldContinues && Host() && g_world == W::Generation() &&
        W::CurrentWorldKind() == W::WorldKind::Gameplay) {
        // Losing the last guest tears down the connection, but the host still displays these captures.
        std::erase_if(g_host, [](const auto& entry) { return !entry.second.actor.Get(); });
        const auto staged = g_host.find(g_read.key);
        if (g_read.encodeAt && staged != g_host.end() && staged->second.revision == g_read.revision)
            staged->second.readAt = net::NowMs();
        for (auto& [key, capture] : g_host) capture.livePeers.reset();
        ClearWireState();
        if (!g_host.empty()) UE_LOGI("cloaking_panel: retained %zu same-world panel state(s)", g_host.size());
    } else {
        ClearWorldState();
    }
    g_session = nullptr;
}

}  // namespace coop::cloaking_panel_sync
