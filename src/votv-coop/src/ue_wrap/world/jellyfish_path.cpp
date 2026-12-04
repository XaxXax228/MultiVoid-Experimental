// ue_wrap/world/jellyfish_path.cpp -- see ue_wrap/world/jellyfish_path.h.

#include "ue_wrap/world/jellyfish_path.h"

#include "ue_wrap/core/call.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/world_instances.h"
#include "ue_wrap/world/world_singleton.h"

#include <cstdint>
#include <cmath>

namespace ue_wrap::jellyfish_path {
namespace {

namespace R = reflection;

// The path's fields. Their places are the class's layout, the same in every world, so each is found once;
// the path itself is looked up per call, a new world bringing a new one.
int32_t g_activeOff = -2;  // isActive; -2 not asked yet, -1 did not resolve
uint8_t g_activeMask = 0;
int32_t g_fishesOff = -2;  // fishes, a TArray<jellyfish_C*>

}  // namespace

void* Path() { return world_singleton::Find(L"jellyfishPath_C"); }

bool ReadEnd(FVector& end) {
    void* path = Path();
    const int offset = path ? R::FindPropertyOffset(R::ClassOf(path), L"Spline") : -1;
    if (offset < 0) return false;
    void* spline = *reinterpret_cast<void**>(static_cast<uint8_t*>(path) + offset);
    if (!R::IsLive(spline)) return false;
    void* cls = R::ClassOf(spline);
    ParamFrame count(R::FindDispatchFunctionCached(cls, L"GetNumberOfSplinePoints"));
    int32_t points = 0;
    if (!count.valid() || !Call(spline, count) || !count.GetRaw(L"ReturnValue", &points, sizeof(points)) || points < 2) return false;
    // The cooked graph passes the point count here; the native spline clamps it to the final point.
    ParamFrame at(R::FindDispatchFunctionCached(cls, L"GetLocationAtSplinePoint"));
    return at.valid() && at.Set<int32_t>(L"PointIndex", points) && at.Set<uint8_t>(L"CoordinateSpace", 1) &&
        Call(spline, at) && at.GetRaw(L"ReturnValue", &end, sizeof(end)) &&
        std::isfinite(end.X) && std::isfinite(end.Y) && std::isfinite(end.Z);
}

bool CallSpawn() {
    void* path = Path();
    void* fn = path ? R::FindDispatchFunctionCached(R::ClassOf(path), L"spawn") : nullptr;
    if (!fn) return false;
    ParamFrame f(fn);
    if (!f.valid()) return false;
    return Call(path, f);
}

bool ReadActive(bool& active) {
    void* path = Path();
    if (!path) return false;
    if (g_activeOff == -2) {
        int32_t off = -1;
        g_activeOff = R::FindBoolProperty(R::ClassOf(path), L"isActive", off, g_activeMask) ? off : -1;
        if (g_activeOff < 0) UE_LOGW("jellyfish_path: jellyfishPath_C.isActive did not resolve -- a run cannot be read");
    }
    if (g_activeOff < 0) return false;
    active = (*(reinterpret_cast<const uint8_t*>(path) + g_activeOff) & g_activeMask) != 0;
    return true;
}

bool ReadListed(int& listed) {
    void* path = Path();
    if (!path) return false;
    if (g_fishesOff == -2) {
        g_fishesOff = R::FindPropertyOffset(R::ClassOf(path), L"fishes");
        if (g_fishesOff < 0) UE_LOGW("jellyfish_path: jellyfishPath_C.fishes did not resolve -- its list cannot be read");
    }
    if (g_fishesOff < 0) return false;
    // A TArray is {data, num, max}: the count sits after the data pointer.
    listed = *reinterpret_cast<const int32_t*>(reinterpret_cast<const char*>(path) + g_fishesOff + sizeof(void*));
    return true;
}

int ForEachFish(FishFn fn, void* ctx) {
    void* cls = object_index::ClassByName(L"jellyfish_C");
    if (!cls) return 0;
    struct Walk { FishFn fn; void* ctx; void* world; int n; } walk{fn, ctx, world_identity::CurrentWorld(), 0};
    object_index::ForEachInstance(cls, [](void* c, void* obj, int32_t index) {
        Walk& w = *static_cast<Walk*>(c);
        if (!world_instances::IsTakeable(obj, index, true, w.world)) return;
        FVector at{};
        if (!engine::TryGetActorLocation(obj, at)) return;
        ++w.n;
        if (w.fn) w.fn(w.ctx, obj, at);
    }, &walk);
    return walk.n;
}

}  // namespace ue_wrap::jellyfish_path
