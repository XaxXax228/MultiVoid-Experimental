#include "coop/interactables/build_wall_requests.h"
#include "coop/interactables/build_wall_request_wire.h"
#include "coop/element/intent_authority.h"
#include "coop/element/registry.h"
#include "coop/net/intent_bucket.h"
#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/net/wire_key_util.h"
#include "coop/player/hand_item.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/props/prop_key_index.h"
#include "coop/props/prop_synth_key.h"
#include "coop/props/remote_prop.h"
#include "coop/session/net_pump.h"
#include "ue_wrap/actors/build_wall.h"
#include "ue_wrap/actors/container_box.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/core/ufunction_hook.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_mainplayer.h"
#include "ue_wrap/engine/world_identity.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <vector>

namespace coop::build_wall_requests {
namespace {
namespace B = ue_wrap::build_wall;
namespace E = ue_wrap::engine;
namespace R = ue_wrap::reflection;
namespace S = ue_wrap::script_gate;
namespace W = ue_wrap::world_identity;
namespace H = ue_wrap::ufunction_hook;
UE_FACT_FN(kPlace,"build_wall_requests",L"prop_wallbuilder_C",L"addWall",Declared);
UE_FACT_FN(kOverlap,"build_wall_requests",L"customWall_unfinished_C",L"BndEvt__customWall_unfinished_overlap_K2Node_ComponentBoundEvent_1_ComponentBeginOverlapSignature__DelegateSignature",Declared);
UE_FACT_FN(kDestroy,"build_wall_requests",L"Actor",L"K2_DestroyActor",Declared);
constexpr int kTag=0x57425251;
constexpr auto kKind=net::ReliableKind::WallBuildRequest;
net::Session* session=nullptr;
uint32_t world=0, sequence=0;
uint64_t nextTick=0;
bool watching=false, destroyInstalled=false;
R::ParamOffset otherParam{L"OtherActor"};
struct Contact {
    ue_wrap::CachedObjRef wall, item;
    uint64_t until=0;
    bool sent=false;
};
std::vector<Contact> contacts;
struct Pending {
    wire::Header header{};
    B::Placement placement{};
    std::wstring wall, item;
    uint32_t eid=0;
    uint64_t until=0;
};
struct Peer {
    net::IntentBucket budget;
    uint32_t last=0;
    std::vector<Pending> waiting;
};
std::array<Peer,net::kMaxPeers> peers;
bool Guest() { return session && session->connected() && session->role()==net::Role::Client; }
void Refresh() {
    const auto now=W::Generation();
    if (world==now) return;
    contacts.clear();
    for (auto& peer:peers) peer={};
    nextTick=0;
    world=now;
}
bool CanEncode(const std::wstring& name, net::WireKey& dest) {
    if (name.empty() || name==L"None" || name.size()>sizeof(dest.data)) return false;
    net::WireKeyFromString(name,dest);
    return net::StringFromWireKey(dest)==name;
}
bool Key(const net::WireKey& key) {
    if (!key.len || key.len>sizeof(key.data)) return false;
    return std::all_of(key.data,key.data+key.len,[](char c) {
        return (c>='A'&&c<='Z') || (c>='a'&&c<='z') || (c>='0'&&c<='9') || c=='_' || c=='-';
    });
}
bool WithinMap(const ue_wrap::FVector& p) {
    return std::abs(p.X)<2097152.f && std::abs(p.Y)<2097152.f && std::abs(p.Z)<2097152.f;
}
using Vec = ue_wrap::FVector;
using Axes = std::array<float,3>;

// The preview, collision envelope and brick calculation use a one-metre cube.
struct WallBox {
    Vec center;
    Axes half;
    std::array<Vec,3> axis;

    WallBox(Vec location, Vec scale, ue_wrap::FRotator rotation)
        : center(location), half{50.f*scale.X,50.f*scale.Y,50.f*scale.Z} {
        float x,y,z,w;
        E::RotatorToQuat(rotation.Pitch,rotation.Yaw,rotation.Roll,x,y,z,w);
        axis={Vec{1-2*(y*y+z*z), 2*(x*y+w*z), 2*(x*z-w*y)},
              Vec{2*(x*y-w*z), 1-2*(x*x+z*z), 2*(y*z+w*x)},
              Vec{2*(x*z+w*y), 2*(y*z-w*x), 1-2*(x*x+y*y)}};
    }
    Axes Local(Vec point) const {
        const Vec d{point.X-center.X,point.Y-center.Y,point.Z-center.Z};
        Axes local{};
        for (size_t i=0;i<3;++i) local[i]=d.X*axis[i].X+d.Y*axis[i].Y+d.Z*axis[i].Z;
        return local;
    }
    Vec Point(Axes local) const {
        Vec p=center;
        for (size_t i=0;i<3;++i) {
            p.X+=axis[i].X*local[i];p.Y+=axis[i].Y*local[i];p.Z+=axis[i].Z*local[i];
        }
        return p;
    }
    bool FitsWorld() const {
        for (float x:{-half[0],half[0]}) for (float y:{-half[1],half[1]}) for (float z:{-half[2],half[2]})
            if (!WithinMap(Point({x,y,z}))) return false;
        return true;
    }
    bool Corner(Axes local) const {
        // setPivotLoc inflates collapsed axes to .04/.05/.06 metres; a
        // snapped pivot can therefore be up to 3 cm inside a preview corner.
        for (size_t i=0;i<3;++i)
            if (std::abs(std::abs(local[i])-half[i])>3.25f) return false;
        return true;
    }
    Vec ClosestSurface(Vec point) const {
        auto local=Local(point);
        size_t face=0;
        float smallest=half[0]-std::abs(local[0]);
        for (size_t i=0;i<3;++i) {
            const float gap=half[i]-std::abs(local[i]);
            if (gap<smallest) { smallest=gap;face=i; }
            local[i]=std::clamp(local[i],-half[i],half[i]);
        }
        // Inside a large wall, the nearest surface is still some distance away.
        if (smallest>0) local[face]=std::copysign(half[face],local[face]);
        return Point(local);
    }
};
bool PlacementState(const B::Placement& p) {
    if (!WithinMap(p.location) || !WithinMap(p.pivotB) || p.shape<0 || p.shape>=4 || p.material< -1 || p.material>=18 ||
        !(p.scale.X>=0.04f && p.scale.Y>=0.04f && p.scale.Z>=0.04f) ||
        !std::isfinite(p.rotation.Pitch) || !std::isfinite(p.rotation.Roll) || !std::isfinite(p.rotation.Yaw)) return false;
    // The four branches of lib.customWall_getBricks feed CeilToInt. No maximum
    // dimension is imposed by the stock tool; the brick count must fit that conversion.
    constexpr double pi=3.141592653589793;
    constexpr double brickFactors[]{60.,15.*pi,5.*pi,10.*pi};
    const double bricks=brickFactors[p.shape]*p.scale.X*p.scale.Y*p.scale.Z;
    return static_cast<float>(bricks)<static_cast<float>(std::numeric_limits<int32_t>::max()) &&
           WallBox(p.location,p.scale,p.rotation).FitsWorld();
}
bool PlacementInReach(const B::Placement& p, Vec body, const element::IntentTarget& reach) {
    const WallBox box(p.location,p.scale,p.rotation);
    auto local=box.Local(p.pivotB);
    if (box.Corner(local)) {
        // B is the first click. A follows the player's aim and is its opposite
        // about the preview centre, including when centralMode mirrors the ends.
        if (reach.AuthorizeSegment(p.pivotB,p.pivotB)) return true;
        const Vec pivotA=box.Point({-local[0],-local[1],-local[2]});
        return static_cast<bool>(reach.AuthorizeSegment(pivotA,pivotA));
    }
    // The rotation editor can turn the final collision away from the raw pivot
    // positions. Judge the nearest point of the resulting oriented envelope.
    const Vec surface=box.ClosestSurface(body);
    return static_cast<bool>(reach.AuthorizeSegment(surface,surface));
}
wire::Header New(wire::Op op) { if (++sequence==0) ++sequence; return {op,{},sequence}; }
S::Verdict PlaceLocal(const S::Call& c) {
    if (!Guest()) return S::Verdict::Run;
    if (!net_pump::IsInAnnouncedWorld(c.object) || hand_item::LocalHandActor()!=c.object) return S::Verdict::Cancel;
    bool cheat=false;
    if (!B::ReadBuilderCheat(c.object,cheat)) return S::Verdict::Cancel;
    if (cheat) return S::Verdict::Run;
    if (!B::PlacementAllowed()) return S::Verdict::Cancel;
    B::Placement p{};
    if (B::ReadPlacement(c.object,p) && PlacementState(p)) {
        wire::Place req{New(wire::Op::Place),p.location,p.scale,p.rotation,p.shape,p.material,p.pivotB};
        session->SendReliableToSlot(0,kKind,&req,sizeof(req));
    }
    return S::Verdict::Cancel;
}
bool RecordContact(void* wall,void* item) {
    for (const auto& entry:contacts) if (entry.wall.Is(wall) && entry.item.Is(item)) return true;
    if (contacts.size()>=64) return false;
    Contact entry;
    entry.wall.Set(wall);
    entry.item.Set(item);
    entry.until=net::NowMs()+6000;
    contacts.push_back(entry);
    return true;
}
S::Verdict ContactLocal(const S::Call& c) {
    if (!Guest()) return S::Verdict::Run;
    if (!net_pump::IsInAnnouncedWorld(c.object)) return S::Verdict::Cancel;
    Refresh();
    const auto off=otherParam.Of(c.function);
    if (!c.locals || off<0) return S::Verdict::Cancel;
    void* item=nullptr;
    std::memcpy(&item,c.locals+off,sizeof(item));
    if (!item || !R::IsLive(item) || !B::ContributionMaterial(item)) return S::Verdict::Cancel;
    RecordContact(c.object,item);
    // Even an unknown or not-yet-seeded client wall never consumes a local brick.
    return S::Verdict::Cancel;
}
S::Verdict DestroyFromTool(void* wall, void* tool, const uint8_t*) {
    if (!Guest() || !tool || !wall || !net_pump::IsInAnnouncedWorld(wall) ||
        tool!=hand_item::LocalHandActor() || R::ClassNameOf(tool)!=L"prop_wallbuilder_C") return S::Verdict::Run;
    // The only destroy in this native tool graph immediately follows its stock arm
    // object trace and successful cast to an unfinished wall (Shift + left click).
    const auto frame=H::CurrentCallerFrame();
    if (!frame.function || frame.function!=R::FindDispatchFunctionCached(R::ClassOf(tool),L"ExecuteUbergraph_prop_wallbuilder"))
        return S::Verdict::Run;
    B::Stage stage;
    if (!B::TypeOf(wall,stage) || stage!=B::Stage::Unfinished) return S::Verdict::Run;
    bool cheat=false;
    if (!B::ReadBuilderCheat(tool,cheat)) return S::Verdict::Cancel;
    if (cheat) return S::Verdict::Run;
    B::State state{};
    wire::Target req{};
    if (B::Read(wall,state) && CanEncode(state.key,req.wall)) {
        req.header=New(wire::Op::Cancel);
        session->SendReliableToSlot(0,kKind,&req,sizeof(req));
    }
    return S::Verdict::Cancel;
}
using WallIndex = std::unordered_map<std::wstring,ue_wrap::CachedObjRef>;
WallIndex ReadWallIndex() {
    WallIndex byKey;
    std::vector<void*> walls;
    B::List(walls);
    for (auto* a:walls) {
        B::Stage stage;
        if (!B::TypeOf(a,stage) || stage!=B::Stage::Unfinished) continue;
        const auto key=ue_wrap::prop::GetActorSaveKeyString(a);
        if (key.empty() || key==L"None") continue;
        auto [row,first]=byKey.try_emplace(key);
        if (first) row->second.Set(a);
        else row->second.Reset(); // A duplicate is ambiguous, including after a third occurrence.
    }
    return byKey;
}
void* Ingredient(const Pending& q) {
    void* keyed=nullptr;
    if (!q.item.empty()) {
        keyed=prop_key_index::Find(q.item);
        if (!keyed || prop_key_index::AnotherHolder(q.item,keyed)!=prop_key_index::Read::Miss) return nullptr;
    }
    if (!q.eid) return keyed;
    void* routed=remote_prop::ResolveLiveActorByEid(q.eid);
    return !q.item.empty() && keyed!=routed ? nullptr : routed;
}
bool BodyAndArm(uint8_t slot,Vec& body,float& arm) {
    auto* player=players::Registry::Get().Puppet(slot);
    void* puppet=player && player->valid() && player->HasPose() ? player->GetActor() : nullptr;
    return puppet && E::TryGetActorLocation(puppet,body) && WithinMap(body) &&
        E::ReadMainPlayerArmLength(puppet,arm) && arm>0.f && std::isfinite(arm);
}
bool NearWall(const element::IntentTarget& reach,Vec body,void* wall) {
    B::State state{};
    if (!B::Read(wall,state)) return false;
    const auto surface=WallBox(state.location,state.scale,state.rotation).ClosestSurface(body);
    return static_cast<bool>(reach.AuthorizeSegment(surface,surface));
}
bool Run(Pending& q,uint8_t slot,const WallIndex& walls) {
    Vec body{};
    float arm=0.f;
    if (!BodyAndArm(slot,body,arm)) return false;
    const auto reach=element::IntentTarget::ForClientIntent(*session,slot,arm);
    if (q.header.op==wire::Op::Place) {
        if (!B::PlacementAllowed()) return true;
        void* tool=hand_item::MirrorActorForSlot(slot);
        if (!tool || !PlacementInReach(q.placement,body,reach)) return false;
        // The birth operation is attempted once: a partially finished native actor
        // is not a reason to run the same paid action twice.
        B::Place(tool,q.placement);
        return true;
    }
    const auto target=walls.find(q.wall);
    void* wall=target==walls.end() ? nullptr : target->second.Get();
    if (!wall) return false;
    if (q.header.op==wire::Op::Cancel) {
        void* tool=hand_item::MirrorActorForSlot(slot);
        bool cheat=false;
        if (!tool || !B::ReadBuilderCheat(tool,cheat) || cheat || !B::PlacementAllowed()) return false;
        return NearWall(reach,body,wall) && E::DestroyActor(wall);
    }
    void* item=Ingredient(q);
    if (!item || !reach.Authorize(item) || !B::ContributionMaterial(item)) return false;
    // Host gameplay is also free to have consumed this exact prop already. The
    // native overlap predicate and actor death prevent a second contribution.
    return B::TryContribute(wall,item);
}
void SendContact(Contact& entry) {
    auto* wall=entry.wall.Get();
    auto* item=entry.item.Get();
    if (!wall || !item || entry.sent) return;
    B::State state{};
    wire::Target req{};
    if (!B::Read(wall,state) || !CanEncode(state.key,req.wall)) return;
    const auto eid=element::Registry::Get().EidForActor(item);
    auto name=ue_wrap::prop::GetInteractableKeyString(item);
    if ((name.empty() || name==L"None") && eid==element::kInvalidId && ue_wrap::prop::IsDescendantOfProp(item))
        name=prop_synth_key::MintFreshKeyForDuplicate(item);
    const bool keyed=CanEncode(name,req.ingredient);
    if (!keyed && eid==element::kInvalidId) return;
    // A native prop key follows host enrolment even as the client's temporary
    // element id changes. For a keyless clump only its enrolled eid can identify it.
    if (!keyed) req.ingredientEid=eid;
    req.header=New(wire::Op::Contribute);
    entry.sent=session->SendReliableToSlot(0,kKind,&req,sizeof(req));
}
} // namespace
bool WallInReach(net::Session& active,uint8_t slot,void* wall) {
    if (active.role()!=net::Role::Host || !active.connected() || slot==0 || slot>=net::kMaxPeers ||
        !active.IsSlotWorldReady(slot)) return false;
    Vec body{};
    float arm=0.f;
    return BodyAndArm(slot,body,arm) &&
        NearWall(element::IntentTarget::ForClientIntent(active,slot,arm),body,wall);
}
bool IsLocalIngredient(void* actor) {
    if (!Guest() || !actor) return false;
    return std::any_of(contacts.begin(),contacts.end(),[&](const Contact& entry){
        return entry.item.Is(actor) && entry.wall.Alive() && entry.until>=net::NowMs();
    });
}
void* NearbyIngredientSite(void* item) {
    if (!Guest() || !item || !net_pump::IsInAnnouncedWorld(item) || !B::ContributionMaterial(item)) return nullptr;
    Vec at{},extent{};
    if (!E::GetActorBounds(item,false,at,extent)) return nullptr;
    float arm=0.f;
    if (!E::ReadMainPlayerArmLength(players::Registry::Get().Local(),arm) || !(arm>0.f && std::isfinite(arm))) return nullptr;
    std::vector<void*> walls;
    B::List(walls);
    void* closest=nullptr;
    float best=arm;
    for (void* wall:walls) {
        B::Stage stage;
        Vec center{},half{};
        if (!B::TypeOf(wall,stage) || stage!=B::Stage::Unfinished || !E::GetActorBounds(wall,false,center,half)) continue;
        const float gap=std::max({0.f,std::abs(at.X-center.X)-half.X-extent.X,
            std::abs(at.Y-center.Y)-half.Y-extent.Y,std::abs(at.Z-center.Z)-half.Z-extent.Z});
        if (gap<=best) { best=gap;closest=wall; }
    }
    return closest;
}
bool ConfirmIngredientOverlap(void* wall,void* item) {
    B::Stage stage;
    return Guest() && B::TypeOf(wall,stage) && stage==B::Stage::Unfinished && B::ContributionMaterial(item) &&
        ue_wrap::container_box::OverlapsActor(wall,item) && RecordContact(wall,item);
}
void Install(net::Session* active) {
    if (session!=active) { Reset();session=active; }
    Refresh();
    if (!watching)
        watching=S::WatchName(kPlace,kTag,&PlaceLocal,nullptr) && S::WatchName(kOverlap,kTag,&ContactLocal,nullptr);
}
void Reset() {
    session=nullptr;
    contacts.clear();
    sequence=0;
    for (auto& peer:peers) peer={};
    nextTick=0;
}
void ResetSlot(int slot) { if (slot>=0 && slot<net::kMaxPeers) peers[slot]={}; }
void Tick() {
    if (!session) return;
    Refresh();
    if (!destroyInstalled) {
        const auto fn=ue_wrap::facts::Resolve(kDestroy);
        if (fn.Fn()) destroyInstalled=H::InstallPreHook(fn,&DestroyFromTool,true);
    }
    if (!session->connected()) return;
    const auto now=net::NowMs();
    if (now<nextTick) return;
    nextTick=now+100;
    if (Guest()) {
        for (auto& contact:contacts) if (now<contact.until) SendContact(contact);
        std::erase_if(contacts,[now](const Contact& e){return now>=e.until || !e.wall.Alive() || !e.item.Alive();});
    } else {
        const auto needsWall=[](const Peer& peer) {
            return std::any_of(peer.waiting.begin(),peer.waiting.end(),[](const Pending& p){return p.header.op!=wire::Op::Place;});
        };
        const auto walls=std::any_of(peers.begin(),peers.end(),needsWall) ? ReadWallIndex() : WallIndex{};
        for (uint8_t slot=1;slot<peers.size();++slot) {
            auto& pending=peers[slot].waiting;
            std::erase_if(pending,[&](Pending& req) {
                return now>=req.until || !session->IsSlotWorldReady(slot) || Run(req,slot,walls);
            });
        }
    }
}
void OnMessage(const void* data,size_t size,int sender) {
    if (!data || size<sizeof(wire::Header) || !session || session->role()!=net::Role::Host ||
        sender<=0 || sender>=net::kMaxPeers || !session->IsSlotWorldReady(sender)) return;
    Refresh();
    Pending q;
    std::memcpy(&q.header,data,sizeof(q.header));
    if (!q.header.sequence || q.header.reserved[0] || q.header.reserved[1] || q.header.reserved[2]) return;
    if (q.header.op==wire::Op::Place && size==sizeof(wire::Place)) {
        wire::Place f{};std::memcpy(&f,data,sizeof(f));
        q.placement.location=f.location;
        q.placement.scale=f.scale;
        q.placement.pivotB=f.pivotB;
        q.placement.rotation=f.rotation;
        q.placement.shape=f.shape;
        q.placement.material=f.material;
        if (!PlacementState(q.placement)) return;
    } else if ((q.header.op==wire::Op::Cancel || q.header.op==wire::Op::Contribute) && size==sizeof(wire::Target)) {
        wire::Target f{};std::memcpy(&f,data,sizeof(f));
        if (!Key(f.wall) || (f.ingredient.len && !Key(f.ingredient)) || f.ingredientEid==element::kInvalidId ||
            (q.header.op==wire::Op::Cancel ? f.ingredient.len || f.ingredientEid : !f.ingredient.len && !f.ingredientEid)) return;
        q.wall=net::StringFromWireKey(f.wall);
        q.item=net::StringFromWireKey(f.ingredient);
        q.eid=f.ingredientEid;
    } else return;
    const auto now=net::NowMs();
    auto& p=peers[sender];
    if (q.header.sequence<=p.last || !p.budget.Take({12.f,12.f},now) || p.waiting.size()>=16) return;
    p.last=q.header.sequence;
    q.until=now+5000;
    p.waiting.push_back(std::move(q));
}
} // namespace coop::build_wall_requests
