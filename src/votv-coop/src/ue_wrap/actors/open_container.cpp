#include "ue_wrap/actors/open_container.h"

#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/sdk_profile.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_set>
#include <unordered_map>

namespace ue_wrap::open_container {
namespace {
namespace R = reflection;
namespace OI = object_index;
namespace E = engine;
constexpr int kMaxItems = 4096;

// Both fields are engine-owned arrays of trivially copyable elements. Reserve before running
// a Blueprint verb so an allocation failure cannot leave a successfully attached prop unlisted.
template<class T> struct Array {
    T* data;
    int32_t num, max;
    bool Valid() const {
        return num >= 0 && num <= kMaxItems && max >= num && (!max || data);
    }
    bool Reserve(int32_t n) {
        if (!Valid() || n < 0 || n > kMaxItems) return false;
        if (n <= max) return true;
        T* next = static_cast<T*>(R::EngineAlloc(sizeof(T) * n));
        if (!next) return false;
        if (num) std::memcpy(next, data, sizeof(T) * num);
        T* old = data;
        data = next;
        max = n;
        if (old) R::EngineFree(old);
        return true;
    }
    void Remove(int32_t at) {
        std::memmove(data + at, data + at + 1, (num - at - 1) * sizeof(T));
        --num;
    }
};

struct Binding { int32_t slot, serial; R::FName function; };
static_assert(sizeof(Binding) == 16 && sizeof(Array<Binding>) == 16);

struct Layout {
    CachedObjRef bowl, prop;
    int32_t items = -1, awoken = -1;
} layout;

int32_t ArrayOffset(void* cls, const wchar_t* name, bool delegate) {
    std::wstring kind;
    int32_t offset = -1;
    if (!R::PropertyOffsetAndClass(cls, name, offset, kind)) return -1;
    if (delegate ? (kind != L"MulticastInlineDelegateProperty" && kind != L"MulticastDelegateProperty")
                 : kind != L"ArrayProperty") return -1;
    for (const auto& field : R::EnumerateStructFields(cls))
        if (field.offset == offset && field.size == sizeof(Array<void*>)) return offset;
    return -1;
}

bool ResolveLayout(void* base) {
    void* propClass = OI::ClassByName(L"prop_C");
    if (!base || !propClass) return false;
    if (!layout.bowl.Is(base) || !layout.prop.Is(propClass)) {
        layout.bowl.Set(base);
        layout.prop.Set(propClass);
        layout.items = ArrayOffset(base, L"itemsInside", false);
        layout.awoken = ArrayOffset(propClass, L"awoken", true);
    }
    return layout.items >= 0 && layout.awoken >= 0;
}

template<class T> Array<T>& Field(void* obj, int32_t offset) {
    return *reinterpret_cast<Array<T>*>(static_cast<char*>(obj) + offset);
}

bool Finite(const FVector& v) { return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z); }

bool Finite(const Member& m) {
    const auto& r = m.relativeRotation;
    return Finite(m.relativeLocation) && std::isfinite(r.Pitch) && std::isfinite(r.Yaw) && std::isfinite(r.Roll);
}

bool ReadVector(void* obj, const wchar_t* name, FVector& out) {
    void* fn = obj ? R::FindDispatchFunctionCached(R::ClassOf(obj),name) : nullptr;
    if (!fn) return false;
    ParamFrame f(fn);
    if (!f.valid() || !Call(obj,f)) return false;
    out = f.Get<FVector>(L"ReturnValue");
    return Finite(out);
}

bool Pose(void* actor, Member& m) {
    void* root = E::RootComponentOf(actor);
    if (!root) return false;
    const char* bytes = static_cast<const char*>(root);
    std::memcpy(&m.relativeLocation, bytes + profile::off::USceneComponent_RelativeLocation, sizeof(FVector));
    std::memcpy(&m.relativeRotation, bytes + profile::off::USceneComponent_RelativeRotation, sizeof(FRotator));
    m.actor = actor;
    return Finite(m);
}

bool SamePose(const Member& cur, const Member& want) {
    const auto& p = want.relativeLocation;
    const auto& r = want.relativeRotation;
    const auto& a = cur.relativeLocation;
    const auto& b = cur.relativeRotation;
    auto angleNear = [](float x,float y) { return std::fabs(std::remainder(x-y,360.f)) <= 0.02f; };
    return std::fabs(p.X-a.X) <= 0.02f && std::fabs(p.Y-a.Y) <= 0.02f && std::fabs(p.Z-a.Z) <= 0.02f &&
        angleNear(r.Pitch,b.Pitch) && angleNear(r.Yaw,b.Yaw) && angleNear(r.Roll,b.Roll);
}

bool SetPose(const Member& want) {
    Member cur{};
    if (!Pose(want.actor,cur)) return false;
    if (SamePose(cur,want)) return true;
    const auto& p = want.relativeLocation;
    const auto& r = want.relativeRotation;
    void* root = E::RootComponentOf(want.actor);
    void* fn = root ? R::FindDispatchFunctionCached(R::ClassOf(root), L"K2_SetRelativeLocationAndRotation") : nullptr;
    if (!fn) return false;
    ParamFrame f(fn);
    return f.valid() && f.Set(L"NewLocation", p) && f.Set(L"NewRotation", r) &&
           f.Set(L"bSweep", false) && f.Set(L"bTeleport", true) && Call(root, f);
}

bool Attach(void* item, void* container) {
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(item), L"K2_AttachToActor");
    if (!fn) return false;
    ParamFrame f(fn);
    // KeepWorld for location, rotation and scale, and weld simulated bodies, as glueInside does.
    return f.valid() && f.Set(L"ParentActor", container) && f.Set(L"LocationRule", uint8_t{1}) &&
        f.Set(L"RotationRule", uint8_t{1}) && f.Set(L"ScaleRule", uint8_t{1}) &&
        f.Set(L"bWeldSimulatedBodies", true) && Call(item,f);
}

int32_t BindingAt(const Array<Binding>& list, const Binding& bind) {
    for (int32_t i=0; i<list.num; ++i) {
        const auto& b = list.data[i];
        if (b.slot == bind.slot && b.serial == bind.serial &&
            b.function.ComparisonIndex == bind.function.ComparisonIndex && b.function.Number == bind.function.Number)
            return i;
    }
    return -1;
}

bool ChangeBinding(void* actor, const Binding& bind, bool add) {
    auto& list = Field<Binding>(actor,layout.awoken);
    if (!list.Valid()) return false;
    int32_t at = BindingAt(list, bind);
    if (at >= 0) {
        if (!add) list.Remove(at);
    } else if (add) {
        if (!list.Reserve(list.num+1)) return false;
        list.data[list.num++] = bind;
    }
    return true;
}

bool NativeMember(void* actor, void* world) {
    return actor && R::IsLive(actor) && prop::IsDescendantOfProp(actor) && world_identity::WorldOf(actor) == world;
}

struct Hands { void* world; std::unordered_set<void*> items; };
void ReadHands(void* ctx, void* pawn, int32_t index) {
    auto& hands = *static_cast<Hands*>(ctx);
    if (!R::IsLiveByIndex(pawn,index) || world_identity::WorldOf(pawn) != hands.world) return;
    E::MainPlayerGrabState state{};
    if (E::ReadMainPlayerGrabState(pawn,state)) {
        if (state.holdingActor) hands.items.insert(state.holdingActor);
        if (state.grabbingActor) hands.items.insert(state.grabbingActor);
    }
}
bool Held(void* actor, void* world) {
    Hands hands{world,{}};
    if (void* player = OI::ClassByName(L"mainPlayer_C")) OI::ForEachInstance(player,ReadHands,&hands);
    return hands.items.count(actor) != 0;
}

struct StampedMember { CachedObjRef actor; Member pose; };
struct Work {
    CachedObjRef vessel;
    uint32_t generation = 0;
    void* world = nullptr;
    Binding bind{};
    std::vector<StampedMember> members;
    std::unordered_set<void*> wanted;
    void* Bowl() const {
        return generation == world_identity::Generation() && world == world_identity::CurrentWorld() ? vessel.Get() : nullptr;
    }
    Array<void*>* Items() const {
        void* b = Bowl();
        if (!b) return nullptr;
        auto& list = Field<void*>(b,layout.items);
        return list.Valid() ? &list : nullptr;
    }
};

// Remember which particular child a Blueprint operation touched until an exact full readback.
// If a callback clears itemsInside and then fails, a later empty snapshot can still detach that
// exact child. A reincarnated vessel or item never inherits the old pointer's entry.
using SavedLinks = std::unordered_map<void*,CachedObjRef>;
struct Tracked { CachedObjRef bowl; SavedLinks links; };
std::unordered_map<void*,Tracked> tracking;
SavedLinks& Links(const Work& work) {
    auto& t=tracking[work.vessel.Raw()];
    if (!t.bowl.Is(work.vessel.Raw())) { t.bowl=work.vessel; t.links.clear(); }
    return t.links;
}

bool BeginWork(void* container, const std::vector<Member>& desired, const Motion* motion, Work& w) {
    if (!Supported(container) || desired.size()>kMaxItems ||
        (motion && (!Finite(motion->linear) || !Finite(motion->angular)))) return false;
    w.vessel.Set(container);
    w.world=world_identity::CurrentWorld();
    w.generation=world_identity::Generation();
    if (!w.world || w.vessel.StampedWorld()!=w.world) return false;
    auto* list=w.Items();
    void* fn=R::FindDispatchFunctionCached(R::ClassOf(container),L"propAwoken");
    if (!list || !fn) return false;
    const auto slot=R::InternalIndexOf(container);
    w.bind={slot,R::AllocateSlotSerial(slot),R::NameOf(fn)};
    if (!w.bind.serial) return false;
    for (const auto& m : desired) {
        if (!NativeMember(m.actor,w.world) || !Finite(m) || !w.wanted.insert(m.actor).second || m.actor==container) return false;
        StampedMember entry{};
        entry.actor.Set(m.actor);
        entry.pose=m;
        w.members.push_back(entry);
    }
    for (auto it=tracking.begin(); it!=tracking.end();)
        if (!it->second.bowl.Alive()) it=tracking.erase(it); else ++it;
    auto& tracked=Links(w);
    for (int32_t i=0;i<list->num;++i) {
        void* a=list->data[i];
        if (NativeMember(a,w.world)) tracked[a].Set(a);
    }
    return true;
}

// The latest release event for a child owns its impulse, including across two vessels. A
// component write is retried only until that component succeeded. A later grab, containment
// or restore invalidates pending writes. The serial/world stamp guards reused UObject slots.
struct Impulse { CachedObjRef bowl,actor; Motion motion; bool linear=false,angular=false; };
std::unordered_map<void*,Impulse> impulses;
void NoteRelease(const Work& w, const CachedObjRef& child, const Motion& motion) {
    auto& entry=impulses[child.Raw()];
    if (entry.actor.Is(child.Raw()) && entry.motion.eventId &&
        (!motion.eventId || static_cast<int32_t>(motion.eventId-entry.motion.eventId)<=0)) return;
    entry={w.vessel,child,motion,true,true};
}
bool FinishReleases(const Work& w) {
    bool complete=true;
    for (auto it=impulses.begin(); it!=impulses.end();) {
        auto& e=it->second;
        void* child=e.actor.Get();
        if (!child || !e.bowl.Alive()) { it=impulses.erase(it); continue; }
        ++it;
        if ((!e.linear && !e.angular) || !e.bowl.Is(w.vessel.Raw())) continue;
        void* parent=nullptr;
        if (!w.Bowl() || !E::GetAttachParentActor(child,parent)) { complete=false; continue; }
        if (w.wanted.count(child) || Held(child,w.world) || (parent && parent != w.vessel.Raw())) {
            e.linear=false; e.angular=false;
            continue;
        }
        if (parent) { complete=false; continue; }
        void* mesh=prop::GetStaticMesh(child);
        if (!mesh || !R::IsLive(mesh)) { complete=false; continue; }
        const auto& v=e.motion.linear;
        const auto& a=e.motion.angular;
        if (e.linear && E::SetComponentLinearVelocity(mesh,v.X,v.Y,v.Z)) e.linear=false;
        if (e.angular) {
            child=e.actor.Get();
            if (!child || !w.Bowl() || Held(child,w.world) ||
                !E::GetAttachParentActor(child,parent) || parent) { e.linear=false; e.angular=false; continue; }
            mesh=prop::GetStaticMesh(child);
            if (mesh && R::IsLive(mesh) && E::SetComponentAngularVelocity(mesh,a.X,a.Y,a.Z)) e.angular=false;
        }
        if (e.linear || e.angular) complete=false;
    }
    return complete;
}

bool RemoveAbsent(const Work& w, const Motion* motion) {
    const SavedLinks old=Links(w);
    for (const auto& pair : old) {
        if (!w.Bowl()) return false;
        void* actor=pair.second.Get();
        if (actor && w.wanted.count(actor)) continue;
        void* parent=nullptr;
        if (actor) {
            if (!E::GetAttachParentActor(actor,parent) || !ChangeBinding(actor,w.bind,false)) return false;
            if (parent==w.vessel.Raw()) {
                const bool held=Held(actor,w.world);
                if (motion && !held) NoteRelease(w,pair.second,*motion);
                if (!held && !prop::CallAwakeUnfreeze(actor)) return false;
                actor=pair.second.Get();
                if (!w.Bowl()) return false;
                if (actor && !E::GetAttachParentActor(actor,parent)) return false;
                if (actor && parent==w.vessel.Raw() && !E::DetachActorFromParent(actor)) return false;
            }
        }
        // Reacquire the header after every native callback that could have cleared or resized it.
        auto* list=w.Items();
        if (!list) return false;
        for (int32_t i=list->num-1;i>=0;--i) {
            void* entry=list->data[i];
            if (!NativeMember(entry,w.world) || (entry==pair.first && pair.second.Is(entry))) list->Remove(i);
        }
        Links(w).erase(pair.first);
    }
    auto* list=w.Items();
    if (!list) return false;
    for (int32_t i=list->num-1;i>=0;--i) {
        void* a=list->data[i];
        if (!NativeMember(a,w.world)) list->Remove(i);
        else if (!w.wanted.count(a)) return false; // a callback introduced another membership; re-scan next tick
    }
    return FinishReleases(w);
}

bool RefreshPickup(const Work& w) {
    void* bowl=w.Bowl();
    void* fn=bowl ? R::FindDispatchFunctionCached(R::ClassOf(bowl),L"checkPickup") : nullptr;
    if (!fn) return false;
    ParamFrame f(fn);
    return f.valid() && Call(bowl,f) && w.Bowl();
}

bool Exact(const Work& w) {
    for (const auto& e : w.members) {
        void* a=e.actor.Get();
        void* parent=nullptr;
        Member actual{};
        if (!w.Bowl() || !a || !E::GetAttachParentActor(a,parent) || parent!=w.vessel.Raw() ||
            !Pose(a,actual) || !SamePose(actual,e.pose)) return false;
    }
    auto* list=w.Items();
    if (!list || list->num!=static_cast<int>(w.members.size())) return false;
    for (size_t i=0;i<w.members.size();++i)
        if (!w.members[i].actor.Is(list->data[i])) return false;
    return true;
}
} // namespace

bool Supported(void* container) {
    if (!container || !R::IsLive(container)) return false;
    void* cls = R::ClassOf(container);
    void* base = OI::ClassByName(L"prop_openContainer_C");
    if (!base || !R::IsDescendantOfAny(cls,&base,1)) return false;
    void* garbage = OI::ClassByName(L"prop_garbageContainer_C");
    if (garbage && R::IsDescendantOfAny(cls,&garbage,1)) return false;
    if (!ResolveLayout(base)) return false;
    // Plain bowl sizes and variants sharing the native membership graph. A subclass which
    // implements its own drop/glue logic needs its own receiver.
    for (const wchar_t* name : {L"doStuff",L"glueInside",L"propAwoken",L"checkPickup",L"ReceiveTick"})
        if (R::FindDispatchFunctionCached(cls,name) != R::FindDispatchFunctionCached(base,name)) return false;
    return true;
}

bool Read(void* container, std::vector<Member>& out) {
    if (!Supported(container)) return false;
    void* world = world_identity::CurrentWorld();
    if (!world || world_identity::WorldOf(container) != world) return false;
    auto& list = Field<void*>(container, layout.items);
    if (!list.Valid()) return false;
    std::vector<Member> seen;
    std::unordered_set<void*> unique;
    for (int32_t i=0; i<list.num; ++i) {
        void* actor = list.data[i];
        if (!NativeMember(actor,world) || !unique.insert(actor).second) continue;
        void* parent = nullptr;
        if (!E::GetAttachParentActor(actor,parent)) return false;
        if (parent != container) continue;
        Member m{};
        if (!Pose(actor,m)) return false;
        seen.push_back(m);
    }
    out.swap(seen);
    return true;
}

bool Matches(void* container, const std::vector<Member>& desired) {
    std::vector<Member> current;
    if (!Read(container,current) || current.size() != desired.size() ||
        Field<void*>(container,layout.items).num != static_cast<int32_t>(desired.size())) return false;
    for (size_t i = 0; i < current.size(); ++i)
        if (current[i].actor != desired[i].actor || !SamePose(current[i],desired[i])) return false;
    return true;
}

bool ReadMotion(void* container, Motion& out) {
    if (!Supported(container)) return false;
    void* mesh = prop::GetStaticMesh(container);
    Motion motion{};
    if (!mesh || !R::IsLive(mesh) || !ReadVector(container,L"GetVelocity",motion.linear) ||
        !ReadVector(mesh,L"GetPhysicsAngularVelocityInDegrees",motion.angular)) return false;
    out = motion;
    return true;
}

bool ReleaseAbsent(void* container, const std::vector<Member>& desired, const Motion* motion) {
    Work w;
    return BeginWork(container,desired,motion,w) && RemoveAbsent(w,motion) && RefreshPickup(w);
}

bool Apply(void* container, const std::vector<Member>& desired, const Motion* motion) {
    Work w;
    if (!BeginWork(container,desired,motion,w) || !RemoveAbsent(w,motion)) return false;
    std::unordered_set<void*> ancestors;
    for (void* a=w.Bowl();a;) {
        if (!ancestors.insert(a).second || !E::GetAttachParentActor(a,a)) return false;
    }
    for (const auto& e : w.members) {
        void* a=e.actor.Get();
        void* parent=nullptr;
        if (!a || !w.Bowl() || ancestors.count(a) || Held(a,w.world) ||
            !E::GetAttachParentActor(a,parent) || (parent && parent!=container)) return false;
        Links(w)[a]=e.actor;
        if (!parent || !prop::IsFrozen(a) || prop::IsStatic(a) || prop::IsSleeping(a)) {
            if (!prop::CallSetPropProps(a,false,true,false,false)) return false;
            a=e.actor.Get();
            if (!w.Bowl() || !a || Held(a,w.world) || !E::GetAttachParentActor(a,parent) ||
                (parent && parent!=container)) return false;
        }
        if (!parent && !Attach(a,container)) {
            a=e.actor.Get();
            if (w.Bowl() && a && !Held(a,w.world) && E::GetAttachParentActor(a,parent) && !parent)
                prop::CallAwakeUnfreeze(a);
            return false;
        }
        a=e.actor.Get();
        if (!w.Bowl() || !a || !E::GetAttachParentActor(a,parent) || parent!=container ||
            !ChangeBinding(a,w.bind,true) || !SetPose(e.pose)) return false;
    }
    // Complete all mutating verbs first. Acquire and reserve the actual current header once, then
    // fill it without calling out. Do not lose a real child that appeared during a callback.
    auto* list=w.Items();
    if (!list) return false;
    for (int32_t i=0;i<list->num;++i)
        if (NativeMember(list->data[i],w.world) && !w.wanted.count(list->data[i])) return false;
    std::vector<void*> live;
    live.reserve(w.members.size());
    for (const auto& e:w.members) {
        void* a=e.actor.Get();
        void* parent=nullptr;
        if (!a || !E::GetAttachParentActor(a,parent) || parent!=container) return false;
        live.push_back(a);
    }
    list=w.Items();
    if (!list || !list->Reserve(static_cast<int32_t>(live.size()))) return false;
    if (!live.empty()) std::memcpy(list->data,live.data(),sizeof(void*)*live.size());
    list->num=static_cast<int32_t>(live.size());
    if (!RefreshPickup(w) || !Exact(w)) return false;
    tracking.erase(container);
    return true;
}

} // namespace ue_wrap::open_container
