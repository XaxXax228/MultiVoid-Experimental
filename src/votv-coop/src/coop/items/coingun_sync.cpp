// coop/items/coingun_sync.cpp -- the sale lane: a client shoots a prop, and the host prices and
// mints. This file owns the client sale request, predicted coin cleanup and birth instrument; the host's receiver is coingun_arbiter.cpp and the pickup is
// coingun_collect.cpp. See coop/items/coingun_sync.h.

#include "coop/items/coingun_sync.h"

#include "coingun_internal.h"   // co-located private header (src tree, not include/)

#include "coop/comms/peer_action_feed.h"
#include "coop/element/registry.h"
#include "coop/props/prop_element_tracker.h"
#include "coop/props/remote_prop.h"
#include "coop/props/prop_key_index.h"  // the key index, for the NoSuchProp diagnosis
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/session/world_load_episode.h"
#include "coop/world/world_actor_sync.h"

#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/ufunction_hook.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/facts/function_row.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace coop::coingun_sync {
namespace {

namespace R  = ue_wrap::reflection;
namespace E  = ue_wrap::engine;

}  // namespace

// The collect lane's verb name, declared extern in coingun_internal.h; the name is the handle, never the
// id or the active flag.
const wchar_t* const kVerbNameCollect = L"actionOptionIndex";

UE_FACT_FN(kRowFinishSpawningActor, "coingun_sync", L"GameplayStatics", L"FinishSpawningActor", Declared);

UE_FACT_FN(kRowMint, "coingun_sync", L"prop_coingun_C", L"sell", Declared);

namespace {

std::atomic<coop::net::Session*> g_session{nullptr};
inline coop::net::Session* LoadSession() { return g_session.load(std::memory_order_acquire); }

std::atomic<bool> g_installed{false};
bool g_mintWatched = false;

// Resolved once at Install. The two classes are kept for the process: both are imports of the props
// table, loaded with the boot menu, and a measured same-process rejoin kept each one's class object.
ue_wrap::facts::Resolved g_finishSpawn;
void* g_coinClass     = nullptr;
void* g_gunClass      = nullptr;   // prop_coingun_C, the context gate

bool GuestGun(void* gun) {
    auto* session = LoadSession();
    if (!gun || !session || !session->connected() || session->role() != coop::net::Role::Client)
        return false;
    auto* cls = R::ClassOf(gun);
    if (!g_gunClass) g_gunClass = ue_wrap::object_index::ClassByName(kGunClassName);
    return cls && (g_gunClass ? ue_wrap::prop::WalksToBase(cls, g_gunClass)
                             : R::NameEquals(R::NameOf(cls), kGunClassName));
}

// The gun calls sell before attempting the victim destroy. The guest sends that victim's
// identity at the destroy; the host runs sell and forwards the native sound and hint.
ue_wrap::script_gate::Verdict BeforeMint(const ue_wrap::script_gate::Call& call) {
    return GuestGun(call.object) ? ue_wrap::script_gate::Verdict::Cancel : ue_wrap::script_gate::Verdict::Run;
}

std::deque<ue_wrap::CachedObjRef> g_waitingSales; // reliable requests and replies are ordered
std::vector<ue_wrap::CachedObjRef> g_committedSales; // the destroy can follow the receipt
bool PendingSale(void* target) {
    const auto same = [target](const auto& actor) { return actor.Is(target); };
    return std::any_of(g_waitingSales.begin(), g_waitingSales.end(), same) ||
           std::any_of(g_committedSales.begin(), g_committedSales.end(), same);
}

// Diagnostics; they ride the event logs.
std::atomic<unsigned long long> g_capturedCoins{0};
std::atomic<unsigned long long> g_barrierDestroyed{0};
std::atomic<unsigned long long> g_anomalyBirths{0};
std::atomic<unsigned long long> g_salesSent{0};
// Predicted coins are uncollectable until the pump can destroy them after the native shot returns.
std::mutex g_pendingMu;
std::vector<ue_wrap::CachedObjRef> g_predictedCoins;

}  // namespace

// The reads the collect lane shares, declared in coingun_internal.h.
namespace internal {

coop::net::Session* Session() { return LoadSession(); }

bool IsCoinActor(void* actor) {
    if (!actor) return false;
    if (g_coinClass) return R::ClassOf(actor) == g_coinClass;
    return R::ClassNameOf(actor) == kCoinClassName;   // pre-resolution fallback
}

void*   CoinClass()        { return g_coinClass; }

bool IsCapturedCoin(void* coin) {
    if (!coin) return false;
    std::lock_guard<std::mutex> lk(g_pendingMu);
    for (const auto& ref : g_predictedCoins)
        if (ref.Get() == coin) return true;
    return false;
}

}  // namespace internal

namespace {

using internal::IsCoinActor;

// The coin birth at FinishSpawningActor in the native mint. Reads only: an engine call here corrupts, and sell applies an impulse to
// this very coin after Finish returns.
void OnFinishSpawnPost(void* /*context*/, void* sourceObject, void* spawned) {
    if (!IsCoinActor(spawned)) return;

    auto* s = LoadSession();
    const bool isClient = s && s->connected() && s->role() == coop::net::Role::Client;
    if (!isClient) return;                       // the HOST's coins are the real ones -- never touch

    // 0.9.0n's prop_coingun_C::sell calls FinishSpawningActor directly for each coin.
    if (sourceObject && g_gunClass && R::ClassOf(sourceObject) == g_gunClass) {
        std::lock_guard<std::mutex> lk(g_pendingMu);
        g_predictedCoins.emplace_back();
        g_predictedCoins.back().Set(spawned);
        g_capturedCoins.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (coop::world_actor_sync::IsMaterializingMirror()) return;
    if (coop::world_load_episode::InEpisode()) return;   // world-rebuild churn is not a signal

    g_anomalyBirths.fetch_add(1, std::memory_order_relaxed);
    UE_LOGE("coingun[ANOMALY]: client coin %p from an unknown producer %p, outside mirror materialization",
            spawned, sourceObject);
}

// The feed's line for a refused sale; its sentences live in the feed (coop/comms/peer_action_feed).
coop::peer_action_feed::Action RefusalAction(coop::net::CoinGunResultCode code) {
    using A = coop::peer_action_feed::Action;
    switch (code) {
        case coop::net::CoinGunResultCode::NoSuchProp:   return A::SellNoSuchProp;
        case coop::net::CoinGunResultCode::AlreadySold:  return A::SellAlreadySold;
        case coop::net::CoinGunResultCode::NoGun:        return A::SellNoGun;
        case coop::net::CoinGunResultCode::NotSellable:  return A::SellNotSellable;
        case coop::net::CoinGunResultCode::HostInternal: return A::SellHostInternal;
        case coop::net::CoinGunResultCode::TooFarAway:   return A::SellTooFarAway;
        case coop::net::CoinGunResultCode::Sold:         break;
    }
    return A::SellRefused;
}

}  // namespace

// The coin's birth value.
namespace {

// Per-class offset caches, the negative cached too, so a class that lacks the property costs
// one walk rather than one per actor; a sale mints dozens of coins and every one lands here.
std::mutex g_birthMu;
std::unordered_map<void*, int32_t> g_pointsOffByClass;   // UClass* -> the points offset (-1 = absent)
std::unordered_map<void*, int32_t> g_meshOffByClass;     // UClass* -> the mesh component offset
void* g_getMaterialFn = nullptr;                          // UPrimitiveComponent::GetMaterial
bool  g_getMaterialResolveFailed = false;                 // the negative latched, its warning said once

// The declaring class, resolved once for this file, positive and negative both latched: a native
// class lives as long as the process, and a miss would walk the whole array once per coin.
void* g_primCompCls = nullptr;
bool  g_primCompResolveFailed = false;

void* PrimitiveComponentClass() {
    if (g_primCompCls || g_primCompResolveFailed) return g_primCompCls;
    g_primCompCls = R::FindClass(L"PrimitiveComponent");
    if (!g_primCompCls) {
        g_primCompResolveFailed = true;
        UE_LOGW("coingun: UPrimitiveComponent unresolved -- the mirror park and the birth instrument "
                "are both disabled for this session. Latched: this walk is not repeated per coin.");
    }
    return g_primCompCls;
}

int32_t PointsOffsetFor(void* cls) {
    if (!cls) return -1;
    std::lock_guard<std::mutex> lk(g_birthMu);
    auto it = g_pointsOffByClass.find(cls);
    if (it != g_pointsOffByClass.end()) return it->second;
    const int32_t off = R::FindPropertyOffset(cls, L"points");
    g_pointsOffByClass[cls] = off;
    return off;
}

int32_t MeshOffsetFor(void* cls) {
    if (!cls) return -1;
    std::lock_guard<std::mutex> lk(g_birthMu);
    auto it = g_meshOffByClass.find(cls);
    if (it != g_meshOffByClass.end()) return it->second;
    // By name, and the name is `baocoin`: the ubergraph sets the material on that component on
    // every branch; `Sphere` is the root and the simulating body.
    const int32_t off = R::FindPropertyOffset(cls, L"baocoin");
    g_meshOffByClass[cls] = off;
    return off;
}

}  // namespace

// The class precondition, owned here rather than by the callers' gates: these take a bare
// pointer and resolve `points` by name, so without it a caller could read, and SeedCoinMirror
// write, the points of any class that declares one.
bool IsCoinClass(void* cls) {
    if (!cls) return false;
    return cls == g_coinClass || R::NameEquals(R::NameOf(cls), kCoinClassName);
}

bool IsCoinActor_(void* actor) {
    return actor && IsCoinClass(R::ClassOf(actor));
}

int32_t ReadCoinPoints(void* coin) {
    if (!IsCoinActor_(coin)) return -1;
    // The spelling: the property is declared `Points`, and this asks for `points`; it resolves only
    // because FindPropertyOffset compares case-insensitively. Load-bearing: a case-sensitive
    // resolver would return -1 here and every mirrored coin would fall back to the default colour.
    const int32_t off = PointsOffsetFor(R::ClassOf(coin));
    if (off < 0) return -1;
    return *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(coin) + off);
}

bool SeedCoinMirror(void* coin, int32_t points) {
    if (!IsCoinActor_(coin)) return false;
    const int32_t off = PointsOffsetFor(R::ClassOf(coin));
    if (off < 0) {
        UE_LOGW("coingun[mirror]: cannot resolve baocoin_C::points on this mirror -- it will be born at "
                "the CDO default and paint the wrong colour. (Resolved off the actor's own class, so "
                "this is a real reflection failure, not the Install-latch race.)");
        return false;
    }
    *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(coin) + off) = points;
    return true;
}

void DescribeCoin(void* coin, int32_t& outPoints, std::wstring& outMaterial) {
    outPoints = -1;
    outMaterial.clear();
    if (!IsCoinActor_(coin)) return;
    outPoints = ReadCoinPoints(coin);

    void* cls = R::ClassOf(coin);
    const int32_t meshOff = MeshOffsetFor(cls);
    if (meshOff < 0) return;
    void* mesh = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(coin) + meshOff);
    if (!mesh) return;

    // Declared on UPrimitiveComponent, and FindFunction does not climb, so the declarer is asked.
    // The resolve happens outside the lock (a list read, and idempotent), and the result is read
    // into a local under it, since the pointer is plain storage.
    void* getMatFn = nullptr;
    bool getMatFailed = false;
    {
        std::lock_guard<std::mutex> lk(g_birthMu);
        getMatFn = g_getMaterialFn;
        getMatFailed = g_getMaterialResolveFailed;
    }
    if (!getMatFn && !getMatFailed) {
        void* primCls = PrimitiveComponentClass();
        void* resolved = primCls ? R::FindFunction(primCls, L"GetMaterial") : nullptr;
        std::lock_guard<std::mutex> lk(g_birthMu);
        if (!g_getMaterialFn) {
            g_getMaterialFn = resolved;
            if (!resolved && !g_getMaterialResolveFailed) {
                g_getMaterialResolveFailed = true;
                UE_LOGW("coingun[birth]: UPrimitiveComponent::GetMaterial unresolved -- the birth "
                        "instrument will print mat='<unresolved>' for the rest of this session. "
                        "Latched: this lookup is not repeated per coin.");
            }
        }
        getMatFn = g_getMaterialFn;
    }
    if (!getMatFn) return;

    ue_wrap::ParamFrame f(getMatFn);
    if (!f.valid()) return;
    f.Set<int32_t>(L"ElementIndex", 0);
    if (!ue_wrap::Call(mesh, f)) return;
    void* mat = f.Get<void*>(L"ReturnValue");
    if (!mat) return;
    outMaterial = R::ToString(R::NameOf(mat));
}

bool DeferSaleDestroy(void* gun, void* target) {
    auto* s = LoadSession();
    if (!target || !GuestGun(gun)) return false;
    if (!ue_wrap::prop::IsKeyedInteractable(target)) return false;
    // The gun's one direct K2_DestroyActor is the traced victim, after native pricing and sell.
    // Always retain it until the host's destroy, including a failed send or an unnamed target.
    if (coop::world_load_episode::InEpisode() || coop::world_load_episode::InReconcileWindow()) return true;
    const auto key = ue_wrap::prop::GetInteractableKeyString(target);
    if (PendingSale(target) || g_waitingSales.size() >= 32) return true;
    auto eid = coop::remote_prop::ResolveMirrorEidByActor(target, true);
    if (eid == coop::element::kInvalidId || !eid)
        eid = coop::prop_element_tracker::GetPropElementIdForActor(target);
    coop::net::CoinGunSellPayload p{};
    p.elementId = eid == coop::element::kInvalidId ? 0u : eid;
    if (key != L"None" && key.size() <= sizeof(p.key.data) &&
        std::all_of(key.begin(), key.end(), [](wchar_t c) { return c > 0 && c <= 127; })) {
        for (wchar_t c : key) p.key.data[p.key.len++] = static_cast<char>(c);
    }
    if (!p.key.len && !p.elementId) {
        UE_LOGW("coingun[client sale]: no shared identity for target %p; keeping the prop", target);
    } else if (s->SendReliable(coop::net::ReliableKind::CoinGunSell, &p, sizeof(p))) {
        g_waitingSales.emplace_back().Set(target);
        g_salesSent.fetch_add(1, std::memory_order_relaxed);
        UE_LOGI("coingun[client sale]: requested sale of key='%ls' eid=%u", key.c_str(), p.elementId);
    } else {
        UE_LOGW("coingun[client sale]: request did not queue; keeping the prop");
    }
    return true;
}

void Tick() {
    std::erase_if(g_committedSales, [](const auto& ref) { return !ref.Alive(); });
    // The host's key index, periodically: every NoSuchProp refusal is a lookup into it, and the
    // refusal alone cannot say whether the key was wrong or the index not seeded. On the tick rather
    // than the teardown summary, since a killed process never reaches a teardown.
    {
        // Periodic: a one-shot fired on the first connected tick and read the index while the world
        // was still loading, a number that says nothing about the state a sale is judged against.
        static uint64_t sNextMs = 0;
        const uint64_t nowMs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        auto* ls = LoadSession();
        if (nowMs >= sNextMs && ls && ls->connected() && ls->role() == coop::net::Role::Host) {
            sNextMs = nowMs + 30000;
            UE_LOGI("coingun[arbiter]: host key index holds %zu keyed prop(s), every live one of this "
                    "world -- a NoSuchProp refusal against a ZERO index is an unseeded index, not a bad key",
                    coop::prop_key_index::Size());
        }
    }
    // The host half: consumed artifacts whose prop has died are erased, the consumption guard's
    // lifetime. One tick in 125, about every 2 s; the map normally holds none or one entry.
    {
        static uint32_t sSweepN = 0;
        if ((sSweepN++ % 125u) == 0u) internal::SweepSoldSet();
    }

    std::vector<ue_wrap::CachedObjRef> coins;
    {
        std::lock_guard<std::mutex> lk(g_pendingMu);
        coins.swap(g_predictedCoins);
    }
    for (const auto& ref : coins) {
        if (void* coin = ref.Get()) {
            E::DestroyActor(coin);
            g_barrierDestroyed.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void OnReliableResult(const uint8_t* payload, int len) {
    // From the host alone: the host's receive edge refuses a client's copy (client_authorship.h). With the lane not
    // installed there is nothing to apply.
    if (!LoadSession()) return;
    if (!payload || len < static_cast<int>(sizeof(coop::net::CoinGunResultPayload))) {
        UE_LOGW("coingun[client]: CoinGunResult payload too small (len=%d) -- dropping", len);
        return;
    }
    coop::net::CoinGunResultPayload r{};
    std::memcpy(&r, payload, sizeof(r));
    const auto code = static_cast<coop::net::CoinGunResultCode>(r.code);

    if (!g_waitingSales.empty()) {
        if (code == coop::net::CoinGunResultCode::Sold && g_waitingSales.front().Alive())
            g_committedSales.push_back(g_waitingSales.front());
        g_waitingSales.pop_front();
    }
    // AnnounceDirect, not Announce: functional feedback about the player's own action, which the
    // peer-actions toggle must not be able to hide.
    const auto local = static_cast<uint8_t>(coop::players::Registry::Get().LocalPeerId());
    if (code == coop::net::CoinGunResultCode::Sold) {
        // The price, not a bare acknowledgement: the price multiplier is per instance and can
        // diverge (a battery by its charge, food by its uses), so the toast the player's own local
        // sell printed can name a different number than the host minted, and saying the host's
        // makes that visible.
        coop::peer_action_feed::AnnounceDirectCount(local, coop::peer_action_feed::Action::SoldFor, r.points);
        UE_LOGI("coingun[client]: CoinGunResult code=%u points=%d -- sold", static_cast<unsigned>(r.code),
                r.points);
    } else {
        const auto action = RefusalAction(code);
        coop::peer_action_feed::AnnounceDirect(local, action);
        UE_LOGI("coingun[client]: CoinGunResult code=%u points=%d -- refused", static_cast<unsigned>(r.code),
                r.points);
    }
}

void OnDisconnect() {
    g_waitingSales.clear();
    g_committedSales.clear();
    // The session summary: one grep answers whether this lane did anything at all this run.
    UE_LOGI("coingun[sale]: SESSION SUMMARY -- salesSent=%llu coins{captured=%llu "
            "barrierDestroyed=%llu anomalyBirths=%llu} pendingCoins=%zu",
            g_salesSent.load(std::memory_order_relaxed),
            g_capturedCoins.load(std::memory_order_relaxed),
            g_barrierDestroyed.load(std::memory_order_relaxed),
            g_anomalyBirths.load(std::memory_order_relaxed),
            g_predictedCoins.size());
    internal::OnDisconnectCollect();   // the collect lane dumps its own half

    // Every world-scoped thing goes; the resolved class, function and CDO pointers stay, and the
    // counters stay monotonic so the summary spans the whole process.
    internal::OnDisconnectArbiter();   // the host half clears its own world-scoped state
    {
        std::lock_guard<std::mutex> lk(g_pendingMu);
        g_predictedCoins.clear();
    }
}

void Install(coop::net::Session* session) {
    g_session.store(session, std::memory_order_release);
    if (!g_mintWatched)
        g_mintWatched = ue_wrap::script_gate::WatchName(kRowMint, 0x434d4e54, BeforeMint, nullptr);
    // Both lanes must be done before this stops running: the sale lane needs FinishSpawningActor
    // and sellObject, the collect lane the coin's overlap delegate, so either can resolve first,
    // and gating on one latch alone would strand the other.
    if (g_installed.load(std::memory_order_acquire) && internal::CollectInstalled() && internal::ArbiterResolved()) return;
    // The coin and gun classes are one index lookup each, every tick until found: one still loading
    // answers null and is asked for again. The resolves below them are bound to one tick in 125, about
    // every 2 s: the arbiter's lib_C default object and GameplayStatics are found by walking the whole
    // array, which a miss would pay on every tick at the pump rate.
    if (!g_coinClass) g_coinClass = ue_wrap::object_index::ClassByName(kCoinClassName);
    if (!g_gunClass)  g_gunClass  = ue_wrap::object_index::ClassByName(kGunClassName);
    static uint32_t sResolveN = 0;
    if ((sResolveN++ % 125u) != 0u) return;

    internal::InstallArbiter();   // the HOST half's own resolves, inside this same throttle
    if (!g_finishSpawn) g_finishSpawn = ue_wrap::facts::Resolve(kRowFinishSpawningActor);
    // The collect lane's install runs after the class resolve above (it reads CoinClass) and
    // outside the early return below, so a sale-lane resolve that never lands cannot keep it from
    // installing.
    internal::InstallCollect();

    if (g_installed.load(std::memory_order_acquire)) return;          // sale lane already done
    if (!g_coinClass || !g_gunClass || !g_finishSpawn) return;

    if (!ue_wrap::ufunction_hook::InstallPostHook(g_finishSpawn, &OnFinishSpawnPost)) {
        UE_LOGE("coingun[sale]: FinishSpawningActor POST install FAILED -- the client-coin barrier is "
                "DISABLED, so a client's own coins would survive its shot");
        return;
    }
    g_installed.store(true, std::memory_order_release);
    UE_LOGI("coingun[sale]: installed -- FinishSpawningActor POST. baocoin_C is on the "
            "WorldActor allowlist and prop_coingun_C on the EX-spawn source list.");
}

}  // namespace coop::coingun_sync
