#include "coop/props/erie_plush_sync.h"

#include "coop/element/bind_wait.h"
#include "coop/element/intent_authority.h"
#include "coop/element/registry.h"
#include "coop/net/intent_bucket.h"
#include "coop/net/net_clock.h"
#include "coop/net/session.h"
#include "coop/net/wire_key_util.h"
#include "coop/player/hand_item.h"
#include "coop/session/net_pump.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/facts/function_row.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace coop::erie_plush_sync {
namespace {

namespace E = ue_wrap::engine;
namespace OI = ue_wrap::object_index;
namespace P = ue_wrap::prop;
namespace R = ue_wrap::reflection;
namespace SG = ue_wrap::script_gate;
namespace W = ue_wrap::world_identity;
using element::ElementId;

UE_FACT_FN(kHit, "erie_plush_sync", L"prop_eriePlush_C",
           L"BndEvt__prop_eriePlush_StaticMesh_K2Node_ComponentBoundEvent_0_ComponentHitSignature__DelegateSignature", Declared);
UE_FACT_FN(kUpdate, "erie_plush_sync", L"prop_eriePlush_C", L"upd", Declared);

constexpr int kWatchTag = 0x45524945;
constexpr auto kHitKind = net::ReliableKind::EriePlushHit;
constexpr auto kStateKind = net::ReliableKind::EriePlushState;
constexpr uint8_t kHasPencil = 1u, kHasPaper = 2u;
constexpr size_t kMaxLocalContacts = 12, kMaxPeerContacts = 4, kMaxFrame = 512;
constexpr uint64_t kBindMs = 1800, kRepeatMs = 700, kHostContactMs = 600, kStatePollMs = 100;
constexpr float kContactReach = 250.f;  // roots of the two small props, with room for a streamed pose to settle
constexpr float kSenderReach = 1500.f;  // the observer can be standing back from the collision

struct ActorRef {
    ElementId eid = 0;
    net::WireKey key{};
};
struct HitMessage { ActorRef plush, item; };
struct StateMessage {
    ActorRef plush;
    net::WireKey food{};
    uint8_t flags = 0;
    uint8_t reserved[3]{};
};
static_assert(sizeof(HitMessage) == 72 && sizeof(HitMessage) <= net::kMaxReliablePayload);
static_assert(sizeof(StateMessage) == 72 && sizeof(StateMessage) <= net::kMaxReliablePayload);

struct BoolField {
    int32_t offset = -1;
    uint8_t mask = 0;
    bool Resolve(void* cls, const wchar_t* name) { return R::FindBoolProperty(cls, name, offset, mask) && mask; }
    bool Read(const void* actor) const { return (static_cast<const uint8_t*>(actor)[offset] & mask) != 0; }
    void Write(void* actor, bool value) const {
        auto& byte = static_cast<uint8_t*>(actor)[offset];
        byte = value ? static_cast<uint8_t>(byte | mask) : static_cast<uint8_t>(byte & ~mask);
    }
};
struct PlushFields {
    ue_wrap::CachedObjRef type;
    BoolField pencil, paper, eating, transforming;
    int32_t food = -1;
    bool ready = false;
} fields;
struct HitFrame {
    ue_wrap::CachedObjRef function;
    int32_t component = -1, other = -1, otherComponent = -1;
    bool ready = false;
} frame;

struct LocalContact {
    ue_wrap::CachedObjRef plush, item;
    uint64_t until = 0;
    bool sent = false;
};
struct PeerContact { HitMessage hit{}; uint64_t until = 0; };
struct Peer {
    net::IntentBucket budget;
    std::vector<PeerContact> contacts;
    uint32_t generation = 0;
};
struct Publication {
    StateMessage message{};
    std::bitset<net::kMaxPeers> sent;
    uint32_t seen = 0;
};

net::Session* session = nullptr;
std::vector<LocalContact> localContacts;
std::array<Peer, net::kMaxPeers> peers;
std::unordered_map<ElementId, Publication> publications;
uint32_t world = 0, sweep = 0;
uint64_t nextPoll = 0;

void CheckWorld() {
    if (world == W::Generation()) return;
    world = W::Generation();
    localContacts.clear();
    peers = {};
    publications.clear();
    nextPoll = 0;
}

bool Current(void* actor) {
    return actor && R::IsLive(actor) && W::CurrentWorldKind() == W::WorldKind::Gameplay &&
           W::WorldOf(actor) == W::CurrentWorld();
}
bool RegularPlush(void* actor) {
    return Current(actor) && R::NameEquals(R::NameOf(R::ClassOf(actor)), kHit.Class());
}
bool ResolveFields(void* plush) {
    void* cls = R::ClassOf(plush);
    if (fields.type.Is(cls)) return fields.ready;
    fields = {};
    fields.type.Set(cls);
    std::wstring type;
    fields.ready = fields.pencil.Resolve(cls, L"hasPencil") && fields.paper.Resolve(cls, L"hasPaper") &&
                   fields.eating.Resolve(cls, L"eating") && fields.transforming.Resolve(cls, L"MORBING") &&
                   R::PropertyOffsetAndClass(cls, L"food", fields.food, type) && fields.food >= 0 && type == L"NameProperty";
    if (!fields.ready) UE_LOGW("erie_plush: cooked stationery fields unavailable");
    return fields.ready;
}
R::FName Food(const void* plush) {
    R::FName name{};
    std::memcpy(&name, static_cast<const uint8_t*>(plush) + fields.food, sizeof(name));
    return name;
}
bool NoFood(R::FName name) { return name.ComparisonIndex == 0 && name.Number == 0; }

bool Derives(void* item, const wchar_t* name) {
    void* base = OI::ClassByName(name);
    return base && P::WalksToBase(R::ClassOf(item), base);
}
bool IsGiftProp(void* item) {
    return Current(item) && P::IsDescendantOfProp(item) && !hand_item::IsHandAxisActor(item);
}
bool IsRequestedMeal(void* item, R::FName wanted) {
    return !NoFood(wanted) && R::NameEquals(wanted, P::GetPropNameString(item).c_str());
}
bool CanAccept(void* plush, void* item) {
    if (!ResolveFields(plush) || fields.eating.Read(plush) || fields.transforming.Read(plush)) return false;
    const auto food = Food(plush);
    if (!NoFood(food)) return IsRequestedMeal(item, food);
    if (Derives(item, L"prop_notebook_paper_C")) return !fields.paper.Read(plush);
    return Derives(item, L"prop_pencil_C") && !fields.pencil.Read(plush);
}

bool ValidToken(const net::WireKey& token) {
    if (!token.len || token.len > sizeof(token.data)) return false;
    return std::all_of(token.data, token.data + token.len, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '-';
    });
}
bool PackToken(const std::wstring& value, net::WireKey& target) {
    net::WireKeyFromString(value, target);
    return ValidToken(target) && net::StringFromWireKey(target) == value;
}
bool ValidRef(const ActorRef& ref) {
    return element::Registry::IsAllowedHostAllocatedEid(ref.eid) && ValidToken(ref.key) &&
           net::StringFromWireKey(ref.key) != L"None";
}
bool Identify(void* actor, ActorRef& ref) {
    ref.eid = element::Registry::Get().EidForActor(actor);
    return element::Registry::IsAllowedHostAllocatedEid(ref.eid) &&
           PackToken(P::GetKeyString(actor), ref.key) && ValidRef(ref);
}
bool Matches(void* actor, const ActorRef& ref) {
    return actor && P::GetKeyString(actor) == net::StringFromWireKey(ref.key);
}

bool ResolveFrame(void* function) {
    if (!function) return false;
    if (frame.function.Is(function)) return frame.ready;
    frame = {};
    frame.function.Set(function);
    const int32_t bytes = R::FunctionFrameSize(function);
    if (bytes <= 0 || bytes > static_cast<int32_t>(kMaxFrame)) return false;
    auto parameter = [function, bytes](const wchar_t* name) {
        const auto offset = R::FindParamOffset(function, name);
        return offset >= 0 && offset <= bytes - static_cast<int32_t>(sizeof(void*)) &&
               R::FindParamSize(function, name) == static_cast<int32_t>(sizeof(void*)) ? offset : -1;
    };
    frame.component = parameter(L"HitComponent");
    frame.other = parameter(L"OtherActor");
    frame.otherComponent = parameter(L"OtherComp");
    frame.ready = frame.component >= 0 && frame.other >= 0 && frame.otherComponent >= 0;
    return frame.ready;
}

SG::Verdict BeforeHit(const SG::Call& call) {
    if (!session || session->role() != net::Role::Client || !session->connected() || !RegularPlush(call.object))
        return SG::Verdict::Run;
    if (!call.locals || !ResolveFrame(call.function) || !ResolveFields(call.object)) return SG::Verdict::Run;
    void* item = nullptr;
    std::memcpy(&item, call.locals + frame.other, sizeof(item));
    if (!IsGiftProp(item) || !net_pump::IsInAnnouncedWorld(call.object)) return SG::Verdict::Cancel;

    // Both stationery types can be in flight before their flags arrive. The host checks its actual
    // phase. A meal is included so a guest can finish a request and start the next exchange.
    if (Derives(item, L"prop_pencil_C") || Derives(item, L"prop_notebook_paper_C") || IsRequestedMeal(item, Food(call.object))) {
        CheckWorld();
        const auto duplicate = std::find_if(localContacts.begin(), localContacts.end(), [&](const LocalContact& c) {
            return c.plush.Is(call.object) && c.item.Is(item);
        });
        if (duplicate == localContacts.end() && localContacts.size() < kMaxLocalContacts) {
            auto& contact = localContacts.emplace_back();
            contact.plush.Set(call.object);
            contact.item.Set(item);
            contact.until = net::NowMs() + kBindMs;
        }
    }
    return SG::Verdict::Cancel;
}

void SendContacts(uint64_t now) {
    std::erase_if(localContacts, [now](LocalContact& contact) {
        auto* plush = contact.plush.Get();
        auto* item = contact.item.Get();
        if (!plush || !item || now >= contact.until) return true;
        if (contact.sent || !net_pump::IsInAnnouncedWorld(plush)) return false;
        // A dropped input may hit before the host's PropSpawn has bound its new incarnation.
        HitMessage hit{};
        if (Identify(plush, hit.plush) && Identify(item, hit.item) &&
            session->SendReliableToSlot(0, kHitKind, &hit, sizeof(hit))) {
            contact.sent = true;
            contact.until = now + kRepeatMs;
            UE_LOGI("erie_plush: guest contact sent plush=%u item=%u", hit.plush.eid, hit.item.eid);
        }
        return false;
    });
}

bool Near(void* plush, void* item) {
    ue_wrap::FVector a{}, b{};
    if (!E::TryGetActorLocation(plush, a) || !E::TryGetActorLocation(item, b)) return false;
    const float x = a.X-b.X, y = a.Y-b.Y, z = a.Z-b.Z;
    return x*x + y*y + z*z <= kContactReach*kContactReach;
}

// True when the request is spent, including a refused gift or an actor already retired by the host's own hit.
bool CommitHit(const HitMessage& hit, int sender) {
    void* plush = element::LivePropActor(hit.plush.eid);
    void* item = element::LivePropActor(hit.item.eid);
    if (!RegularPlush(plush) || !IsGiftProp(item) || !Matches(plush, hit.plush) || !Matches(item, hit.item) ||
        !CanAccept(plush, item)) return true;
    const auto authority = element::IntentTarget::ForClientIntent(*session, static_cast<uint8_t>(sender), kSenderReach);
    if (!authority.Authorize(plush) || !Near(plush, item)) return false;

    void* fn = R::FindDispatchFunctionCached(R::ClassOf(plush), kHit.Name());
    void* component = P::GetStaticMesh(plush);
    void* otherComponent = P::GetStaticMesh(item);
    if (!ResolveFrame(fn) || !R::IsLive(component) || !R::IsLive(otherComponent)) return true;
    // In 0.9.0n this delegate's branch uses OtherActor. The native body owns acceptance, deletion,
    // both delayed births and the food roll. None of those operations is replayed on the guest.
    alignas(16) std::array<uint8_t, kMaxFrame> args{};
    std::memcpy(args.data() + frame.component, &component, sizeof(component));
    std::memcpy(args.data() + frame.other, &item, sizeof(item));
    std::memcpy(args.data() + frame.otherComponent, &otherComponent, sizeof(otherComponent));
    const bool dispatched = R::CallFunction(plush, fn, args.data());
    UE_LOGI("erie_plush: peer %d contact plush=%u item=%u dispatched=%d consumed=%d", sender,
            hit.plush.eid, hit.item.eid, dispatched, element::LivePropActor(hit.item.eid) == nullptr);
    return true;
}

void ReplayState(const uint8_t* bytes, size_t size, int sender) { OnStateMessage(bytes, size, sender); }
void ApplyState(const StateMessage& message) {
    const auto kind = static_cast<uint16_t>(kStateKind);
    void* plush = element::LivePropActor(message.plush.eid);
    if (!plush) {
        element::bind_wait::Hold(message.plush.eid, kind, 0, &ReplayState, &message, sizeof(message), true);
        return;
    }
    if (!RegularPlush(plush) || !Matches(plush, message.plush) || !ResolveFields(plush)) return;
    const auto update = ue_wrap::facts::ResolveOn(kUpdate, R::ClassOf(plush));
    if (!update) return;
    R::FName food{};
    if (message.food.len) {
        food = ue_wrap::fname_utils::StringToFName(net::StringFromWireKey(message.food));
        if (NoFood(food)) return;
    }
    element::bind_wait::Drop(message.plush.eid, kind, "new Erie state applied");
    fields.pencil.Write(plush, (message.flags & kHasPencil) != 0);
    fields.paper.Write(plush, (message.flags & kHasPaper) != 0);
    std::memcpy(static_cast<uint8_t*>(plush) + fields.food, &food, sizeof(food));
    R::CallFunction(plush, update.Fn(), nullptr);
    UE_LOGI("erie_plush: host state applied plush=%u stationery=%u food=%ls", message.plush.eid,
            static_cast<unsigned>(message.flags), R::ToString(food).c_str());
}

void Publish(void*, void* plush, int32_t) {
    if (!RegularPlush(plush) || !ResolveFields(plush)) return;
    StateMessage message{};
    if (!Identify(plush, message.plush)) return;
    const auto food = Food(plush);
    if (!NoFood(food) && !PackToken(R::ToString(food), message.food)) return;
    if (fields.pencil.Read(plush)) message.flags |= kHasPencil;
    if (fields.paper.Read(plush)) message.flags |= kHasPaper;

    auto& published = publications[message.plush.eid];
    if (std::memcmp(&published.message, &message, sizeof(message)) != 0) {
        published.message = message;
        published.sent.reset();
    }
    published.seen = sweep;
    for (int slot = 1; slot < net::kMaxPeers; ++slot) {
        if (published.sent.test(slot) || !session->IsSlotWorldReady(slot)) continue;
        if (session->SendReliableToSlot(slot, kStateKind, &message, sizeof(message))) published.sent.set(slot);
    }
}

}  // namespace

void Install(net::Session* current) {
    if (session != current) { Reset(); session = current; }
    static const bool watch = SG::WatchName(kHit, kWatchTag, &BeforeHit, nullptr);
    (void)watch;
}

void Tick() {
    if (!session) return;
    CheckWorld();
    if (!session->connected() || W::CurrentWorldKind() != W::WorldKind::Gameplay) return;
    const auto now = net::NowMs();
    if (session->role() == net::Role::Client) { SendContacts(now); return; }
    for (int slot = 1; slot < net::kMaxPeers; ++slot) {
        auto& peer = peers[slot];
        if (peer.contacts.empty()) continue;
        if (!session->IsSlotWorldReady(slot) || session->peerGenerationForSlot(slot) != peer.generation) {
            peer = {};
            continue;
        }
        std::erase_if(peer.contacts, [now, slot](const PeerContact& c) {
            return now >= c.until || CommitHit(c.hit, slot);
        });
    }
    if (now < nextPoll || !session->AnyWorldReadyPeer()) return;
    nextPoll = now + kStatePollMs;
    ++sweep;
    if (void* cls = OI::ClassByName(kHit.Class())) OI::ForEachInstance(cls, &Publish, nullptr);
    std::erase_if(publications, [](const auto& entry) { return entry.second.seen != sweep; });
}

void Reseed(int slot) {
    if (slot <= 0 || slot >= net::kMaxPeers) return;
    for (auto& [eid, published] : publications) published.sent.reset(slot);
    nextPoll = 0;
}
void ResetSlot(int slot) {
    if (slot <= 0 || slot >= net::kMaxPeers) return;
    peers[slot] = {};
    Reseed(slot);
}
void Reset() {
    session = nullptr;
    world = 0;
    CheckWorld();
}

void OnHitMessage(const void* data, size_t bytes, int sender) {
    if (!session || session->role() != net::Role::Host || sender <= 0 || sender >= net::kMaxPeers ||
        !session->IsSlotWorldReady(sender) || !data || bytes != sizeof(HitMessage)) return;
    HitMessage hit{};
    std::memcpy(&hit, data, sizeof(hit));
    if (hit.plush.eid == hit.item.eid || !ValidRef(hit.plush) || !ValidRef(hit.item)) return;
    CheckWorld();
    auto& peer = peers[sender];
    const auto generation = session->peerGenerationForSlot(sender);
    if (peer.generation != generation) { peer = {}; peer.generation = generation; }
    const auto now = net::NowMs();
    if (!peer.budget.Take({6.f, 4.f}, now)) return;
    if (CommitHit(hit, sender) || peer.contacts.size() >= kMaxPeerContacts) return;
    if (std::none_of(peer.contacts.begin(), peer.contacts.end(), [&](const PeerContact& contact) {
        return std::memcmp(&contact.hit, &hit, sizeof(hit)) == 0;
    })) peer.contacts.push_back({hit, now + kHostContactMs});
}

void OnStateMessage(const void* data, size_t bytes, int sender) {
    if (!session || session->role() != net::Role::Client || sender != 0 || !data || bytes != sizeof(StateMessage)) return;
    StateMessage message{};
    std::memcpy(&message, data, sizeof(message));
    if (!ValidRef(message.plush) || (message.flags & ~(kHasPencil | kHasPaper)) ||
        message.reserved[0] || message.reserved[1] || message.reserved[2] ||
        (message.food.len && !ValidToken(message.food))) return;
    ApplyState(message);
}

}  // namespace coop::erie_plush_sync
