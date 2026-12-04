#include "coop/interactables/drawing_paper.h"
#include "coop/element/intent_authority.h"

#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/net/wire_key_util.h"
#include "coop/player/hand_item.h"
#include "coop/player/players_registry.h"
#include "coop/props/prop_hold.h"
#include "coop/props/prop_key_index.h"
#include "coop/props/prop_synth_key.h"
#include "ue_wrap/actors/notebook.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/devices/drawing_canvas.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_pawn.h"
#include "ue_wrap/engine/hit_result.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"

#include <array>
#include <cstdint>
#include <cstring>

namespace coop::drawing_paper {
namespace {
namespace R = ue_wrap::reflection;
namespace SG = ue_wrap::script_gate;
namespace E = ue_wrap::engine;
namespace N = ue_wrap::notebook;
namespace Canvas = ue_wrap::drawing_canvas;
constexpr auto kPencil = L"prop_pencil_C";
constexpr uint64_t kReplyMs = 10000;
constexpr uint64_t kRetryMs = 350;
constexpr int kTag = 0x44504150;

UE_FACT_FN(kPencilUse, "drawing_paper", L"prop_pencil_C", L"playerHandUse_LMB", Declared);

enum class Op : uint8_t { Convert = 1, Answer = 2 };
#pragma pack(push, 1)
struct Payload {
    Op op = Op::Convert;
    uint32_t id = 0;
    net::WireKey key;  // convert: exact plain sheet; answer: new drawable sheet, empty on refusal
};
#pragma pack(pop)
static_assert(sizeof(Payload) == 37);

struct Client {
    Payload sent{};
    net::WireKey result{};
    ue_wrap::CachedObjRef pencil;
    uint64_t deadline = 0, sendAt = 0;
    bool answered = false;
};
struct Host {
    Payload reply{};
    uint64_t after = 0;
    bool owed = false;
};

Client g_client;
std::array<Host, net::kMaxPeers> g_host;
net::Session* g_session = nullptr;
uint32_t g_world = 0, g_nextId = 0;
bool g_watch = false;
R::ParamOffset g_player{L"player"};

bool Guest() { return g_session && g_session->role() == net::Role::Client; }

void CheckWorld() {
    const auto now = ue_wrap::world_identity::Generation();
    if (now == g_world) return;
    g_world = now;
    g_client = {};
    g_host = {};
}

bool WireKeyOk(const net::WireKey& key) {
    if (!key.len || key.len > sizeof(key.data)) return false;
    for (size_t i = 0; i < key.len; ++i) {
        const unsigned char c = key.data[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_')) return false;
    }
    return true;
}

void Request(uint64_t now) {
    g_session->SendReliableToSlot(0, net::ReliableKind::DrawingPaper, &g_client.sent, sizeof(Payload));
    g_client.sendAt = now + kRetryMs;
}

SG::Verdict OnPencilUse(const SG::Call& call) {
    if (!Guest() || !g_session->connected() || !call.locals) return SG::Verdict::Run;
    const auto offset = g_player.Of(call.function);
    if (offset < 0) return SG::Verdict::Run;
    void* player = nullptr;
    std::memcpy(&player, call.locals + offset, sizeof(player));
    if (!players::Registry::Get().IsLocal(player) || hand_item::LocalHandActor() != call.object)
        return SG::Verdict::Run;
    ue_wrap::hit_result::Hit hit;
    if (!ue_wrap::hit_result::ReadField(player, L"hitResult", &hit) ||
        !hit.blocking || !N::IsNotebookSheet(hit.actor)) return SG::Verdict::Run;
    // Leave empty-pencil feedback to the native body; it exits before the sheet conversion.
    static R::InstanceOffset life{L"life"};
    const auto lifeOffset = life.Of(call.object);
    float amount = 0;
    if (lifeOffset >= 0) std::memcpy(&amount, static_cast<uint8_t*>(call.object) + lifeOffset, sizeof(amount));
    if (!(amount > 0)) return SG::Verdict::Run;

    CheckWorld();
    if (g_client.sent.id) return SG::Verdict::Cancel;
    const auto key = ue_wrap::prop::GetKeyString(hit.actor);
    if (key.empty() || key == L"None" || key.size() > sizeof(net::WireKey{}.data))
        return SG::Verdict::Cancel;
    net::WireKeyFromString(key, g_client.sent.key);
    if (!WireKeyOk(g_client.sent.key)) {
        g_client = {};
        return SG::Verdict::Cancel;
    }
    if (!++g_nextId) ++g_nextId;
    g_client.sent.id = g_nextId;
    g_client.pencil.Set(call.object);
    const auto now = net::NowMs();
    g_client.deadline = now + kReplyMs;
    g_client.sendAt = now;
    return SG::Verdict::Cancel;
}

void Answer(int slot, Host& row) {
    row.owed = !g_session->SendReliableToSlot(slot, net::ReliableKind::DrawingPaper, &row.reply, sizeof(Payload));
}

void Convert(int sender, const Payload& message) {
    auto& row = g_host[sender];
    if (row.reply.id == message.id) {
        Answer(sender, row);
        return;
    }
    if (row.reply.id && static_cast<int32_t>(message.id - row.reply.id) <= 0) return;
    const auto now = net::NowMs();
    if (now < row.after) return;
    row.after = now + kRetryMs;
    row.reply = {};
    row.reply.op = Op::Answer;
    row.reply.id = message.id;

    const auto key = net::StringFromWireKey(message.key);
    void* source = prop_key_index::Find(key);
    hand_item::ApplyOwedNow(*g_session, static_cast<uint8_t>(sender));
    const auto target = element::IntentTarget::ForClientIntent(*g_session, static_cast<uint8_t>(sender), 250.f);
    if (N::IsNotebookSheet(source) && !prop_hold::HeldByOther(source, sender) && target.Authorize(source) &&
        hand_item::HeldClassIs(static_cast<uint8_t>(sender), kPencil)) {
        void* cls = ue_wrap::object_index::ClassByName(L"prop_paper_drawable_C");
        ue_wrap::FVector location{};
        ue_wrap::FRotator rotation{};
        if (cls && E::TryGetActorLocation(source, location) && E::TryGetActorRotation(source, rotation)) {
            const auto scale = E::GetActorScale3D(source);
            // Stock pencil conversion finishes a drawable sheet at the old sheet's transform.
            // Keep the host's UI out of this operation; only the requester opens the editor.
            void* paper = E::BeginDeferredSpawn(cls, location, rotation, 1, &scale);
            if (paper) {
                if (E::FinishDeferredSpawn(paper, location, rotation, &scale) && Canvas::PreparePaper(paper)) {
                    const auto newKey = prop_synth_key::EnsureKeyForBroadcast(paper, ue_wrap::prop::GetKeyString(paper), true);
                    if (!newKey.empty() && newKey != L"None" && newKey.size() <= sizeof(row.reply.key.data)) {
                        net::WireKeyFromString(newKey, row.reply.key);
                        if (!WireKeyOk(row.reply.key) || !E::DestroyActor(source)) row.reply.key = {};
                    }
                }
                if (!row.reply.key.len) E::DestroyActor(paper);
            }
        }
    }
    if (row.reply.key.len)
        UE_LOGI("drawing_paper: host converted '%ls' to '%ls' for slot %d", key.c_str(),
                net::StringFromWireKey(row.reply.key).c_str(), sender);
    Answer(sender, row);
}

}  // namespace

void Install(net::Session* session) {
    g_session = session;
    if (!g_watch) g_watch = SG::WatchName(kPencilUse, kTag, &OnPencilUse, nullptr);
}

void Tick() {
    if (!g_session || !g_session->connected()) return;
    CheckWorld();
    if (!Guest()) {
        for (int i = 1; i < net::kMaxPeers; ++i)
            if (g_host[i].owed && g_session->IsSlotWorldReady(i)) Answer(i, g_host[i]);
        return;
    }
    if (!g_client.sent.id) return;
    const auto now = net::NowMs();
    void* pencil = g_client.pencil.Get();
    if (!pencil || hand_item::LocalHandActor() != pencil || now >= g_client.deadline) {
        g_client = {};
        return;
    }
    if (!g_client.answered) {
        if (now >= g_client.sendAt && hand_item::OwnAnnounced(kPencil)) Request(now);
        return;
    }
    void* prop = prop_key_index::Find(net::StringFromWireKey(g_client.result));
    if (Canvas::PreparePaper(prop) && Canvas::OpenPaper(prop, pencil)) g_client = {};
}

void OnMessage(const void* payload, size_t size, int sender) {
    if (!g_session || size != sizeof(Payload) || sender < 0 || sender >= net::kMaxPeers) return;
    CheckWorld();
    Payload message{};
    std::memcpy(&message, payload, sizeof(message));
    if (!message.id) return;
    if (Guest()) {
        if (sender != 0 || message.op != Op::Answer || message.id != g_client.sent.id) return;
        if (!WireKeyOk(message.key)) {
            g_client = {};
            return;
        }
        g_client.result = message.key;
        g_client.answered = true;
    } else if (sender > 0 && g_session->IsSlotWorldReady(sender) &&
               message.op == Op::Convert && WireKeyOk(message.key)) {
        Convert(sender, message);
    }
}

void ResetSlot(int slot) {
    if (slot > 0 && slot < net::kMaxPeers) g_host[slot] = {};
}

void Reset() {
    g_session = nullptr;
    g_client = {};
    g_host = {};
}

}  // namespace coop::drawing_paper
