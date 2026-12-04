#include "coop/world/treehouse_sync.h"
#include "coop/world/world_actor_sync.h"
#include "coop/element/registry.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/engine/engine_mainplayer.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/world_singleton.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cwchar>

namespace coop::treehouse_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
namespace W = ue_wrap::world_identity;
namespace OI = ue_wrap::object_index;
namespace SG = ue_wrap::script_gate;
UE_FACT_FN(kRowTreehouseSetStage, "treehouse_sync", L"treehouse_C", L"setStage", Declared);
UE_FACT_FN(kRowTreehouseCampfireUpdate, "treehouse_sync", L"campfire_C", L"upd", Declared);
using Ref = ue_wrap::CachedObjRef;
constexpr uint32_t kCue = 51;
constexpr const wchar_t* kMeshNames[] = {nullptr, L"treehouse_stage_0", L"treehouse_stage_1", L"treehouse_stage_2",
    L"treehouse_stage_3", L"treehouse_stage_4", L"treehouse_prot"};
constexpr const wchar_t* kGroups[] = {L"s1", L"s2", L"s3", L"s4", L"s5", L"s6"};
constexpr const wchar_t* kBarriers[] = {L"windowWall1", L"windowWall2", L"windowWall3", L"windowWall4", L"door", L"roof"};
// The cooked untitled_1 trigger chain names these exact actors. Other placed campfires have their own state.
Ref g_house, g_fire, g_assets[7];
Ref g_partsOwner, g_members[15];
coop::net::Session* g_session = nullptr;
View g_sent{}, g_target{};
bool g_haveSent = false, g_haveTarget = false, g_gateInstalled = false;
uint32_t g_revision = 0, g_seen = 0, g_world = 0;
std::chrono::steady_clock::time_point g_next{}, g_refresh{};

bool Same(const View& a, const View& b) { return a.stage == b.stage && a.visuals == b.visuals && a.collision == b.collision; }

SG::Verdict OnLocalStage(const SG::Call& call) {
    if (!g_session || !g_session->connected() || g_session->role() != coop::net::Role::Client)
        return SG::Verdict::Run;
    void* world = W::CurrentWorld();
    if (world && W::CurrentWorldKind() == W::WorldKind::Gameplay && W::WorldOf(call.object) == world &&
        (g_house.Is(call.object) || R::NameEquals(R::NameOf(call.object), L"treehouse_prot_5") ||
         ue_wrap::prop::GetActorSaveKeyString(call.object) == L"treehouse")) return SG::Verdict::Cancel;
    return SG::Verdict::Run;
}

void* Placed(Ref& cache, const wchar_t* cls, const wchar_t* name) {
    void* world = W::CurrentWorld();
    if (!world || W::CurrentWorldKind() != W::WorldKind::Gameplay) return nullptr;
    if (void* live = cache.Get()) if (cache.StampedWorld() == world) return live;
    const wchar_t* key = &cache == &g_house ? L"treehouse" : L"campfire";
    struct Search { void* world; const wchar_t* name; const wchar_t* key; void* hit; int matches; } s{world, name, key, nullptr, 0};
    if (void* c = OI::ClassByName(cls)) OI::ForEachInstance(c, [](void* ctx, void* obj, int32_t idx) {
        auto& s = *static_cast<Search*>(ctx);
        if (!(R::SlotFlags(idx) & (R::slot_flags::Dying | R::slot_flags::NotYetReadable)) &&
            W::WorldOf(obj) == s.world && (R::NameEquals(R::NameOf(obj), s.name) ||
            ue_wrap::prop::GetActorSaveKeyString(obj) == s.key)) { s.hit = obj; ++s.matches; }
    }, &s);
    if (s.matches != 1) return nullptr;
    cache.Set(s.hit);
    return s.hit;
}

void* Member(void* owner, const wchar_t* name) {
    if (!owner) return nullptr;
    const int off = R::FindPropertyOffset(R::ClassOf(owner), name);
    if (off < 0) return nullptr;
    void* object = *reinterpret_cast<void**>(static_cast<uint8_t*>(owner) + off);
    return object && R::IsLive(object) ? object : nullptr;
}

// runEvent(treehouse_0) follows the eventer's configured interface to the begin-build trigger.
// The cooked trigger stores an array of actor pointers, in which exactly one treehouse and one
// campfire receive the stage-1 trigger. Follow the live links even if the loaded actor was renamed.
void BindTriggerTargets() {
    if (g_house.Get() && g_fire.Get()) return;
    void* world = W::CurrentWorld();
    void* eventer = Member(ue_wrap::world_singleton::Gamemode(),L"eventer");
    void* trigger = Member(eventer,L"event_treehouse_0");
    if (!trigger || W::WorldOf(trigger) != world) return;
    static R::InstanceOffset targets(L"objects");
    const int off = targets.Of(trigger);
    if (off < 0) return;
    struct Array { void** data; int32_t num, max; };
    const auto& list = *reinterpret_cast<const Array*>(static_cast<uint8_t*>(trigger)+off);
    if (!list.data || list.num != 4 || list.max < list.num) return;
    void* house=nullptr; void* fire=nullptr;
    for (int i=0; i<list.num; ++i) {
        void* obj=list.data[i];
        if (!obj || !R::IsLive(obj) || W::WorldOf(obj)!=world) continue;
        if (R::NameEquals(R::NameOf(R::ClassOf(obj)),L"treehouse_C")) { if (house) return; house=obj; }
        if (R::NameEquals(R::NameOf(R::ClassOf(obj)),L"campfire_C")) { if (fire) return; fire=obj; }
    }
    if (house) g_house.Set(house);
    if (fire) g_fire.Set(fire);
}

bool Bit(void* obj, const wchar_t* field, bool& value, bool write = false) {
    struct Field { Ref ownerClass; int32_t offset = -1; uint8_t mask = 0; };
    static Field visibility, campfire;
    const bool visible = std::wcscmp(field, L"bVisible") == 0;
    auto& f = visible ? visibility : campfire;
    void* cls = visible ? OI::ClassByName(L"SceneComponent") : R::ClassOf(obj);
    if (!cls) return false;
    if (!f.ownerClass.Is(cls)) {
        if (!R::FindBoolProperty(cls, field, f.offset, f.mask)) return false;
        f.ownerClass.Set(cls);
    }
    auto& b = *(static_cast<uint8_t*>(obj) + f.offset);
    if (write) b = value ? b | f.mask : b & ~f.mask;
    else value = (b & f.mask) != 0;
    return true;
}

struct Parts {
    void* owner; void* fire; void* ss; void* house; void* dyn;
    std::array<void*, 6> groups{}, barriers{};
    int* stage = nullptr;
};
bool Resolve(Parts& p) {
    BindTriggerTargets();
    p.owner = Placed(g_house, L"treehouse_C", L"treehouse_prot_5");
    p.fire = Placed(g_fire, L"campfire_C", L"campfire_2");
    if (!p.owner || !p.fire) return false;
    static R::InstanceOffset stageOffset(L"stage");
    const int off = stageOffset.Of(p.owner);
    if (off < 0) return false;
    p.stage = reinterpret_cast<int*>(static_cast<uint8_t*>(p.owner) + off);
    if (!g_partsOwner.Is(p.owner)) {
        for (auto& member : g_members) member.Reset();
        g_partsOwner.Set(p.owner);
    }
    auto lookup = [&](int n, const wchar_t* name) {
        if (void* component = g_members[n].Get()) return component;
        void* component = Member(p.owner, name);
        g_members[n].Set(component);
        return component;
    };
    p.ss = lookup(0, L"ss"); p.house = lookup(1, L"house"); p.dyn = lookup(2, L"dyn");
    if (!p.ss || !p.house || !p.dyn) return false;
    for (int i = 0; i < 6; ++i) {
        p.groups[i] = lookup(3 + i, kGroups[i]); p.barriers[i] = lookup(9 + i, kBarriers[i]);
        if (!p.groups[i] || !p.barriers[i]) return false;
    }
    return true;
}

int MeshOf(void* comp) {
    static R::InstanceOffset meshOffset(L"StaticMesh");
    const int off = meshOffset.Of(comp);
    if (off < 0) return -1;
    void* mesh = *reinterpret_cast<void**>(static_cast<uint8_t*>(comp) + off);
    if (!mesh) return 0;
    if (!R::IsLive(mesh)) return -1;
    for (int i = 1; i <= 6; ++i) if (g_assets[i].Is(mesh)) return i;
    for (int i = 1; i <= 6; ++i) if (R::NameEquals(R::NameOf(mesh), kMeshNames[i])) {
        if (!g_assets[i].Is(mesh)) g_assets[i].Set(mesh);
        return i;
    }
    return -1;
}

bool Read(const Parts& p, View& v) {
    v = {};
    const int house = MeshOf(p.house), dyn = MeshOf(p.dyn);
    v.stage = *p.stage;
    if (v.stage < 0 || v.stage > 6 || house < 0 || dyn < 0) return false;
    // Integer bit fields fit exactly in the two 24-bit float mantissas on this existing message.
    v.visuals = house | (dyn << 3);
    bool value = false;
    if (!Bit(p.house, L"bVisible", value)) return false;
    v.visuals |= unsigned(value) << 6;
    if (!Bit(p.ss, L"bVisible", value)) return false;
    v.visuals |= unsigned(value) << 7;
    for (int i = 0; i < 6; ++i) {
        if (!Bit(p.groups[i], L"bVisible", value)) return false;
        v.visuals |= unsigned(value) << (8 + i);
        if (!Bit(p.barriers[i], L"bVisible", value)) return false;
        const int coll = E::GetComponentCollisionEnabled(p.barriers[i]);
        if (coll < 0 || coll > 3) return false;
        v.collision |= (unsigned(coll) | unsigned(value) << 2) << (i * 3);
    }
    if (!Bit(p.fire, L"active", value)) return false;
    v.visuals |= unsigned(value) << 14;
    return true;
}

bool PutMesh(void* comp, unsigned id) {
    if (!id) return E::ClearStaticMesh(comp);
    void* mesh = g_assets[id].Get();
    if (!mesh) {
        mesh = R::FindObject(kMeshNames[id], L"StaticMesh");  // a hard reference of the loaded treehouse class
        if (mesh) g_assets[id].Set(mesh);
    }
    return mesh && E::SetStaticMesh(comp, mesh);
}

void Apply(const Parts& p, const View& from, const View& to) {
    // setStage(false,false) still despawns and clears spawnedStuff. These are only the rendering
    // and collision writes that the host actually made. A pending build can have a new stage
    // while still showing the old geometry because the host player is looking at the site.
    *p.stage = to.stage;
    const auto diff = from.visuals ^ to.visuals;
    if (diff & 7u) PutMesh(p.house, to.visuals & 7u);
    if (diff & 56u) PutMesh(p.dyn, (to.visuals >> 3) & 7u);
    if (diff & 64u) E::SetSceneComponentVisibility(p.house, (to.visuals & 64u) != 0, false);
    if (diff & 0x3f80u) {
        E::SetSceneComponentVisibility(p.ss, (to.visuals & 128u) != 0, true);
        for (int i = 0; i < 6; ++i)
            E::SetSceneComponentVisibility(p.groups[i], (to.visuals & (1u << (8 + i))) != 0, true);
    }
    for (int i = 0; i < 6; ++i) {
        const unsigned a = (from.collision >> (3*i)) & 7u, b = (to.collision >> (3*i)) & 7u;
        if ((diff & 0x3f80u) || ((a ^ b) & 4u)) E::SetSceneComponentVisibility(p.barriers[i], (b & 4u) != 0, false);
        if ((a ^ b) & 3u) E::SetComponentCollisionEnabled(p.barriers[i], b & 3u);
    }
    if (diff & (1u << 14)) {
        bool active = (to.visuals & (1u << 14)) != 0;
        void* fn = ue_wrap::facts::Resolve(kRowTreehouseCampfireUpdate).Fn();
        if (fn && Bit(p.fire, L"active", active, true)) {
            ue_wrap::ParamFrame frame(fn);
            if (!frame.valid() || !ue_wrap::Call(p.fire, frame)) {
                active = !active; Bit(p.fire, L"active", active, true);
            }
        }
    }
}

void World() {
    (void)W::CurrentWorld();
    if (g_world == W::Generation()) return;
    g_world = W::Generation(); g_haveSent = g_haveTarget = false; g_seen = 0;
    g_house.Reset(); g_fire.Reset(); g_next = {};
}
bool Send(int slot, const View& v) {
    const coop::net::EventCuePayload wire{kCue, float(v.stage), float(v.visuals), float(v.collision), g_revision};
    return slot < 0 ? g_session->SendReliable(coop::net::ReliableKind::EventCue, &wire, sizeof(wire))
                    : g_session->SendReliableToSlot(slot, coop::net::ReliableKind::EventCue, &wire, sizeof(wire));
}
}  // namespace

bool Inspect(View& out, int* ownedSpawnerCount) {
    Parts p{};
    const bool resolved = Resolve(p);
    if (!resolved || !Read(p,out)) {
        static std::chrono::steady_clock::time_point nextReport;
        const auto now=std::chrono::steady_clock::now();
        if (ownedSpawnerCount && now>=nextReport) {
            nextReport=now+std::chrono::seconds(5);
            UE_LOGW("treehouse: read unavailable world=%p kind=%d resolved=%d house=%p fire=%p ss=%p geometry=%p dyn=%p stage=%d mesh=%d/%d",
                W::CurrentWorld(),int(W::CurrentWorldKind()),int(resolved),p.owner,p.fire,p.ss,p.house,p.dyn,
                p.stage ? *p.stage : -1,p.house ? MeshOf(p.house) : -2,p.dyn ? MeshOf(p.dyn) : -2);
        }
        return false;
    }
    if (ownedSpawnerCount) {
        const int off = R::FindPropertyOffset(R::ClassOf(p.owner), L"spawnedStuff");
        if (off < 0) return false;
        const auto* array = static_cast<const uint8_t*>(p.owner) + off;
        *ownedSpawnerCount = *reinterpret_cast<const int32_t*>(array + sizeof(void*));
    }
    return true;
}
bool OwnedPropIds(std::vector<uint32_t>& ids, unsigned& withoutId) {
    ids.clear(); withoutId = 0;
    void* house = Placed(g_house, L"treehouse_C", L"treehouse_prot_5");
    if (!house) return false;
    static R::InstanceOffset listOffset(L"spawnedStuff");
    const int off = listOffset.Of(house);
    if (off < 0) return false;
    struct List { void** data; int32_t num, max; };
    const auto& list = *reinterpret_cast<const List*>(static_cast<uint8_t*>(house) + off);
    if (list.num < 0 || list.num > 1024 || list.max < list.num || (list.num && !list.data)) return false;
    for (int i = 0; i < list.num; ++i) {
        void* spawner = list.data[i];
        if (!spawner || !R::IsLive(spawner) || W::WorldOf(spawner) != W::CurrentWorld()) continue;
        void* actor = Member(spawner, L"actor");
        if (!actor || !ue_wrap::prop::IsDescendantOfProp(actor)) continue;
        const auto id = coop::element::Registry::Get().EidForActor(actor);
        if (coop::element::Registry::IsAllowedHostAllocatedEid(id)) ids.push_back(id);
        else ++withoutId;
    }
    return true;
}
std::string Describe(const View& v) {
    return std::to_string(v.stage) + "/" + std::to_string(v.visuals) + "/" + std::to_string(v.collision);
}

int ArrowKeyIndex(const std::wstring& key) {
    if (key == L"wa1_treehouse") return 0;
    if (key == L"wa2_treehouse") return 1;
    return -1;
}

struct ArrowActor { Ref ref; int index; };
static std::vector<ArrowActor> SiteArrows() {
    std::vector<ArrowActor> arrows;
    if (!W::CurrentWorld() || W::CurrentWorldKind()!=W::WorldKind::Gameplay) return arrows;
    if (void* cls=OI::ClassByName(kArrowClass)) OI::ForEachInstance(cls,[](void* list,void* obj,int32_t idx) {
        if (R::SlotFlags(idx) & (R::slot_flags::Dying | R::slot_flags::NotYetReadable)) return;
        if (W::WorldOf(obj)!=W::CurrentWorld()) return;
        const int i=ArrowKeyIndex(ue_wrap::prop::GetActorSaveKeyString(obj));
        if (i>=0) {
            auto& found=*static_cast<std::vector<ArrowActor>*>(list);
            found.push_back({{},i}); found.back().ref.Set(obj);
        }
    },&arrows);
    return arrows;
}
void EnrollArrows() {
    for(auto& arrow : SiteArrows()) if (void* actor=arrow.ref.Get())
        if (coop::element::Registry::Get().EidForActor(actor)==coop::element::kInvalidId)
            coop::world_actor_sync::HostEnrollExSpawn(actor);
}
bool ArrowIds(unsigned (&ids)[2]) {
    ids[0]=ids[1]=coop::element::kInvalidId;
    bool found[2]{};
    for(auto& arrow : SiteArrows()) if(void* actor=arrow.ref.Get()) {
        if (found[arrow.index]) return false;
        found[arrow.index]=true;
        ids[arrow.index]=coop::element::Registry::Get().EidForActor(actor);
    }
    return true;
}

void Install(coop::net::Session* session) {
    g_session = session; World();
    if (!session || !session->connected()) return;
    const auto now = std::chrono::steady_clock::now();
    if (now < g_next) return;
    g_next = now + std::chrono::seconds(1);
    if (session->role() == coop::net::Role::Client && !g_gateInstalled)
        g_gateInstalled = SG::WatchName(kRowTreehouseSetStage, 0x54524853, &OnLocalStage, nullptr);
    if (session->role() == coop::net::Role::Host) {
        if (!session->AnyWorldReadyPeer()) return;
        EnrollArrows();
        View actual{};
        if (Inspect(actual) && (!g_haveSent || !Same(actual, g_sent) || now >= g_refresh)) {
            if (!++g_revision) ++g_revision;
            if (Send(-1, actual)) { g_sent = actual; g_haveSent = true; g_refresh = now + std::chrono::seconds(15); }
        }
    } else if (g_haveTarget) {
        Parts p{}; View actual{};
        if (Resolve(p) && Read(p,actual)) {
            if (!Same(actual, g_target)) Apply(p, actual, g_target);
            else g_next = now + std::chrono::seconds(4);
        }
    }
}
void OnJoin(int slot) {
    if (!g_session || g_session->role() != coop::net::Role::Host) return;
    World(); View actual{};
    if (!Inspect(actual)) return;
    if (!g_haveSent || !Same(actual,g_sent)) {
        if (!++g_revision) ++g_revision;
        if (Send(-1, actual)) { g_sent = actual; g_haveSent = true; }
    }
    Send(slot, actual);
}
bool OnCue(const coop::net::EventCuePayload& p) {
    if (p.cueId != kCue) return false;
    if (!g_session || !g_session->connected() || g_session->role() != coop::net::Role::Client || !p.occurrence) return true;
    if (!(p.x >= 0 && p.x <= 6 && p.y >= 0 && p.y <= 32767 && p.z >= 0 && p.z <= 262143) ||
        std::trunc(p.x) != p.x || std::trunc(p.y) != p.y || std::trunc(p.z) != p.z) return true;
    View v{int(p.x), uint32_t(p.y), uint32_t(p.z)};
    if ((v.visuals & 7u) == 7u || ((v.visuals >> 3) & 7u) == 7u) return true;
    World();
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay || (g_seen && int32_t(p.occurrence - g_seen) <= 0)) return true;
    g_seen = p.occurrence; g_target = v; g_haveTarget = true; g_next = {};
    return true;
}
void Reset() {
    g_session = nullptr; g_seen = g_revision = 0; g_haveTarget = g_haveSent = false;
    g_house.Reset(); g_fire.Reset(); g_next = {};
}
}
