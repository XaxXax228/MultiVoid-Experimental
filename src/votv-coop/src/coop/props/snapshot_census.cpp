// coop/props/snapshot_census.cpp -- see header.

#include "coop/props/snapshot_census.h"
#include "snapshot_census_wire.h"
#include "ue_wrap/engine/world_identity.h"

#include "ue_wrap/actors/prop.h"         // IsChipPile
#include "ue_wrap/core/reflection.h"   // NumObjects / ObjectAt / IsLive / ClassNameOf
#include "ue_wrap/core/log.h"

namespace coop::snapshot_census {

namespace R = ue_wrap::reflection;

namespace {

// CLIENT-side: host live count per chipPile class, for the bracket in progress.
wire::Counts g_hostCensus;
bool g_have = false;

}  // namespace

int BuildHostTail(std::vector<uint8_t>& outTail, int budgetBytes) {
    // INDEPENDENT of the expression path: a raw GUObjectArray walk sees every live actor whether or
    // not it is in the Prop Element registry. The 11:16 root was untracked piles MISSING from the
    // registry -> never expressed; they are still counted here. IsTrashActor is a cheap class-hierarchy
    // test (no per-object string alloc); ClassNameOf runs only for the actual piles and clumps.
    outTail.clear();
    void* const world = ue_wrap::world_identity::CurrentWorld();
    if (!world || budgetBytes < 2) return 0;
    wire::Counts byClass;
    const int32_t n = R::NumObjects();
    for (int32_t i = 0; i < n; ++i) {
        void* o = R::ObjectAt(i);
        if (!o || !R::IsLive(o) || !ue_wrap::prop::IsTrashActor(o)) continue;
        if (ue_wrap::world_identity::WorldOf(o) != world ||
            R::NameStartsWith(R::NameOf(o), L"Default__")) continue;
        ++byClass[R::ClassNameOf(o)];
    }

    const size_t emitted = wire::Encode(byClass, static_cast<size_t>(budgetBytes), outTail);
    UE_LOGI("snapshot_census: host world classes %zu/%zu, encoded %zu/%d bytes",
            emitted, byClass.size(), outTail.size(), budgetBytes);
    if (emitted < byClass.size())
        UE_LOGW("snapshot_census: %zu class(es) omitted by the tail budget",
                byClass.size() - emitted);
    return static_cast<int>(emitted);
}

void SetFromWire(const uint8_t* tail, size_t len) {
    g_have = wire::Decode(tail, len, g_hostCensus);
    if (!g_have) UE_LOGW("snapshot_census: ignoring invalid completeness tail");
    if (g_have) {
        uint32_t top = 0;
        std::wstring topCls;
        for (const auto& [c, v] : g_hostCensus) if (v > top) { top = v; topCls = c; }
        UE_LOGI("snapshot_census: client received host completeness census -- %zu class(es) (top: %u x '%ls')",
                g_hostCensus.size(), top, topCls.c_str());
    }
}

void Reset() {
    g_hostCensus.clear();
    g_have = false;
}

int HostCountForClass(const std::wstring& cls) {
    auto it = g_hostCensus.find(cls);
    return (it == g_hostCensus.end()) ? -1 : static_cast<int>(it->second);
}

bool HasCensus() { return g_have; }

}  // namespace coop::snapshot_census
