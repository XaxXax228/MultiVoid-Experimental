#include "coop/world/agrav_sync.h"
#include "coop/net/session.h"
#include "coop/net/protocol.h"
#include "coop/props/prop_drive_host.h"
#include "coop/element/registry.h"
#include "coop/props/prop_element_tracker.h"
#include "coop/props/trash_sweep.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/actors/sleep.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/component_calls.h"
#include "ue_wrap/core/field_io.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/core/ufunction_hook.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/engine/engine_mainplayer.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/world/world_singleton.h"

#include <chrono>
#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace coop::agrav_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace W = ue_wrap::world_identity;
namespace E = ue_wrap::engine;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr uint32_t kCue = 52;
constexpr uint32_t kPulseCue = 119;
constexpr float kNativePulseHz = 20.f;
UE_FACT_FN(kEventTick, "agrav_sync", L"trigger_agrav_C", L"ReceiveTick", Declared);
UE_FACT_FN(kGravity, "agrav_sync", L"PrimitiveComponent", L"SetEnableGravity", Declared);
net::Session* session = nullptr;
uint32_t generation = 0, revision = 0, received = 0;
View last{}, target{};
bool sent = false, applied = false, gravityHook = false;
bool hadReadyPeer = false;
Clock::time_point next{}, refresh{};
ue_wrap::CachedObjRef scene;
R::InstanceOffset pulseField(L"ime");
Clock::time_point pulseSample{}, nextPulse{};
float samplePhase = 0, sampleHz = 0, transitSeconds = 0;
uint32_t pulseReceived = 0;
bool pulseWatch = false;
int deltaOffset = -1;

float Fraction(float value) { return value - std::floor(value); }

// The Blueprint uses the same 20 Hz sawtooth for both ship materials and its
// cyan point light. Synchronize its input so its native rendering still runs.
ue_wrap::script_gate::Verdict BeforeEventTick(const ue_wrap::script_gate::Call& call) {
    constexpr auto run = ue_wrap::script_gate::Verdict::Run;
    if (!ue_wrap::game_thread::IsGameThread() || !session || !pulseReceived || !received || !target.light ||
        !call.locals || deltaOffset < 0 || !session->connected() || session->role() != net::Role::Client ||
        !scene.Is(call.object)) return run;
    const int off = pulseField.Of(call.object);
    const float delta = *reinterpret_cast<const float*>(call.locals + deltaOffset);
    if (off < 0 || !std::isfinite(delta) || delta < 0) return run;
    const float age = std::chrono::duration<float>(Clock::now() - pulseSample).count();
    if (age > 2.f) return run; // run the local oscillator until a fresh reference arrives
    const float wanted = samplePhase + (age + transitSeconds) * sampleHz;
    *reinterpret_cast<float*>(static_cast<uint8_t*>(call.object) + off) =
        Fraction(wanted - kNativePulseHz * delta);
    return run;
}

void AfterEventTick(const ue_wrap::script_gate::Call& call) {
    if (!ue_wrap::game_thread::IsGameThread() || !session || session->role() != net::Role::Host ||
        !scene.Is(call.object)) return;
    const int off = pulseField.Of(call.object);
    if (off < 0) return;
    const float phase = *reinterpret_cast<float*>(static_cast<uint8_t*>(call.object) + off);
    if (!(phase >= 0 && phase < 1)) return;
    samplePhase = phase;
    pulseSample = Clock::now();
}

void SendPulse(int slot) {
    const auto now = Clock::now();
    if (!pulseWatch || pulseSample == Clock::time_point{} || now - pulseSample > 500ms) return;
    const float hz = kNativePulseHz * ue_wrap::sleep::GetGlobalTimeDilation();
    if (!(hz >= 0 && hz <= 500.f)) return;
    const float phase = Fraction(samplePhase + std::chrono::duration<float>(now - pulseSample).count() * hz);
    if (!++revision) ++revision;
    const net::EventCuePayload msg{kPulseCue, phase, hz, 0.f, revision};
    const bool ok = slot < 0 ? session->SendReliable(net::ReliableKind::EventCue, &msg, sizeof(msg))
                             : session->SendReliableToSlot(slot, net::ReliableKind::EventCue, &msg, sizeof(msg));
    if (ok) nextPulse = now + 500ms;
}
struct MovedBody {
    ue_wrap::CachedObjRef part, owner;
    bool suspended = false, edge = true;
    uint32_t eid=0;
    Clock::time_point retryUntil{};
};
// Indexed by component, with a weak serial to reject recycled addresses. The native
// callback visits every member twice and a furnished base can have >1400 members.
std::unordered_map<void*,MovedBody> moved;
int gravityParam = -1;
unsigned liftedBodies = 0, releasedBodies = 0;

void* Member(void* owner, R::InstanceOffset& field) {
    if (!owner) return nullptr;
    const int off = field.Of(owner);
    if (off < 0) return nullptr;
    void* obj = *reinterpret_cast<void**>(static_cast<uint8_t*>(owner) + off);
    return obj && R::IsLive(obj) ? obj : nullptr;
}
void* Scene() {
    if (!W::CurrentWorld() || W::CurrentWorldKind() != W::WorldKind::Gameplay) return nullptr;
    if (void* actor = scene.Get()) if (scene.StampedWorld() == W::CurrentWorld()) return actor;
    static R::InstanceOffset eventer(L"eventer"), agrav(L"event_agrav");
    void* actor = Member(Member(ue_wrap::world_singleton::Gamemode(), eventer), agrav);
    if (!actor || W::WorldOf(actor) != W::CurrentWorld() ||
        !R::NameEquals(R::NameOf(R::ClassOf(actor)), L"trigger_agrav_C")) return nullptr;
    scene.Set(actor);
    return actor;
}
struct Parts { float* cloak; void* light; void* audio; };
bool Resolve(Parts& p) {
    void* actor = Scene();
    if (!actor) return false;
    static R::InstanceOffset aa(L"aa"), light(L"PointLight"), audio(L"arirHover_Cue");
    const int off = aa.Of(actor);
    if (off < 0) return false;
    p = {reinterpret_cast<float*>(static_cast<uint8_t*>(actor) + off), Member(actor, light), Member(actor, audio)};
    return p.audio != nullptr;
}
struct Bit {
    int offset = -1;
    uint8_t mask = 0;
    bool Read(void* obj, const wchar_t* name, bool& out) {
        out = false;
        if (!obj) return true; // the native finish destroys the camera light
        if (offset < 0 && !R::FindBoolProperty(R::ClassOf(obj), name, offset, mask)) return false;
        out = (static_cast<uint8_t*>(obj)[offset] & mask) != 0;
        return true;
    }
};
bool Read(const Parts& p, View& v) {
    static Bit visible, active;
    v.cloak = *p.cloak;
    return v.cloak >= 0 && v.cloak <= 1 && visible.Read(p.light, L"bVisible", v.light)
        && active.Read(p.audio, L"bIsActive", v.hover);
}
bool AttachLight(void* light) {
    static R::InstanceOffset parent(L"AttachParent");
    void* camera = ue_wrap::world_singleton::Find(L"PlayerCameraManager");
    void* root = camera ? E::RootComponentOf(camera) : nullptr;
    if (!root || !light) return false;
    if (Member(light, parent) == root) return true;
    ue_wrap::ParamFrame f(R::FindDispatchFunctionCached(R::ClassOf(light), L"K2_AttachToComponent"));
    if (!f.valid()) return false;
    f.Set<void*>(L"Parent", root); // zero attachment rules = KeepRelative, like the cooked script
    f.Set<bool>(L"bWeldSimulatedBodies", true);
    return ue_wrap::Call(light, f) && f.Get<bool>(L"ReturnValue");
}
void Apply(const View& v) {
    Parts p{}; View actual{};
    if (!Resolve(p) || !Read(p, actual)) return;
    *p.cloak = v.cloak; // ReceiveTick drives ship materials and the second light from this value.
    if (v.light) {
        if (AttachLight(p.light) && !actual.light) E::SetSceneComponentVisibility(p.light, true, false);
    } else if (actual.light) E::SetSceneComponentVisibility(p.light, false, false);
    if (actual.hover != v.hover) ue_wrap::component_calls::SetActive(p.audio, v.hover, false);
    applied = true;
}
void ChangeWorld() {
    (void)W::CurrentWorld();
    if (generation == W::Generation()) return;
    generation = W::Generation();
    scene.Reset(); moved.clear(); received = pulseReceived = 0; pulseSample = nextPulse = {}; liftedBodies = releasedBodies = 0; applied = sent = hadReadyPeer = false; next = {};
}
bool Same(const View& a, const View& b) {
    return a.cloak == b.cloak && a.light == b.light && a.hover == b.hover;
}
bool Send(int slot, const View& v) {
    if (!++revision) ++revision;
    const net::EventCuePayload p{kCue, v.cloak, float(v.light), float(v.hover), revision};
    return slot < 0 ? session->SendReliable(net::ReliableKind::EventCue, &p, sizeof(p))
                    : session->SendReliableToSlot(slot, net::ReliableKind::EventCue, &p, sizeof(p));
}
// The event toggles gravity on each selected component on the way up and again on release.
// Let the normal prop/clump channels carry the host trajectory at both edges.
void Track(void* component, bool suspended) {
    void* owner = R::OuterOf(component);
    if (!owner || W::WorldOf(owner) != W::CurrentWorld() ||
        !(ue_wrap::prop::IsDescendantOfProp(owner) || ue_wrap::prop::IsGarbageClump(owner))) return;
    auto& row = moved[component];
    if (row.part.Is(component)) {
        row.edge |= row.suspended != suspended;
        row.suspended = suspended;
        row.retryUntil=Clock::now()+8s;
        return;
    }
    row = {};
    row.part.Set(component); row.owner.Set(owner); row.suspended = suspended;
    row.retryUntil=Clock::now()+8s;
}
ue_wrap::script_gate::Verdict OnGravity(void* component, void* source, const uint8_t* params) {
    constexpr auto run = ue_wrap::script_gate::Verdict::Run;
    if (!ue_wrap::game_thread::IsGameThread() || !session || !params || gravityParam < 0 ||
        session->role() != net::Role::Host || !component || !scene.Is(source) ||
        scene.StampedWorld() != W::CurrentWorld()) return run;
    const bool suspended = !params[gravityParam];
    if (suspended) ++liftedBodies;
    else ++releasedBodies;
    Track(component,suspended);
    return run;
}
// The last client leaving resets the network subsystems while the host's native
// scene keeps running. Rebuild the live cohort from the exact components it gathered.
void RestoreBodies() {
    void* actor=Scene();
    static R::InstanceOffset comps(L"comps");
    const int off=actor ? comps.Of(actor) : -1;
    if (off<0) return;
    const auto& array=*reinterpret_cast<const ue_wrap::field_io::TArrayView*>(static_cast<uint8_t*>(actor)+off);
    if (!array.data || array.num<0 || array.num>array.max || array.num>16384) return;
    auto parts=reinterpret_cast<void* const*>(array.data);
    for (int i=0;i<array.num;++i) {
        void* part=parts[i];
        if (!part || !R::IsLive(part)) continue;
        ue_wrap::ParamFrame f(R::FindDispatchFunctionCached(R::ClassOf(part),L"IsGravityEnabled"));
        if (f.valid() && ue_wrap::Call(part,f) && !f.Get<bool>(L"ReturnValue")) Track(part,true);
    }
}
void UpdateBodies(bool peersReady, bool sceneActive, Clock::time_point now) {
    for (auto it=moved.begin(); it!=moved.end();) {
        auto& body=it->second;
        void* owner=body.owner.Get();
        if (!owner || !body.part.Get()) { it=moved.erase(it); continue; }
        // Other falling furniture can push a prop well after its first moment of
        // rest. Keep the normal pose authority through the scene and the first
        // six seconds after the hull, light and hover disappear.
        if (!body.suspended && sceneActive) body.retryUntil=now+6s;
        const bool keep=body.suspended || now<body.retryUntil;
        if (!peersReady) body.edge=true;
        else if (body.edge) {
            if (ue_wrap::prop::IsGarbageClump(owner)) {
                coop::trash_sweep::NotePushed(owner);
                body.edge=false;
            } else {
                const auto id=coop::prop_element_tracker::GetPropElementIdForActor(owner);
                if (coop::element::Registry::IsAllowedHostAllocatedEid(id)) {
                    body.eid=id;
                    coop::prop_drive_host::Coast(owner,"agrav");
                    body.edge=false;
                }
            }
        } else if (keep) coop::prop_drive_host::KeepCoasting(body.eid);
        if (!keep) it=moved.erase(it);
        else ++it;
    }

}
}
bool Inspect(View& view) { Parts p{}; return Resolve(p) && Read(p, view); }
bool InspectHull(float& outer, float& inner) {
    static R::InstanceOffset first(L"dynmat_0"), second(L"dynmat_1");
    static R::FName alpha{};
    if (!alpha.ComparisonIndex) alpha = ue_wrap::fname_utils::StringToFName(L"alpha");
    void* sceneActor = Scene();
    void* a = Member(sceneActor, first);
    void* b = Member(sceneActor, second);
    return a && b && alpha.ComparisonIndex && E::GetScalarParameterValue(a, alpha, outer) &&
           E::GetScalarParameterValue(b, alpha, inner) && std::isfinite(outer) && std::isfinite(inner);
}
void NativeGravityEdges(unsigned& lifted, unsigned& released) {
    lifted = liftedBodies; released = releasedBodies;
}
void Install(net::Session* s) {
    session = s; ChangeWorld();
    if (!s) return;
    const auto now = Clock::now();
    if (now < next) return;
    next = now + 100ms;
    if (!pulseWatch) {
        const auto fn = ue_wrap::facts::Resolve(kEventTick);
        if (fn) {
            deltaOffset = R::FindParamOffset(fn.Fn(), L"DeltaSeconds");
            if (deltaOffset >= 0)
                pulseWatch = ue_wrap::script_gate::WatchName(kEventTick, 0x4147504c, &BeforeEventTick, &AfterEventTick);
        }
    }
    if (s->role() == net::Role::Client) {
        if (s->connected() && received) Apply(target);
        return;
    }
    if (s->role() != net::Role::Host) return;
    View actual{};
    if (!Inspect(actual)) return;
    if (!gravityHook) {
        const auto fn = ue_wrap::facts::Resolve(kGravity);
        if (fn) {
            gravityParam = R::FindParamOffset(fn.Fn(),L"bGravityEnabled");
            if (gravityParam >= 0) gravityHook = ue_wrap::ufunction_hook::InstallPreHook(fn, &OnGravity, true);
        }
    }
    const bool peersReady = s->AnyWorldReadyPeer();
    if (peersReady && !hadReadyPeer && (actual.light || actual.cloak>0)) RestoreBodies();
    hadReadyPeer=peersReady;
    UpdateBodies(peersReady, actual.light || actual.hover || actual.cloak>0.01f, now);
    if (!peersReady) return;
    if ((!sent || !Same(last, actual) || now >= refresh) && Send(-1, actual)) {
        sent = true; last = actual; refresh = now + 15s;
    }
    if (actual.light && now >= nextPulse) SendPulse(-1);
}
bool OnCue(const net::EventCuePayload& p) {
    if (p.cueId == kPulseCue) {
        if (!session || !session->connected() || session->role() != net::Role::Client) return true;
        ChangeWorld();
        if (!p.occurrence || !(p.x >= 0.f && p.x < 1.f) || !(p.y >= 0.f && p.y <= 500.f) ||
            p.z != 0.f || (received && int32_t(p.occurrence - received) <= 0) ||
            (pulseReceived && int32_t(p.occurrence - pulseReceived) <= 0)) return true;
        const bool initial = !pulseReceived;
        pulseReceived = p.occurrence;
        samplePhase = p.x;
        sampleHz = p.y;
        transitSeconds = std::clamp(session->rttMsForSlot(0), 0, 500) * 0.0005f;
        pulseSample = Clock::now();
        if (initial)
            UE_LOGI("agrav: client received ship pulse phase=%.3f rate=%.2f Hz one-way estimate=%.1f ms",
                samplePhase, sampleHz, transitSeconds * 1000.f);
        return true;
    }
    if (p.cueId != kCue) return false;
    if (!session || !session->connected() || session->role() != net::Role::Client) return true;
    ChangeWorld();
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay || !p.occurrence ||
        (received && int32_t(p.occurrence - received) <= 0) ||
        !(p.x >= 0 && p.x <= 1) || !(p.y == 0 || p.y == 1) || !(p.z == 0 || p.z == 1)) return true;
    received = p.occurrence; target = {p.x, p.y != 0, p.z != 0}; next = {};
    if (!target.light) pulseReceived = 0;
    return true;
}
void OnJoin(int slot) {
    if (!session || session->role() != net::Role::Host) return;
    ChangeWorld(); View actual{};
    if (Inspect(actual) && Send(slot, actual) && actual.light) SendPulse(slot);
}
void Reset() {
    if (applied && ue_wrap::game_thread::IsGameThread() && scene.Get() &&
        scene.StampedWorld() == W::CurrentWorld()) Apply({});
    session = nullptr; scene.Reset(); moved.clear(); sent = applied = hadReadyPeer = false;
    revision = received = pulseReceived = 0; next = pulseSample = nextPulse = {};
}
}
