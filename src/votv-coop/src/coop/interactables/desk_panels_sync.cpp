// The desk's attached plates are components. The detached plates are ordinary saved props.
#include "coop/interactables/desk_panels_sync.h"
#include "coop/interactables/desk_panels_wire.h"

#include "coop/element/intent_authority.h"
#include "coop/net/session.h"
#include "coop/player/hand_item.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/props/prop_element_tracker.h"
#include "coop/props/remote_prop.h"
#include "coop/session/net_pump.h"

#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/desk/console_desk.h"
#include "ue_wrap/desk/desk_press.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_mainplayer.h"
#include "ue_wrap/engine/engine_physics.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>

namespace coop::desk_panels_sync {
namespace {

namespace W = desk_panels_wire;
namespace R = ue_wrap::reflection;
namespace S = ue_wrap::script_gate;
namespace E = ue_wrap::engine;
namespace CD = ue_wrap::console_desk;
using Clock = std::chrono::steady_clock;
constexpr auto kGrantLifetime = std::chrono::seconds(8);
constexpr float kReach = 250.f;
constexpr const wchar_t* kPropClasses[W::kCount] = {
    L"prop_computerBackPanel_TL_C", L"prop_computerBackPanel_BL_C",
    L"prop_computerBackPanel_TR_C", L"prop_computerBackPanel_BR_C",
};

UE_FACT_FN(kUnscrew, "desk_panels", L"analogDScreenTest_C", L"unscrewPanel", Declared);
UE_FACT_FN(kToolUse, "desk_panels", L"analogDScreenTest_C", L"playerUsedOn", Declared);
UE_FACT_FN(kPress, "desk_panels", L"analogDScreenTest_C", L"actionOptionIndex", Declared);
UE_FACT_FN(kOverlap, "desk_panels", L"analogDScreenTest_C", L"ReceiveActorBeginOverlap", Declared);
UE_FACT_FN(kPickup, "desk_panels", L"mainPlayer_C", L"pickupObjectDirect", Declared);

constexpr int kWatch = 0x44504e4c;
net::Session* g_session = nullptr;
bool g_watchReady = false;
uint32_t g_world = 0;
R::InstanceOffset g_attached{L"panelsState"}, g_loose{L"panelsUnscrew"}, g_panels{L"panels"};
R::InstanceOffset g_looking{L"lookingAtPanel"};
R::InstanceOffset g_using{L"player_using"};
R::InstanceOffset g_componentButton{L"component_button"};
R::InstanceOffset g_useInput{L"input_E"};
uint32_t g_lastRevision = 0;

struct PerPeer {
    uint32_t generation = 0;
    W::State last{};
    bool sent = false;
    uint8_t grantPlate = W::kNoPlate;
    ue_wrap::CachedObjRef grant;
    Clock::time_point expires{};
    Clock::time_point clearSocketUntil{};
};
std::array<PerPeer, net::kMaxPeers> g_peers{};
W::State g_host{}, g_client{};
bool g_haveHost = false, g_haveClient = false, g_applyPending = false;
std::array<uint32_t, W::kCount> g_pickedRevision{};
W::Intent g_turn{};
bool g_turnArmed = false;
ue_wrap::CachedObjRef g_captureBirth;
void* g_capturePlayer = nullptr;
int g_capturePlate = -1;
Clock::time_point g_pickupUntil{}, g_nextPickupTry{};

template <typename T>
T* Field(void* desk, R::InstanceOffset& property) {
    const int32_t offset = desk ? property.Of(desk) : -1;
    return offset >= 0 ? reinterpret_cast<T*>(static_cast<uint8_t*>(desk) + offset) : nullptr;
}

template <typename T>
struct ArrayView { T* data; int32_t num, max; };

template <typename T>
T* Array(void* desk, R::InstanceOffset& property) {
    auto* a = Field<ArrayView<T>>(desk, property);
    return a && a->data && a->num == W::kCount && a->max >= a->num ? a->data : nullptr;
}

void* Desk() { return CD::EnsureResolved() ? CD::Instance() : nullptr; }

void* Panel(void* desk, int i) {
    void** p = Array<void*>(desk, g_panels);
    return p && i >= 0 && i < W::kCount && p[i] && R::IsLive(p[i]) ? p[i] : nullptr;
}

R::InstanceOffset g_relLocation{L"RelativeLocation"}, g_relRotation{L"RelativeRotation"};

struct RefitMotion {
    W::RefitPose from, to;
    Clock::time_point start;
    bool active = false;
};
std::array<RefitMotion, W::kCount> g_motion{};
std::array<RefitMotion, W::kCount> g_hostRefits{};

bool ReadRefitPose(void* component, W::RefitPose& out) {
    const auto* at = Field<ue_wrap::FVector>(component, g_relLocation);
    const auto* rot = Field<ue_wrap::FRotator>(component, g_relRotation);
    if (!at || !rot) return false;
    out = {{at->X, at->Y, at->Z}, {rot->Pitch, rot->Yaw, rot->Roll}};
    return true;
}

bool WriteRefitFrame(void* component, const W::RefitPose& from, const W::RefitPose& to, float fraction) {
    ue_wrap::FVector at{};
    ue_wrap::FRotator rot{};
    const auto pos = [&](int i) { return from.location[i] + (to.location[i] - from.location[i]) * fraction; };
    const auto angle = [&](int i) {
        return from.rotation[i] + ue_wrap::NormalizeAxis(to.rotation[i] - from.rotation[i]) * fraction;
    };
    at = {pos(0), pos(1), pos(2)};
    rot = {angle(0), angle(1), angle(2)};
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(component), L"K2_SetRelativeLocationAndRotation");
    ue_wrap::ParamFrame f(fn);
    return f.valid() && f.Set<ue_wrap::FVector>(L"NewLocation", at) &&
        f.Set<ue_wrap::FRotator>(L"NewRotation", rot) && ue_wrap::Call(component, f);
}

void AdvanceRefit(void* desk) {
    const auto now = Clock::now();
    for (int i = 0; i < W::kCount; ++i) {
        auto& m = g_motion[i];
        if (!m.active) continue;
        void* comp = Panel(desk, i);
        const float linear = std::clamp(std::chrono::duration<float>(now - m.start).count() / .25f, 0.f, 1.f);
        const float fraction = linear * linear * (3.f - 2.f * linear);
        if (!comp || !WriteRefitFrame(comp, m.from, m.to, fraction) || linear == 1.f) m.active = false;
    }
}

int PanelIndex(void* desk, void* panel) {
    if (!panel) return -1;
    for (int i = 0; i < W::kCount; ++i) if (Panel(desk, i) == panel) return i;
    return -1;
}

int PlateProp(void* actor) {
    if (!actor || !R::IsLive(actor)) return -1;
    const auto cls = R::ClassNameOf(actor);
    for (int i = 0; i < W::kCount; ++i)
        if (W::Removable(i) && cls == kPropClasses[i]) return i;
    return -1;
}

void* ObjectParam(const S::Call& call, const wchar_t* name) {
    const int32_t off = call.locals ? R::FindParamOffset(call.function, name) : -1;
    return off < 0 ? nullptr : *reinterpret_cast<void**>(call.locals + off);
}

bool CallDesk(void* desk, const wchar_t* name) {
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(desk), name);
    ue_wrap::ParamFrame f(fn);
    return f.valid() && ue_wrap::Call(desk, f);
}

bool Read(void* desk, uint8_t& attached, uint8_t& loose) {
    auto* a = Array<uint8_t>(desk, g_attached);
    auto* l = Array<uint8_t>(desk, g_loose);
    if (!a || !l || !Array<void*>(desk, g_panels)) return false;
    attached = loose = 0;
    for (int i = 0; i < W::kCount; ++i) {
        if (a[i]) attached |= W::Bit(i);
        if (l[i]) loose |= W::Bit(i);
    }
    return true;
}

bool Repaint(void* desk, uint8_t attached, uint8_t loose) {
    auto* a = Array<uint8_t>(desk, g_attached);
    auto* l = Array<uint8_t>(desk, g_loose);
    if (!a || !l) return false;
    for (int i = 0; i < W::kCount; ++i) if (!Panel(desk, i)) return false;
    for (int i = 0; i < W::kCount; ++i) {
        a[i] = (attached & W::Bit(i)) != 0;
        l[i] = (loose & W::Bit(i)) != 0;
    }
    return CallDesk(desk, L"updPanels");
}

bool ObserveHost(void* desk) {
    W::State current;
    if (!Read(desk, current.attached, current.loose) || !W::Valid(current)) return false;
    const uint8_t changes = (g_host.attached ^ current.attached) | (g_host.loose ^ current.loose);
    for (int i = 0; i < W::kCount; ++i) {
        const uint8_t b = W::Bit(i);
        if (g_haveHost && (current.attached & b) && !(g_host.attached & b)) {
            auto& m = g_hostRefits[i];
            m.active = ReadRefitPose(Panel(desk, i), m.from);
            m.start = Clock::now();
        }
        if (!g_haveHost || (changes & b)) g_host.revisions[i] = ++g_lastRevision;
    }
    g_host.attached = current.attached;
    g_host.loose = current.loose;
    g_haveHost = true;
    return true;
}

bool Joined() {
    return g_session && g_session->role() == net::Role::Client &&
        g_session->connected() && coop::net_pump::IsInAnnouncedWorld(Desk());
}

bool LocalTool() {
    const auto held = coop::hand_item::LocalHandActor();
    if (!held) return false;
    const auto name = R::ClassNameOf(held);
    return name == L"prop_screwdriver_C" || name == L"prop_powertool_C";
}

S::Verdict OnToolUse(const S::Call& call) {
    if (!Joined() || call.object != Desk()) return S::Verdict::Run;
    const int i = PanelIndex(call.object, ObjectParam(call, L"lookAtComponent"));
    if (!W::Removable(i) || !LocalTool()) return S::Verdict::Run;
    g_turnArmed = false;
    if (!g_haveClient || !(g_client.attached & W::Bit(i))) return S::Verdict::Cancel;
    g_turn = {g_client.revisions[i],
        (g_client.loose & W::Bit(i)) ? W::Operation::Tighten : W::Operation::Loosen,
        static_cast<uint8_t>(i)};
    g_turnArmed = true;
    return S::Verdict::Run;
}

S::Verdict OnUnscrew(const S::Call& call) {
    if (!Joined() || call.object != Desk()) return S::Verdict::Run;
    const auto* index = Field<int32_t>(call.object, g_looking);
    if (g_turnArmed && index && *index == g_turn.plate && LocalTool() && W::Allows(g_client, g_turn))
        g_session->SendReliableToSlot(0, net::ReliableKind::DeskPanelsIntent, &g_turn, sizeof(g_turn));
    g_turnArmed = false;
    CallDesk(call.object, L"resetUnscrew");
    return S::Verdict::Cancel;
}

S::Verdict OnPress(const S::Call& call) {
    if (!Joined() || call.object != Desk()) return S::Verdict::Run;
    const int i = PanelIndex(call.object, ObjectParam(call, L"lookAtComponent"));
    if (!W::Removable(i)) return S::Verdict::Run;
    if (!g_haveClient || !(g_client.attached & W::Bit(i))) return S::Verdict::Cancel;
    if (!(g_client.loose & W::Bit(i))) return S::Verdict::Run;
    W::Intent p{g_client.revisions[i], W::Operation::Take, static_cast<uint8_t>(i)};
    if (W::Allows(g_client, p))
        g_session->SendReliableToSlot(0, net::ReliableKind::DeskPanelsIntent, &p, sizeof(p));
    return S::Verdict::Cancel;
}

S::Verdict OnOverlap(const S::Call& call) {
    if (!g_session || !g_session->connected() || call.object != Desk()) return S::Verdict::Run;
    const int i = PlateProp(ObjectParam(call, L"OtherActor"));
    if (!W::Removable(i)) return S::Verdict::Run;
    if (Joined()) return S::Verdict::Cancel; // only the host consumes the canonical loose prop
    void* other = ObjectParam(call, L"OtherActor");
    if (other == g_captureBirth.Get()) return S::Verdict::Cancel;
    const auto now = Clock::now();
    for (auto& peer : g_peers) {
        if (now < peer.clearSocketUntil && other == peer.grant.Get()) return S::Verdict::Cancel;
    }
    uint8_t attached = 0, loose = 0;
    if (g_session->role() == net::Role::Host &&
        (!Read(call.object, attached, loose) || (attached & W::Bit(i)))) return S::Verdict::Cancel;
    return S::Verdict::Run;
}

S::Verdict CapturePickup(const S::Call& call) {
    if (g_capturePlayer != call.object || !g_capturePlayer) return S::Verdict::Run;
    void* actor = ObjectParam(call, L"actor");
    if (PlateProp(actor) != g_capturePlate) return S::Verdict::Run;
    g_captureBirth.Set(actor);
    return S::Verdict::Cancel; // pickup happens against the same mirrored entity on the requesting peer
}

void Watch() {
    g_watchReady = S::WatchName(kUnscrew, kWatch, &OnUnscrew, nullptr) &&
        S::WatchName(kToolUse, kWatch, &OnToolUse, nullptr) &&
        S::WatchName(kPress, kWatch, &OnPress, nullptr) &&
        S::WatchName(kOverlap, kWatch, &OnOverlap, nullptr) &&
        S::WatchName(kPickup, kWatch, &CapturePickup, nullptr);
}

void Adopt(void* desk) {
    if (!g_applyPending || !desk) return;
    uint8_t attached = 0, loose = 0;
    if (!Read(desk, attached, loose)) return;
    if (g_turnArmed && !W::Allows(g_client, g_turn)) {
        CallDesk(desk, L"resetUnscrew");
        g_turnArmed = false;
    }
    if (!Repaint(desk, g_client.attached, g_client.loose)) return;
    for (int i = 0; i < W::kCount; ++i) {
        if (!(g_client.attached & W::Bit(i))) g_motion[i].active = false;
        if (g_client.refitPlate != i || (attached & W::Bit(i))) continue;
        auto& m = g_motion[i];
        m.from = g_client.refit;
        m.start = Clock::now();
        m.active = ReadRefitPose(Panel(desk, i), m.to);
    }
    g_applyPending = false;
    UE_LOGI("desk_panels: adopted attached=%x loose=%x", g_client.attached, g_client.loose);
}

void FinishPickup() {
    const int i = g_client.pickupPlate;
    const auto now = Clock::now();
    if (now < g_nextPickupTry || !W::Removable(i) || !g_client.pickupEid || g_applyPending ||
        now > g_pickupUntil || g_pickedRevision[i] == g_client.revisions[i]) return;
    void* actor = coop::remote_prop::ResolveLiveActorByEid(g_client.pickupEid);
    if (PlateProp(actor) != i) return;
    void* pawn = coop::players::Registry::Get().Local();
    ue_wrap::engine::MainPlayerGrabState hand{};
    if (!pawn || !E::ReadMainPlayerGrabState(pawn, hand)) return;
    if (hand.grabbingActor == actor) {
        g_pickedRevision[i] = g_client.revisions[i];
        UE_LOGI("desk_panels: native pickup confirmed for plate=%d eid=%u", i, g_client.pickupEid);
        return;
    }
    if (hand.grabbingActor) return;
    g_nextPickupTry = now + std::chrono::milliseconds(200);
    void* mesh = ue_wrap::prop::GetStaticMesh(actor);
    if (!mesh) return;
    // A fresh host birth can already have arrived on the coasting lane. The normal
    // native pickup refuses a parked component before the usual grab edge can take it.
    const bool wasSimulating = E::IsComponentSimulatingPhysics(mesh);
    if (!wasSimulating && !E::SetComponentSimulatePhysics(mesh, true)) return;
    // The same PhysicsHandle pickup the desk's native detach would call on its local player.
    void* fn = R::FindDispatchFunctionCached(R::ClassOf(pawn), L"pickupObjectDirect");
    ue_wrap::ParamFrame f(fn);
    if (f.valid() && f.Set<void*>(L"actor", actor) && f.Set<void*>(L"component", mesh))
        ue_wrap::Call(pawn, f);
    if (E::ReadMainPlayerGrabState(pawn, hand) && hand.grabbingActor == actor) {
        g_pickedRevision[i] = g_client.revisions[i];
        UE_LOGI("desk_panels: native pickup confirmed for plate=%d eid=%u", i, g_client.pickupEid);
    } else if (!wasSimulating) {
        E::SetComponentSimulatePhysics(mesh, false);
    }
}

void OfferSnapshots() {
    auto& s = *g_session;
    const auto now = Clock::now();
    for (int slot = 1; slot < net::kMaxPeers; ++slot) {
        auto& peer = g_peers[slot];
        if (const auto gen = s.peerGenerationForSlot(slot); gen != peer.generation) {
            peer = {};
            peer.generation = gen;
        }
        if (!s.IsSlotWorldReady(slot)) { peer.sent = false; continue; }
        W::State out = g_host;
        if (peer.sent) {
            const uint8_t refitted = out.attached & ~peer.last.attached;
            for (int i = 0; i < W::kCount; ++i) {
                const auto& m = g_hostRefits[i];
                if (!(refitted & W::Bit(i)) || !m.active || now - m.start > std::chrono::milliseconds(400)) continue;
                out.refitPlate = static_cast<uint8_t>(i);
                out.refit = m.from;
                break;
            }
            if (!W::Valid(out)) {
                out.refitPlate = W::kNoPlate;
                out.refit = {};
            }
        }
        if (now < peer.expires && W::Removable(peer.grantPlate) &&
            !(out.attached & W::Bit(peer.grantPlate))) {
            auto eid = coop::prop_element_tracker::GetPropElementIdForActor(peer.grant.Get());
            if (eid != 0 && eid != coop::element::kInvalidId) {
                out.pickupPlate = peer.grantPlate;
                out.pickupEid = eid;
            }
        }
        if (peer.sent && peer.last.attached == out.attached && peer.last.loose == out.loose &&
            peer.last.revisions == out.revisions && peer.last.pickupEid == out.pickupEid) continue;
        if (s.TrySendReliableToSlot(slot, net::ReliableKind::DeskPanelsState, &out, sizeof(out))) {
            peer.last = out;
            peer.sent = true;
        }
    }
}

void Detach(void* desk, uint8_t slot, int i, void* panel) {
    auto* player = coop::players::Registry::Get().Puppet(slot);
    if (!player || !player->valid()) return;
    auto* who = Field<void*>(desk, g_using);
    auto* looking = Field<int32_t>(desk, g_looking);
    auto* button = Field<void*>(desk, g_componentButton);
    void* puppet = player->GetActor();
    auto* input = Field<ArrayView<void>>(puppet, g_useInput);
    if (!who || !looking || !button || !input) return;
    // The desk binds its local release delegate during every native E press.
    // A remote replay should not leave a second observer on the puppet.
    const auto previousInput = *input;
    *input = {};
    void* oldPlayer = *who;
    void* oldButton = *button;
    const int32_t oldLooking = *looking;
    g_captureBirth.Reset();
    g_capturePlayer = puppet;
    g_capturePlate = i;
    ue_wrap::desk_press::Press(desk, g_capturePlayer, panel);
    g_capturePlayer = nullptr;
    g_capturePlate = -1;
    if (input->data) R::EngineFree(input->data);
    *input = previousInput;
    *who = oldPlayer;
    *button = oldButton;
    *looking = oldLooking;
    if (!g_captureBirth.Alive()) {
        UE_LOGW("desk_panels: native guest detach did not produce a transferable plate (plate=%d)", i);
        return;
    }
    auto& peer = g_peers[slot];
    peer.generation = g_session->peerGenerationForSlot(slot);
    peer.grant = g_captureBirth;
    peer.grantPlate = static_cast<uint8_t>(i);
    peer.expires = Clock::now() + kGrantLifetime;
    peer.clearSocketUntil = Clock::now() + std::chrono::milliseconds(500);
    // Native local pickup pulls the plate out of the socket immediately. A remote
    // pickup needs a round trip. Put its one canonical birth on the requester's side
    // before enrolling it, so falling physics cannot refit it during that gap.
    ue_wrap::FVector view{};
    const auto socket = E::GetComponentLocation(panel);
    if (E::ReadMainPlayerCameraLocation(puppet, view) || E::TryGetActorLocation(puppet, view)) {
        const float x = view.X - socket.X, y = view.Y - socket.Y;
        const float len = std::sqrt(x * x + y * y);
        if (len > 1.f) E::SetActorLocation(g_captureBirth.Get(), {
            socket.X + 75.f * x / len, socket.Y + 75.f * y / len, socket.Z + 5.f});
    }
    if (ue_wrap::desk_press::Member(desk, L"lookAtPanel") == panel)
        CallDesk(desk, L"resetUnscrew");
    g_captureBirth.Reset();
    UE_LOGI("desk_panels: host detached plate=%d for guest slot=%u", i, slot);
}

void ClearState() {
    g_haveHost = g_haveClient = g_applyPending = g_turnArmed = false;
    g_host = {};
    g_client = {};
    g_peers = {};
    g_pickedRevision = {};
    g_motion = {};
    g_hostRefits = {};
    g_captureBirth.Reset();
    g_pickupUntil = g_nextPickupTry = {};
}

}  // namespace

void Install(net::Session* session) {
    if (g_session != session) {
        ClearState();
        g_session = session;
        g_lastRevision = 0;
        g_world = ue_wrap::world_identity::Generation();
    }
    if (!g_watchReady) Watch();
}

void Reset() {
    ClearState();
    g_session = nullptr;
}

void Reseed(int slot) {
    if (slot > 0 && slot < net::kMaxPeers) {
        g_peers[slot].sent = false;
        g_peers[slot].grant.Reset();
        g_peers[slot].expires = {};
    }
}

void Tick() {
    if (!g_session) return;
    if (const auto gen = ue_wrap::world_identity::Generation(); g_world != gen) {
        g_world = gen;
        ClearState();
    }
    if (!g_watchReady) Watch();
    void* desk = Desk();
    if (g_session->role() == net::Role::Host) {
        if (desk && ObserveHost(desk)) OfferSnapshots();
    } else if (Joined()) {
        Adopt(desk);
        AdvanceRefit(desk);
        FinishPickup();
    }
}

void OnIntent(const void* bytes, size_t size, int sender) {
    if (!g_session || g_session->role() != net::Role::Host || !g_watchReady ||
        sender < 1 || sender >= net::kMaxPeers || !g_session->IsSlotWorldReady(sender) ||
        size != sizeof(W::Intent)) return;
    W::Intent p;
    std::memcpy(&p, bytes, sizeof(p));
    void* desk = Desk();
    if (!desk || !ObserveHost(desk) || !W::Allows(g_host, p)) return;
    const auto slot = static_cast<uint8_t>(sender);
    void* panel = Panel(desk, p.plate);
    if (!panel) return;
    const auto at = E::GetComponentLocation(panel);
    if (!coop::element::IntentTarget::ForClientIntent(*g_session, slot, kReach).AuthorizeSegment(at, at)) return;
    if (p.operation == W::Operation::Take) {
        Detach(desk, slot, p.plate, panel);
    } else {
        if (!coop::hand_item::HeldClassIs(slot, L"prop_screwdriver_C") &&
            !coop::hand_item::HeldClassIs(slot, L"prop_powertool_C")) return;
        const auto b = W::Bit(p.plate);
        const auto desired = static_cast<uint8_t>(p.operation == W::Operation::Loosen ? g_host.loose | b :
                                                  g_host.loose & ~b);
        if (!Repaint(desk, g_host.attached, desired)) return;
        if (ue_wrap::desk_press::Member(desk, L"lookAtPanel") == panel) CallDesk(desk, L"resetUnscrew");
        UE_LOGI("desk_panels: host turned plate=%u loose=%u for guest slot=%u",
                p.plate, p.operation == W::Operation::Loosen ? 1u : 0u, slot);
    }
    if (ObserveHost(desk)) OfferSnapshots();
}

void OnState(const void* bytes, size_t size, int sender) {
    if (!g_session || g_session->role() != net::Role::Client || sender != 0 || size != sizeof(W::State)) return;
    W::State p;
    std::memcpy(&p, bytes, sizeof(p));
    if (!W::Valid(p)) return;
    for (int i = 0; i < W::kCount; ++i)
        if (g_haveClient && p.revisions[i] < g_client.revisions[i]) return;
    if (!g_haveClient || g_client.attached != p.attached || g_client.loose != p.loose) g_applyPending = true;
    if (p.pickupEid && p.pickupEid != g_client.pickupEid) g_pickupUntil = Clock::now() + kGrantLifetime;
    g_client = p;
    g_haveClient = true;
    if (Joined()) Adopt(Desk());
}

}  // namespace coop::desk_panels_sync
