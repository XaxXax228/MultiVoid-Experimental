#include "coop/interactables/drawing_sync.h"

#include "coop/element/intent_authority.h"
#include "coop/interactables/device_occupancy.h"
#include "coop/net/blob_chunks.h"
#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/props/photo_print_wire.h"
#include "coop/props/prop_key_index.h"
#include "coop/props/prop_element_tracker.h"
#include "coop/props/prop_save_data.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/ufunction_hook.h"
#include "ue_wrap/devices/drawing_canvas.h"
#include "ue_wrap/desk/device_screen.h"
#include "ue_wrap/devices/window_canvas.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace coop::drawing_sync {
namespace {
namespace Canvas = ue_wrap::drawing_canvas;
namespace Page = photo_print_wire;
namespace UH = ue_wrap::ufunction_hook;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<uint8_t>;
using Image = std::shared_ptr<const Bytes>;

UE_FACT_FN(kEndDraw, "drawing_sync", L"KismetRenderingLibrary", L"EndDrawCanvasToRenderTarget", Declared);

constexpr size_t kMaxCanvases = 128;
constexpr auto kCaptureDelay = std::chrono::milliseconds(130);
constexpr auto kReplyTime = std::chrono::seconds(15);
constexpr auto kInputTimeout = std::chrono::seconds(15);

struct CanvasState {
    uint32_t revision = 0;
    Image canonical;
    ue_wrap::CachedObjRef applied;
    Image localEdit;
    Image submitted;
    Clock::time_point replyBy{}, retryApply{};
};
struct Dirty {
    ue_wrap::CachedObjRef prop;
    Clock::time_point after;
    bool seed = false;
};
struct Packet {
    std::wstring key;
    Image image;  // 4-byte base/host revision followed by PNG bytes
    uint64_t hash = 0;
    size_t off = 0;
    uint32_t id = 0;
};
struct PendingImage {
    std::wstring key;
    Bytes image;
    Clock::time_point until;
};
struct Peer {
    Page::Receiver input;
    Clock::time_point received{};
    std::deque<PendingImage> edits;
    std::deque<Packet> outgoing;
};

std::array<Peer, net::kMaxPeers> g_peers;
std::map<std::wstring, CanvasState> g_canvases;
std::map<std::wstring, Dirty> g_dirty;
net::Session* g_session = nullptr;
uint32_t g_world = 0;
uint32_t g_packetId = 0;
uint64_t g_nextInstall = 0;
bool g_hook = false;

bool IsHost() { return g_session && g_session->role() == net::Role::Host; }

void ResetWorld() {
    const auto gen = ue_wrap::world_identity::Generation();
    if (g_world == gen) return;
    g_world = gen;
    g_dirty.clear();
    g_canvases.clear();
    g_peers = {};
}

bool GoodKey(const std::wstring& key) {
    return !key.empty() && key.size() <= 63 && key != L"None" &&
           std::all_of(key.begin(), key.end(), [](wchar_t c) { return c <= 127 && Page::KeyChar(uint8_t(c)); });
}

uint32_t Revision(const Bytes& data) {
    uint32_t rev = 0;
    std::memcpy(&rev, data.data(), sizeof(rev));
    return rev;
}

Image Pack(uint32_t rev, const Bytes& png) {
    auto out = std::make_shared<Bytes>(sizeof(rev));
    std::memcpy(out->data(), &rev, sizeof(rev));
    out->insert(out->end(), png.begin(), png.end());
    return out;
}

bool SamePng(const Bytes& payload, const Bytes& png) {
    return payload.size() == png.size() + sizeof(uint32_t) &&
           std::equal(png.begin(), png.end(), payload.begin() + sizeof(uint32_t));
}

void Queue(int slot, const std::wstring& key, const Image& data) {
    if (!data || data->size() > Page::kMaxImage) return;
    auto& out = g_peers[slot].outgoing;
    auto i = std::find_if(out.begin(), out.end(), [&](const Packet& p) { return !p.off && p.key == key; });
    Packet packet{key, data, blob_chunks::Fnv64(*data)};
    if (i != out.end()) {
        *i = std::move(packet);
    } else if (out.size() <= kMaxCanvases) {
        out.push_back(std::move(packet));
    }
}

void Publish(const std::wstring& key, CanvasState& state, void* prop, const Bytes& png) {
    if (state.canonical && SamePng(*state.canonical, png)) return;
    state.canonical = Pack(++state.revision, png);
    state.applied.Set(prop);
    for (int i = 1; i < net::kMaxPeers; ++i)
        if (g_session->IsSlotWorldReady(i)) Queue(i, key, state.canonical);
    UE_LOGI("drawing_sync: host committed '%ls' revision=%u bytes=%zu", key.c_str(), state.revision, png.size());
}

CanvasState* StateFor(const std::wstring& key) {
    auto i = g_canvases.find(key);
    if (i != g_canvases.end()) return &i->second;
    if (g_canvases.size() >= kMaxCanvases) {
        const auto stale = std::find_if(g_canvases.begin(), g_canvases.end(), [](const auto& entry) {
            return !entry.second.applied.Get() && !entry.second.submitted && !entry.second.localEdit &&
                prop_key_index::CanAnswer() && !prop_key_index::Find(entry.first);
        });
        if (stale == g_canvases.end()) return nullptr;
        g_canvases.erase(stale);
    }
    return &g_canvases.try_emplace(key).first->second;
}

void OnEndDraw(void*, void* caller, void*) {
    if (!g_session || !g_session->connected()) return;
    void* prop = Canvas::CompletedStroke(caller, UH::CurrentCallerFrame().function);
    if (!prop) return;
    ResetWorld();
    const auto key = ue_wrap::prop::GetKeyString(prop);
    if (!GoodKey(key) || g_dirty.size() >= kMaxCanvases) return;
    auto& edit = g_dirty[key];
    edit.prop.Set(prop);
    edit.after = Clock::now() + kCaptureDelay;
    edit.seed = false;
}

void CapturePending(Clock::time_point now) {
    for (auto i = g_dirty.begin(); i != g_dirty.end();) {
        void* prop = i->second.prop.Get();
        if (!prop) {
            i = g_dirty.erase(i);
            continue;
        }
        if (now < i->second.after || Canvas::IsDrawing(prop) || ue_wrap::window_canvas::IsSignalPlaying()) {
            ++i;
            continue;
        }
        Bytes png;
        const bool ok = Canvas::Capture(prop, png);
        if (ok && png.size() + sizeof(uint32_t) <= Page::kMaxImage) {
            if (auto* state = StateFor(i->first)) {
                if (IsHost()) {
                    Publish(i->first, *state, prop, png);
                } else if ((!state->canonical || state->applied.Get() == prop) &&
                           (!state->canonical || !SamePng(*state->canonical, png))) {
                    state->localEdit = std::make_shared<Bytes>(std::move(png));
                    state->applied.Set(prop);
                }
            }
        } else if (!i->second.seed) {
            UE_LOGW("drawing_sync: could not read native canvas '%ls'", i->first.c_str());
        }
        g_dirty.erase(i);
        return;  // A GPU readback per tick at most.
    }
}

void Drive(int slot, Peer& peer) {
    for (int budget = 0; budget < 12 && !peer.outgoing.empty(); ++budget) {
        auto& packet = peer.outgoing.front();
        if (!packet.id) {
            if (!++g_packetId) ++g_packetId;
            packet.id = g_packetId;
        }
        net::BlobChunkPayload frame{};
        const size_t n = Page::Make(frame, packet.id, packet.key, *packet.image, packet.hash, packet.off);
        if (!n) {
            peer.outgoing.pop_front();
            continue;
        }
        if (!g_session->TrySendReliableToSlot(slot, net::ReliableKind::DrawingImage, &frame, sizeof(frame))) return;
        packet.off += n;
        if (packet.off == packet.image->size()) peer.outgoing.pop_front();
    }
}

void ClientUpdate(const std::wstring& key, Bytes&& bytes, uint32_t rev) {
    auto* state = StateFor(key);
    if (!state || !rev || rev < state->revision) return;
    if (rev == state->revision && !state->submitted) return;
    const Bytes png(bytes.begin() + sizeof(rev), bytes.end());
    const bool own = state->submitted && *state->submitted == png;
    state->revision = rev;
    state->canonical = std::make_shared<Bytes>(std::move(bytes));
    state->submitted.reset();
    if (!own) {
        state->localEdit.reset();
        state->applied = {};
        g_dirty.erase(key);
    }
}

void HostUpdate(const std::wstring& key, const Bytes& bytes, uint32_t base, uint8_t sender) {
    void* prop = prop_key_index::Find(key);
    if (!Canvas::IsCanvas(prop)) return;
    auto* state = StateFor(key);
    if (!state) return;
    const auto claim = ue_wrap::device_screen::ClassifyDeviceActorClaimKey(prop);
    const auto holder = claim.empty() ? uint8_t{0xff} : device_occupancy::HolderOf(claim.c_str());
    const bool heldByOther = holder != 0xff && holder != sender;
    const auto target = element::IntentTarget::ForClientIntent(*g_session, sender, 250.f);
    if (base != state->revision || heldByOther || g_dirty.contains(key) || !target.Authorize(prop)) {
        if (!state->canonical && !g_dirty.contains(key)) {
            g_dirty[key] = { {}, Clock::now(), true };
            g_dirty[key].prop.Set(prop);
        }
        Queue(sender, key, state->canonical);
        return;
    }
    const Bytes png(bytes.begin() + sizeof(base), bytes.end());
    if (state->canonical && SamePng(*state->canonical, png)) {
        Queue(sender, key, state->canonical);
    } else if (Canvas::Apply(prop, png)) {
        Publish(key, *state, prop, png);
    } else {
        Queue(sender, key, state->canonical);
    }
}

}  // namespace

void Install(net::Session* session) {
    g_session = session;
    if (!g_hook) {
        g_hook = UH::InstallPostHook(ue_wrap::facts::Resolve(kEndDraw), &OnEndDraw,
                                     true, UH::PostResult::Scalar);
    }
}

void Tick() {
    if (!g_session || !g_session->connected()) return;
    const auto now = Clock::now();
    ResetWorld();
    // Otherwise a drawable sheet's local drawings[] index and the board's potentially large
    // image would both ride the ordinary small prop record. Native saves still serialize both.
    prop_save_data::DeclareClassOwnedElsewhere(L"prop_paper_drawable_C");
    prop_save_data::DeclareClassOwnedElsewhere(L"prop_whiteboard_C");
    if (!g_hook && net::NowMs() >= g_nextInstall) {
        g_nextInstall = net::NowMs() + 1000;
        Install(g_session);
    }

    CapturePending(now);
    std::optional<bool> drawingInProgress;
    const auto blocked = [&] {
        if (!drawingInProgress)
            drawingInProgress = ue_wrap::window_canvas::IsSignalPlaying() || Canvas::AnyDrawing();
        return *drawingInProgress;
    };
    if (IsHost()) {
        for (int i = 1; i < net::kMaxPeers; ++i) {
            auto& edits = g_peers[i].edits;
            while (!edits.empty() && edits.front().until < now) edits.pop_front();
            if (edits.empty() || blocked()) continue;
            auto next = std::move(edits.front());
            edits.pop_front();
            HostUpdate(next.key, next.image, Revision(next.image), static_cast<uint8_t>(i));
        }
    }
    int applies = 0;
    for (auto& [key, state] : g_canvases) {
        if (!IsHost() && state.submitted && now >= state.replyBy) {
            state.submitted.reset();
            state.applied = {};
        }
        if (!IsHost() && state.localEdit && !state.submitted) {
            state.submitted = std::exchange(state.localEdit, {});
            state.replyBy = now + kReplyTime;
            Queue(0, key, Pack(state.revision, *state.submitted));
        }
        if (!state.canonical || state.submitted || state.localEdit || g_dirty.contains(key)) continue;
        if (state.applied.Get() || now < state.retryApply || blocked()) continue;
        if (applies >= 2) continue;
        state.retryApply = now + kCaptureDelay;
        void* prop = prop_key_index::Find(key);
        if (!Canvas::IsCanvas(prop) || Canvas::IsDrawing(prop)) continue;
        ++applies;
        const Bytes png(state.canonical->begin() + sizeof(uint32_t), state.canonical->end());
        if (Canvas::Apply(prop, png)) {
            state.applied.Set(prop);
            UE_LOGI("drawing_sync: applied '%ls' revision=%u", key.c_str(), state.revision);
        }
    }
    for (int i = 0; i < net::kMaxPeers; ++i) {
        auto& peer = g_peers[i];
        if (peer.input.seq && now - peer.received > kInputTimeout) peer.input = {};
        if (IsHost() ? i != 0 && g_session->IsSlotWorldReady(i) : i == 0) Drive(i, peer);
    }
}

void OnMessage(const void* payload, size_t size, int sender) {
    if (!g_session || size != sizeof(net::BlobChunkPayload) || sender < 0 || sender >= net::kMaxPeers ||
        (IsHost() ? sender == 0 || !g_session->IsSlotWorldReady(sender) : sender != 0)) return;
    ResetWorld();
    net::BlobChunkPayload frame{};
    std::memcpy(&frame, payload, sizeof(frame));
    Page::Part part;
    if (!Page::Parse(frame, part) || part.size <= sizeof(uint32_t)) return;
    auto& peer = g_peers[sender];
    const auto now = Clock::now();
    peer.received = now;
    if (!peer.input.Feed(part, frame.blobSeq)) return;
    Bytes bytes = std::move(peer.input.image);
    peer.input = {};
    if (blob_chunks::Fnv64(bytes) != part.hash) return;
    const uint32_t rev = Revision(bytes);
    if (IsHost()) {
        if (peer.edits.size() < 4)
            peer.edits.push_back({std::move(part.key), std::move(bytes), now + kInputTimeout});
    } else {
        ClientUpdate(part.key, std::move(bytes), rev);
    }
}

void Reseed(int slot) {
    if (!IsHost() || slot <= 0 || slot >= net::kMaxPeers) return;
    ResetWorld();
    for (const auto& [key, state] : g_canvases)
        if (state.canonical) Queue(slot, key, state.canonical);
    // A snapshot-only join also needs canvases loaded from the save before co-op started.
    std::vector<prop_element_tracker::TrackedKeyEntry> props;
    prop_element_tracker::CollectTrackedKeyEntries(props);
    const auto after = Clock::now() + kCaptureDelay;
    for (const auto& entry : props) {
        if (g_dirty.size() >= kMaxCanvases) break;
        if (!GoodKey(entry.key) || g_dirty.contains(entry.key) || g_canvases.contains(entry.key) ||
            !ue_wrap::reflection::IsLiveByIndex(entry.actor, entry.internalIdx) ||
            !Canvas::IsCanvas(entry.actor)) continue;
        auto& pending = g_dirty[entry.key];
        pending.prop.Set(entry.actor);
        pending.after = after;
        pending.seed = true;
    }
}

void ResetSlot(int slot) {
    if (slot >= 0 && slot < net::kMaxPeers) g_peers[slot] = {};
}

void Reset() {
    g_session = nullptr;
    g_peers = {};
    g_canvases.clear();
    g_dirty.clear();
}

}  // namespace coop::drawing_sync
