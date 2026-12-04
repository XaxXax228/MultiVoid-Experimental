// The rod record carries its bait's row name. During normal play the rod also copies
// three values from that bait actor. Restore those values after the native record load.
#include "coop/items/fishing_bait.h"
#include "coop/net/net_clock.h"

#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/world/votv_lib.h"

#include <algorithm>
#include <cstring>
#include <deque>

namespace coop::fishing_bait {
namespace {
namespace R = ue_wrap::reflection;
namespace S = ue_wrap::script_gate;
UE_FACT_FN(kLoadRod, "fishing_bait", L"prop_fishingRod_C", L"loadData", Declared);
constexpr int kWatch = 0x46424149;
bool g_active = false, g_watched = false;
ue_wrap::CachedObjRef g_default;
R::InstanceOffset g_name{L"bait"}, g_rodLuck{L"luck"}, g_rodEat{L"eat"}, g_rodLure{L"lure"};
R::InstanceOffset g_exponent{L"exponent"}, g_eat{L"eat"}, g_lure{L"lure"};

void* DefaultFor(void* cls) {
    if (!cls) return nullptr;
    void* current = g_default.Get();
    if (current && R::ClassOf(current) == cls) return current;
    const auto name = R::ToString(R::NameOf(cls));
    void* def = R::FindClassDefaultObject(name.c_str());
    if (!def || R::ClassOf(def) != cls) return nullptr;
    g_default.Set(def);
    return def;
}

struct Pending {
    ue_wrap::CachedObjRef rod;
    R::FName key{}, bait{};
};
std::deque<Pending> g_pending;
uint64_t g_nextRetry = 0;

bool SameName(R::FName a, R::FName b) {
    return a.ComparisonIndex == b.ComparisonIndex && a.Number == b.Number;
}

bool ReadBait(uint8_t* rod, R::FName& bait) {
    const auto off = g_name.Of(rod);
    if (off < 0) return false;
    std::memcpy(&bait, rod + off, sizeof(bait));
    return true;
}

bool Restore(uint8_t* rod, R::FName bait) {
    // Empty rods use the native rod defaults as well, including when loadData is
    // called to reuse an instance which previously held a different bait.
    void* cls = R::ClassOf(rod);
    if (bait.ComparisonIndex) {
        ue_wrap::votv_lib::PropObject row;
        if (!ue_wrap::votv_lib::PropToObject(bait, rod, row) || !row.objectClass) return false;
        void* base = ue_wrap::object_index::ClassByName(L"prop_fishbait_C");
        if (!base) return false;
        if (!ue_wrap::prop::WalksToBase(row.objectClass, base)) return true;
        cls = row.objectClass;
    }
    void* obj = DefaultFor(cls);
    if (!obj) return false;
    const auto* defaults = static_cast<const uint8_t*>(obj);
    const auto srcLuck = bait.ComparisonIndex ? g_exponent.Of(obj) : g_rodLuck.Of(obj);
    const auto srcEat = g_eat.Of(obj), srcLure = g_lure.Of(obj);
    const auto dstLuck = g_rodLuck.Of(rod), dstEat = g_rodEat.Of(rod), dstLure = g_rodLure.Of(rod);
    if (srcLuck < 0 || srcEat < 0 || srcLure < 0 || dstLuck < 0 || dstEat < 0 || dstLure < 0) return false;
    std::memcpy(rod + dstLuck, defaults + srcLuck, sizeof(float));
    std::memcpy(rod + dstEat, defaults + srcEat, sizeof(float));
    std::memcpy(rod + dstLure, defaults + srcLure, sizeof(float));
    return true;
}

void Loaded(const S::Call& call) {
    if (!g_active) return;
    auto* rod = static_cast<uint8_t*>(call.object);
    auto previous = std::find_if(g_pending.begin(), g_pending.end(),
        [rod](const Pending& p) { return p.rod.Is(rod); });
    if (previous != g_pending.end()) g_pending.erase(previous);
    R::FName bait{};
    if (!ReadBait(rod, bait) || Restore(rod, bait)) return;
    Pending pending;
    pending.rod.Set(rod);
    pending.key = ue_wrap::prop::GetKey(rod);
    pending.bait = bait;
    g_pending.push_back(pending);
}
}  // namespace

void Install() {
    g_active = true;
    if (!g_watched) g_watched = S::WatchName(kLoadRod, kWatch, nullptr, &Loaded);
}

void Tick() {
    if (g_pending.empty()) return;
    const auto now = net::NowMs();
    if (now < g_nextRetry) return;
    g_nextRetry = now + 250;
    // A loading level can restore many rods in one frame. Spread retries across ticks.
    const auto work = std::min<size_t>(8, g_pending.size());
    for (size_t i = 0; i < work; ++i) {
        auto pending = g_pending.front();
        g_pending.pop_front();
        auto* rod = static_cast<uint8_t*>(pending.rod.Get());
        R::FName bait{};
        if (!rod || !SameName(ue_wrap::prop::GetKey(rod), pending.key) ||
            !ReadBait(rod, bait) || !SameName(bait, pending.bait)) continue;
        if (!Restore(rod, bait)) g_pending.push_back(pending);
    }
}

void Reset() {
    g_active = false;
    g_pending.clear();
    g_nextRetry = 0;
    g_default.Reset();
}
}  // namespace coop::fishing_bait
