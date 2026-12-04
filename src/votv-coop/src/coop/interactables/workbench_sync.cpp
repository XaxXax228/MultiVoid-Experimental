// The recipe button calls craftItem on the bench itself, including portable benches and cutting boards.
// Its Blueprint checks the current overlap, consumes the ingredients and creates the keyed result actors.
#include "coop/interactables/workbench_sync.h"

#include "coop/element/intent_authority.h"
#include "coop/net/intent_bucket.h"
#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/net/wire_key_util.h"
#include "coop/player/players_registry.h"
#include "coop/player/roster_ledger.h"
#include "coop/props/prop_drive_stream.h"
#include "coop/props/prop_key_index.h"
#include "coop/session/net_pump.h"
#include "ue_wrap/actors/inventory.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/actors/save_record.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/hit_result.h"
#include "ue_wrap/engine/world_identity.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace coop::workbench_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace S = ue_wrap::script_gate;
namespace SR = ue_wrap::save_record;
UE_FACT_FN(kCraft, "workbench", L"prop_workbench_C", L"craftItem", Declared);
UE_FACT_FN(kLearn, "workbench", L"saveSlot_C", L"addRecipe", Declared);
UE_FACT_FN(kPickup, "workbench", L"mainPlayer_C", L"pickupObject", Declared);
constexpr int kWatch = 0x57424352;
constexpr auto kKind = net::ReliableKind::WorkbenchCraft;
enum class Op : uint8_t { Request, Learn };
struct Request {
    Op op = Op::Request;
    uint8_t reserved[3]{};
    uint32_t sequence = 0;
    net::WireKey bench{}, recipe{};
};
static_assert(sizeof(Request) == 72);
// Leave room for op and count before paging the recipe book into reliable datagrams.
constexpr size_t kLearnBatchLimit = (net::kMaxReliablePayload - 2) / sizeof(net::WireKey);
struct Learn {
    Op op = Op::Learn;
    uint8_t count = 0;
    net::WireKey recipes[kLearnBatchLimit]{};
};
static_assert(offsetof(Learn, recipes) == 2);
static_assert(sizeof(Learn) <= net::kMaxReliablePayload);
constexpr size_t kBookLimit = 1024;
struct Peer {
    net::IntentBucket budget;
    uint32_t lastRequest = 0;
    size_t bookCursor = 0;
};
roster_ledger::PerSlotState<Peer> g_peers;
net::Session* g_session = nullptr;
uint32_t g_sequence = 0, g_world = 0;
bool g_watched = false, g_bookDirty = false;
std::vector<std::wstring> g_pending;
R::ParamOffset g_result{L"result"}, g_pickupHit{L"hitResult"};
R::InstanceOffset g_crafts{L"crafts"}, g_busy{L"isCrafting"};

bool Encode(const std::wstring& text, net::WireKey& out) {
    if (text.empty() || text.size() > sizeof(out.data)) return false;
    net::WireKeyFromString(text, out);
    return net::StringFromWireKey(out) == text;
}

bool Recipe(const net::WireKey& key) {
    if (!key.len || key.len > sizeof(key.data)) return false;
    return std::all_of(key.data, key.data + key.len, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_';
    });
}

S::Verdict OnCraft(const S::Call& call) {
    if (!g_session || g_session->role() != net::Role::Client || !g_session->connected())
        return S::Verdict::Run;
    if (!net_pump::IsInAnnouncedWorld(call.object)) return S::Verdict::Cancel;
    const auto off = g_result.Of(call.function);
    if (!call.locals || off < 0) return S::Verdict::Cancel;
    R::FString result{};
    std::memcpy(&result, call.locals + off, sizeof(result));
    Request req{};
    if (result.Data && result.Num > 1 && result.Num <= 32 && result.Num <= result.Max &&
        result.Data[result.Num - 1] == 0 &&
        Encode(std::wstring(result.Data, result.Num - 1), req.recipe) && Recipe(req.recipe) &&
        Encode(ue_wrap::prop::GetKeyString(call.object), req.bench)) {
        req.sequence = ++g_sequence;
        g_session->SendReliableToSlot(0, kKind, &req, sizeof(req));
    }
    return S::Verdict::Cancel;
}

ue_wrap::hit_result::Hit PickupHit(const S::Call& call) {
    ue_wrap::hit_result::Hit hit{};
    if (!g_session || g_session->role() != net::Role::Client || !g_session->connected() ||
        call.object != players::Registry::Get().Local() || !call.locals)
        return hit;
    const auto off = g_pickupHit.Of(call.function);
    if (off >= 0)
        ue_wrap::hit_result::Parse(call.locals + off, R::FindParamSize(call.function, L"hitResult"), &hit);
    return hit;
}

S::Verdict OnPickup(const S::Call& call) {
    const auto hit = PickupHit(call);
    prop_drive_stream::PrepareWorkbenchGrab(hit.actor, hit.component);
    return S::Verdict::Run;
}

void OnPickupDone(const S::Call& call) {
    prop_drive_stream::FinishWorkbenchGrab(PickupHit(call).actor, call.object);
}

void OnLearn(const S::Call&) {
    if (g_session && g_session->role() == net::Role::Host)
        g_bookDirty = true;
}

void Craft(const Request& req, int slot) {
    if (slot <= 0 || slot >= net::kMaxPeers || !g_session->IsSlotWorldReady(slot) ||
        !req.bench.len || req.bench.len > sizeof(req.bench.data) || !Recipe(req.recipe)) return;
    auto& peer = g_peers[slot];
    if (!req.sequence || req.sequence <= peer.lastRequest ||
        !peer.budget.Take({4.f, 4.f}, net::NowMs())) return;
    peer.lastRequest = req.sequence;
    const char direction = req.recipe.data[req.recipe.len - 1];
    if (direction != '0' && direction != '1') return;
    const auto benchKey = net::StringFromWireKey(req.bench);
    void* bench = prop_key_index::Find(benchKey);
    void* base = ue_wrap::object_index::ClassByName(L"prop_workbench_C");
    if (!bench || prop_key_index::AnotherHolder(benchKey, bench) != prop_key_index::Read::Miss ||
        !base || !ue_wrap::prop::WalksToBase(R::ClassOf(bench), base) ||
        !element::IntentTarget::ForClientIntent(*g_session, static_cast<uint8_t>(slot), 250.f).Authorize(bench))
        return;
    const auto busy = g_busy.Of(bench);
    if (busy < 0 || *(static_cast<const uint8_t*>(bench) + busy)) return;
    // The native body rebuilds objectCrafts and requires an exact match before it
    // converts the row to an FName, touches ingredients or calls saveSlot.addRecipe.
    auto name = net::StringFromWireKey(req.recipe);
    auto n = static_cast<int32_t>(name.size() + 1);
    ue_wrap::ParamFrame frame(ue_wrap::facts::ResolveOn(kCraft, base).Fn());
    if (frame.valid() && frame.Set(L"result", R::FString{name.data(), n, n}))
        ue_wrap::Call(bench, frame);
}

void OfferBook() {
    void* save = ue_wrap::inventory::ResolveSaveSlot();
    const auto off = save ? g_crafts.Of(save) : -1;
    if (off < 0) return;
    const auto book = SR::ReadArr(save, off);
    const auto count = static_cast<size_t>(book.num);
    if (count > kBookLimit) return;
    g_bookDirty = false;
    for (int slot = 1; slot < net::kMaxPeers; ++slot) {
        if (!g_session->IsSlotWorldReady(slot)) continue;
        auto& cursor = g_peers[slot].bookCursor;
        if (cursor > count) cursor = 0;
        while (cursor < count) {
            Learn batch{};
            auto end = cursor;
            while (end < count && batch.count < std::size(batch.recipes)) {
                const auto row = SR::ReadFNameAt(book.data, static_cast<int32_t>(end++ * sizeof(R::FName)));
                if (Encode(row, batch.recipes[batch.count]) && Recipe(batch.recipes[batch.count]))
                    ++batch.count;
            }
            if (batch.count && !g_session->TrySendReliableToSlot(slot, kKind, &batch,
                    offsetof(Learn, recipes) + batch.count * sizeof(net::WireKey))) {
                g_bookDirty = true;
                break;
            }
            cursor = end;
        }
    }
}

// Both the receive pump and the tick can observe a newly announced world first.
void EnterCurrentWorld() {
    const auto world = ue_wrap::world_identity::Generation();
    if (world == g_world) return;
    g_world = world;
    g_pending.clear();
    if (g_session->role() == net::Role::Host)
        for (int slot = 1; slot < net::kMaxPeers; ++slot) Reseed(slot);
}

void ApplyBook() {
    void* save = ue_wrap::inventory::ResolveSaveSlot();
    const auto off = save ? g_crafts.Of(save) : -1;
    if (off < 0 || !ue_wrap::fname_utils::Resolved()) return;
    void* fn = ue_wrap::facts::ResolveOn(kLearn, R::ClassOf(save)).Fn();
    if (!fn) return;
    auto book = SR::ReadArr(save, off);
    std::vector<std::wstring> known;
    for (int i = 0; i < book.num && i < static_cast<int>(kBookLimit); ++i)
        known.push_back(SR::ReadFNameAt(book.data, i * sizeof(R::FName)));
    for (auto it = g_pending.begin(); it != g_pending.end();) {
        auto present = std::find(known.begin(), known.end(), *it) != known.end();
        if (!present) {
            const auto name = ue_wrap::fname_utils::StringToFName(*it);
            ue_wrap::ParamFrame frame(fn);
            if (!name.ComparisonIndex || !frame.Set(L"ItemToFind", name) || !ue_wrap::Call(save, frame)) {
                ++it;
                continue;
            }
            known.push_back(*it);
        }
        it = g_pending.erase(it);
    }
}
}  // namespace

bool IsResultSpawn(void* caller) {
    if (!caller || !R::NameEquals(R::NameOf(caller), L"ExecuteUbergraph_prop_workbench")) return false;
    void* owner = R::OuterOf(caller);
    return owner && R::NameEquals(R::NameOf(owner), L"prop_workbench_C");
}

void Install(net::Session* session) {
    if (session != g_session) {
        Reset();
        g_session = session;
        g_world = ue_wrap::world_identity::Generation();
    }
    if (!g_watched)
        g_watched = S::WatchName(kCraft, kWatch, &OnCraft, nullptr) &&
                    S::WatchName(kLearn, kWatch, nullptr, &OnLearn) &&
                    S::WatchName(kPickup, kWatch, &OnPickup, &OnPickupDone);
}

void Reset() {
    g_pending.clear();
    g_bookDirty = false;
    g_sequence = 0;
    g_session = nullptr;
    for (int slot = 1; slot < net::kMaxPeers; ++slot) g_peers[slot] = {};
}

void Reseed(int slot) {
    if (slot > 0 && slot < net::kMaxPeers) {
        g_peers[slot].bookCursor = 0;
        g_bookDirty = true;
    }
}

void Tick() {
    if (!g_session) return;
    if (!g_watched) Install(g_session);
    EnterCurrentWorld();
    if (g_session->role() == net::Role::Host && g_bookDirty) OfferBook();
    if (g_session->role() == net::Role::Client && !g_pending.empty()) ApplyBook();
}

void OnMessage(const void* bytes, size_t size, int sender) {
    if (!g_session || !bytes || !size) return;
    EnterCurrentWorld();
    const auto op = static_cast<const Op*>(bytes)[0];
    if (g_session->role() == net::Role::Host) {
        if (op != Op::Request || size != sizeof(Request)) return;
        Request req{};
        std::memcpy(&req, bytes, size);
        Craft(req, sender);
    } else {
        if (sender != 0 || op != Op::Learn || size < offsetof(Learn, recipes) || size > sizeof(Learn)) return;
        Learn batch{};
        std::memcpy(&batch, bytes, size);
        if (!batch.count || batch.count > std::size(batch.recipes) ||
            size != offsetof(Learn, recipes) + batch.count * sizeof(net::WireKey)) return;
        for (uint8_t i = 0; i < batch.count; ++i) {
            if (!Recipe(batch.recipes[i])) continue;
            auto row = net::StringFromWireKey(batch.recipes[i]);
            if (g_pending.size() < kBookLimit && std::find(g_pending.begin(), g_pending.end(), row) == g_pending.end())
                g_pending.push_back(std::move(row));
        }
    }
}
}  // namespace coop::workbench_sync
