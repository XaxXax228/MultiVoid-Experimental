// coop/items/broom_stroke.cpp -- see coop/items/broom_stroke.h.

#include "coop/items/broom_stroke.h"

#include "coop/element/intent_authority.h"   // may this sender aim there
#include "coop/element/registry.h"
#include "coop/items/broom_push.h"           // the dispense window a `broomed` body opens
#include "coop/net/intent_bucket.h"
#include "coop/net/intent_queue.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "coop/player/hand_item.h"           // the sender's broom, as this peer mirrors it
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "coop/props/active_drive.h"         // NowMs
#include "coop/props/trash_pile_sync.h"      // NoteAuthoredDeath
#include "coop/world/world_actor_sync.h"

#include "ue_wrap/actors/broom.h"
#include "ue_wrap/actors/prop.h"             // IsTrashBitsPile / GetInteractableKeyString
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/game_thread.h"      // IsGameThread
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection_props.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/core/trace.h"
#include "ue_wrap/core/types.h"
#include "ue_wrap/core/ufunction_hook.h"
#include "ue_wrap/engine/engine.h"           // arm, and the holder's heading and velocity
#include "ue_wrap/engine/engine_mainplayer.h"
#include "ue_wrap/engine/hit_result.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <string>
#include <utility>

namespace coop::broom_stroke {
namespace {

namespace UP = ue_wrap::prop;
namespace E  = ue_wrap::engine;
namespace CT = ue_wrap::broom;
namespace sg = ue_wrap::script_gate;
namespace UH = ue_wrap::ufunction_hook;

// The session the role tests and the sender read; the verdicts carry none of their own.
std::atomic<coop::net::Session*> g_session{nullptr};

UE_FACT_FN(kRowStrokeNotify, "broom_stroke", nullptr, L"OnNotifyBegin_6E812E554132A6D770F1F3A21FF9EAC0", AnyClass);
UE_FACT_FN(kRowRakeNotify, "broom_stroke", nullptr, L"OnNotifyBegin_0F7346AF4815D1B767E7E1B865F06C02", AnyClass);
UE_FACT_FN(kRowFurrowAction, "broom_stroke", L"dirthole_rake_C", L"actionOptionIndex", Declared);
UE_FACT_FN(kRowArm, "broom_stroke", nullptr, L"arm", AnyClass);
// The dispenser pile's broom verb, declared on trashBitsPile_C. A stroke calls it once per pile it
// sweeps; the body pops up to three rolled props, spawns each as a real actor, decrements the pile's
// counters and destroys the pile on the last. Its `location` parameter is dead: the thunk writes it to
// the persistent frame and no instruction reads it back; the spawn transform is rolled from the pile's
// own component bounds.
UE_FACT_FN(kRowBroomed, "broom_stroke", nullptr, L"broomed", AnyClass);
UE_FACT_FN(kRowGetActorForwardVector, "broom_stroke", L"Actor", L"GetActorForwardVector", Declared);
UE_FACT_FN(kRowGetVelocity, "broom_stroke", L"Actor", L"GetVelocity", Declared);
UE_FACT_FN(kRowFurrowCollisionType, "broom_stroke", L"PrimitiveComponent", L"GetCollisionObjectType", Declared);
UE_FACT_FN(kRowFurrowTrace, "broom_stroke", L"KismetSystemLibrary", L"LineTraceSingleForObjects", Declared);

// This lane's watch tags, echoed back by the gate.
constexpr int kTagStroke  = 1;
constexpr int kTagArm     = 2;
constexpr int kTagBroomed = 3;
constexpr int kTagRake    = 4;
constexpr int kTagFurrowAction = 0x52414B45;

// A stroke's reach: the arm's default length and the sphere the stroke sweeps at the hit point. The
// arm is the held item's own row at runtime, so this is nominal; the authorizer's pose pad covers
// the difference, as it does for every intent.
constexpr float kBroomReachUU = 250.f;
constexpr float kFurrowMenuReachUU = 300.f;
constexpr coop::net::IntentBudget kFurrowRemoveBudget{4.f, 4.f};
constexpr size_t kMaxPendingFurrowRemovals = 4;
constexpr uint64_t kFurrowPoseWaitMs = 4000;

// The push multiplies the heading by the broom's force, so a heading longer than a unit vector
// would push harder than any stroke can. It need not be level: a seated player's actor takes its
// seat's pitch and roll, and a broom swings seated. No pawn's velocity passes its physics volume's
// terminal velocity, UE's default 4000 cm/s.
constexpr float kHeadingUnitTolerance = 0.01f;
constexpr float kMaxHolderVelocityCmS = 4000.f;

// A client's strokes wait their turn in a queue per slot, and a slot runs at most one a tick, no
// faster than a token bucket refills: three in hand and three a second after. A held button
// notifies once a second, and each stroke costs the host a trace, three sphere overlaps and the
// spawns. A stall on either end delivers a backlog in one reliable drain; run there, it stalls a
// frame, and refused past a burst, it drops strokes the client swung honestly. So a backlog waits,
// ten strokes of it at most, and only a stroke past a full queue is refused, said at most every ten
// seconds per slot.
constexpr coop::net::IntentBudget kStrokeBudget{3.f, 3.f};
constexpr size_t   kMaxPendingStrokes = 10;
constexpr uint64_t kMirrorWaitMs       = 1250;
constexpr uint64_t kRefusalSayMs      = 10000;
struct StrokeBucket { coop::net::IntentBucket rate; uint64_t nextSayMs = 0; };
StrokeBucket g_rate[coop::net::kMaxPeers];
struct PendingFurrowRemove {
    coop::element::ElementId eid;
    ue_wrap::CachedObjRef actor;
    uint32_t world;
    uint64_t expires;
};
coop::net::IntentQueue<PendingFurrowRemove> g_furrowRemovals[coop::net::kMaxPeers];
struct PendingStroke {
    coop::net::BroomStrokePayload payload;
    CT::Tool tool;
    uint32_t holdGeneration;
    uint64_t mirrorDeadline;
};
std::deque<PendingStroke> g_pending[coop::net::kMaxPeers];

// Each watch registers once: a refusal is permanent (a full table, or a gate that did not
// install), so it is said once and never retried. The stroke and `arm` watches are the ones a
// stroke needs on either role; `broomed` only matters on the host, and its absence costs nothing
// else.
enum class Reg : uint8_t { Pending, Registered, Refused };
Reg  g_regStroke = Reg::Pending, g_regRake = Reg::Pending, g_regArm = Reg::Pending, g_regBroomed = Reg::Pending;
Reg  g_regFurrowAction = Reg::Pending;
bool g_live = false;              // the stroke and arm watches have resolved their names
bool g_rakeLive = false;
int g_rakeLiveTries = 0;
bool g_liveAbsent = false;        // registered, and the gate never made them live
int  g_nameTries = 0, g_liveTries = 0;
bool g_namesAbsent = false;
constexpr int kMaxTries = 600;    // ten seconds of pump ticks: a name the engine can build resolves at once

// Reserve the native seams on host setup, before gameplay can fill the shared hook table.
// Both stay disarmed outside an authorized remote stroke.
bool  g_readsInstalled = false;
bool  g_readsRefused   = false;
void* g_fwdFn = nullptr;
void* g_velFn = nullptr;
int32_t g_rakeHitSize = 0;
bool g_altSeamInstalled = false;
bool g_altSeamRefused = false;

// What a host answers while it runs a client's stroke: open only for that call, and matched to the
// reads the stroke makes of its holder -- the holder's, from the broom's own graph.
struct Substitution {
    bool             open = false;
    void*            tool = nullptr;
    void*            holder = nullptr;
    void*            headingActor = nullptr;
    ue_wrap::FVector start{}, end{}, heading{}, velocity{};
    int              aims = 0, headings = 0, velocities = 0, unwritable = 0;
    bool             refuseFurrow = false;
};
Substitution g_sub;

// What the lane did this session. Game-thread serial, so plain ints.
int g_refused = 0, g_sent = 0, g_unaimed = 0, g_received = 0, g_run = 0, g_denied = 0,
    g_misaimed = 0, g_pushesAnswered = 0;
int g_rakeSent = 0, g_rakeRun = 0;

bool IsClientSession(coop::net::Session* s) {
    return s && s->connected() && s->role() != coop::net::Role::Host;
}

bool IsHostSession(coop::net::Session* s) {
    return s && s->connected() && s->role() == coop::net::Role::Host;
}

sg::Verdict OnFurrowAction(const sg::Call& call) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!IsClientSession(s) || !CT::IsFurrow(call.object) ||
        !coop::world_actor_sync::IsMirroredActor(call.object)) return sg::Verdict::Run;
    static ue_wrap::reflection::ParamOffset action(L"action"), player(L"player");
    const int actOff = action.Of(call.function);
    if (!call.locals || actOff < 0) return sg::Verdict::Cancel;
    if (call.locals[actOff] != CT::kRemoveFurrowAction) return sg::Verdict::Run;
    const int playerOff = player.Of(call.function);
    void* source = nullptr;
    if (playerOff >= 0) std::memcpy(&source, call.locals + playerOff, sizeof(source));
    if (!source || !coop::players::Registry::Get().IsLocal(source)) return sg::Verdict::Cancel;
    const auto eid = coop::element::Registry::Get().EidForActor(call.object);
    if (coop::element::Registry::IsAllowedHostAllocatedEid(eid)) {
        const uint32_t wire = static_cast<uint32_t>(eid);
        if (s->SendReliable(coop::net::ReliableKind::RakeFurrowRemove, &wire, sizeof(wire)))
            UE_LOGI("[RAKE-FURROW] CLIENT requested native removal eid=%u", wire);
    }
    return sg::Verdict::Cancel;
}

// Resolve each tool's layout before its first stroke. The host's sweep seam needs the broom's
// pile local during the loop. A client sends the clean notify's inputs and cancels that body.
sg::Verdict OnStrokeNotify(const sg::Call& call) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->connected()) return sg::Verdict::Run;
    const CT::Tool tool = CT::Identify(call.object);
    if (tool == CT::Tool::None || (call.tag == kTagRake) != (tool == CT::Tool::Rake)) return sg::Verdict::Run;
    const bool layout = CT::ResolveLayout(call.object);
    if (!IsClientSession(s)) return sg::Verdict::Run;
    // With no layout the stroke cannot be told from the other names, and running it would author
    // the host's world; the resolve has said why once.
    if (!layout) return sg::Verdict::Cancel;
    if (!CT::IsStrokeNotify(call.object, call.locals)) return sg::Verdict::Run;
    ++g_refused;
    void* holder = coop::players::Registry::Get().Local();
    if (!holder || coop::hand_item::LocalHandActor() != call.object ||
        (tool == CT::Tool::Broom && CT::ReadHolder(call.object) != holder)) return sg::Verdict::Cancel;
    ue_wrap::FVector start{}, end{};
    if (!E::ReadMainPlayerArm(holder, start, end)) {
        // The stroke would have aimed from nowhere and hit nothing, so nothing is lost by not
        // sending it.
        if (++g_unaimed <= 3)
            UE_LOGW("[BROOM-STROKE] CLIENT stroke on %p refused with no aim to send (holder=%p)",
                    call.object, holder);
        return sg::Verdict::Cancel;
    }
    // The broom pushes along its holder's heading; rake furrows use the rake's own heading.
    const bool rake = tool == CT::Tool::Rake;
    const ue_wrap::FVector heading = E::GetActorForwardVector(rake ? call.object : holder);
    // The rake uses the first velocity field for input_alt. Its graph reads no velocity.
    const ue_wrap::FVector velocity = rake ? ue_wrap::FVector{CT::RakeGridSnap(holder) ? 1.f : 0.f, 0.f, 0.f}
                                         : E::GetActorVelocity(holder);
    coop::net::BroomStrokePayload p{};
    p.startX = start.X;     p.startY = start.Y;     p.startZ = start.Z;
    p.endX = end.X;         p.endY = end.Y;         p.endZ = end.Z;
    p.fwdX = heading.X;     p.fwdY = heading.Y;     p.fwdZ = heading.Z;
    p.velX = velocity.X;    p.velY = velocity.Y;    p.velZ = velocity.Z;
    // Both messages share the reliable lane. The first stroke after a quick equip must arrive
    // behind the hand announcement even if the periodic hand read has not run yet.
    coop::hand_item::AnnounceHeldNow(*s, holder, call.object);
    if (!s->SendReliable(coop::net::ReliableKind::BroomStroke, &p, sizeof(p))) return sg::Verdict::Cancel;
    ++g_sent;
    if (tool == CT::Tool::Rake && ++g_rakeSent <= 3)
        UE_LOGI("[RAKE-STROKE] CLIENT clean notify #%d sent aim=(%.2f,%.2f,%.2f)->(%.2f,%.2f,%.2f)",
                g_rakeSent, start.X, start.Y, start.Z, end.X, end.Y, end.Z);
    // The first three only: a held broom swings as often as its montage notifies.
    if (g_refused <= 3)
        UE_LOGI("[BROOM-STROKE] CLIENT stroke #%d refused and sent -- (%.0f,%.0f,%.0f) -> (%.0f,%.0f,%.0f), "
                "heading (%.3f,%.3f,%.3f), velocity (%.0f,%.0f,%.0f)", g_refused, start.X, start.Y,
                start.Z, end.X, end.Y, end.Z, heading.X, heading.Y, heading.Z, velocity.X, velocity.Y,
                velocity.Z);
    return sg::Verdict::Cancel;
}

// The host's answer to the stroke's `arm`: the client's segment instead of the host's camera.
// Anything else that calls `arm` -- the host's own look-at trace every frame -- runs as written.
sg::Verdict OnArm(const sg::Call& call) {
    if (!g_sub.open || call.object != g_sub.holder || call.callerObject != g_sub.tool)
        return sg::Verdict::Run;
    int32_t startOff = -1, endOff = -1;
    std::uint8_t* start = nullptr;
    std::uint8_t* end = nullptr;
    if (E::MainPlayerArmOutOffsets(call.function, startOff, endOff)) {
        start = sg::OutParamPtr(call, startOff);
        end = sg::OutParamPtr(call, endOff);
    }
    if (!start || !end) {
        // Never Run here: the body would aim the client's stroke with the host's camera.
        ++g_sub.unwritable;
        return sg::Verdict::Cancel;
    }
    std::memcpy(start, &g_sub.start, sizeof(g_sub.start));
    std::memcpy(end, &g_sub.end, sizeof(g_sub.end));
    ++g_sub.aims;
    return sg::Verdict::Cancel;
}

// The host's answers to the push's reads of its holder: the client's heading and velocity, written
// into the result the broom's graph reads when the call returns.
void OnHolderForward(void* context, void* source, void* /*result*/) {
    // A worker thread's animation update reaches these natives too, and is never the stroke.
    if (!ue_wrap::game_thread::IsGameThread()) return;
    if (!g_sub.open || context != g_sub.headingActor || source != g_sub.tool) return;
    if (void* r = UH::CurrentResult()) {
        std::memcpy(r, &g_sub.heading, sizeof(g_sub.heading));
        ++g_sub.headings;
    }
}

void OnHolderVelocity(void* context, void* source, void* /*result*/) {
    if (!ue_wrap::game_thread::IsGameThread()) return;
    if (!g_sub.open || context != g_sub.holder || source != g_sub.tool) return;
    if (void* r = UH::CurrentResult()) {
        std::memcpy(r, &g_sub.velocity, sizeof(g_sub.velocity));
        ++g_sub.velocities;
    }
}

// A dispenser pile the host strikes may be the pile's last stroke, and when the stroke is a
// client's the pile dies beside that client, wherever the host's camera is. The depletion watch
// judges a death it cannot see by that camera, so the host names the pile first. The trash the body
// then knocks out of the pile is caught while it runs.
sg::Verdict OnBroomed(const sg::Call& call) {
    if (!IsHostSession(g_session.load(std::memory_order_acquire)) || !UP::IsTrashBitsPile(call.object))
        return sg::Verdict::Run;
    const std::wstring key = UP::GetInteractableKeyString(call.object);   // a raw field read
    if (!key.empty() && key != L"None") coop::trash_pile_sync::NoteAuthoredDeath(key);
    coop::broom_push::OnDispenseBegin(call.object);
    return sg::Verdict::Run;
}

void OnBroomedDone(const sg::Call& /*call*/) {
    coop::broom_push::OnDispenseEnd();
}

void RegisterOnce(Reg& reg, const ue_wrap::facts::Function& row, int tag, sg::PreFn pre,
                  sg::PostFn post = nullptr) {
    if (reg != Reg::Pending) return;
    if (sg::WatchName(row, tag, pre, post)) { reg = Reg::Registered; return; }
    reg = Reg::Refused;
    UE_LOGE("[BROOM-STROKE] the script-body gate refused the watch on '%ls'", row.Name());
}

void InstallReadSeams() {
    const ue_wrap::facts::Resolved fwd = ue_wrap::facts::Resolve(kRowGetActorForwardVector);
    const ue_wrap::facts::Resolved vel = ue_wrap::facts::Resolve(kRowGetVelocity);
    g_fwdFn = fwd.Fn();
    g_velFn = vel.Fn();
    if (!fwd || !vel) return;   // the Actor class resolves at boot; asked again next stroke
    const bool a = UH::InstallPostHook(fwd, &OnHolderForward, /*armed=*/false);
    const bool b = UH::InstallPostHook(vel, &OnHolderVelocity, /*armed=*/false);
    if (!a || !b) {
        g_readsRefused = true;
        UE_LOGE("[BROOM-STROKE] the heading/velocity seams did not install (forward=%d velocity=%d)",
                a ? 1 : 0, b ? 1 : 0);
        return;
    }
    g_readsInstalled = true;
    UE_LOGI("[BROOM-STROKE] native heading and velocity seams installed, disarmed between strokes");
}

// A token for `slot`'s next stroke, when its bucket holds one.
bool TakeToken(uint8_t slot) { return g_rate[slot].rate.Take(kStrokeBudget, coop::active_drive::NowMs()); }

float Length(const ue_wrap::FVector& v) { return std::sqrt(v.X * v.X + v.Y * v.Y + v.Z * v.Z); }

void Deny(uint8_t slot, const char* why) {
    if (++g_denied <= 3) UE_LOGW("[BROOM-STROKE] DENIED slot=%u -- %s", slot, why);
}

CT::Tool HeldTool(uint8_t slot) {
    for (CT::Tool tool : {CT::Tool::Broom, CT::Tool::Rake}) {
        if (coop::hand_item::HeldClassIs(slot, CT::ClassName(tool))) return tool;
    }
    return CT::Tool::None;
}

bool ProjectRakeGrid(void* component, const ue_wrap::FVector& hit, ue_wrap::FVector& out) {
    const auto snap = [](float coord) {
        constexpr float grid = 25.f;
        return std::floor((coord + grid / 2.f) / grid) * grid;
    };
    return CT::TraceRakeGround(component, {snap(hit.X), snap(hit.Y), snap(hit.Z)}, out);
}

bool PrepareRakeGround(void* tool, const ue_wrap::FVector& start, const ue_wrap::FVector& end,
                       bool snap, ue_wrap::FVector& previous, bool& refuseFurrow) {
    if (!CT::ReadRakeGround(tool, previous)) return false;
    ue_wrap::trace::Hit hit{};
    if (!ue_wrap::trace::LineHitStatDyn(tool, start, end, &hit)) return false;

    // The clean graph spawns at the preview's position on the hit component.
    ue_wrap::FVector ground = hit.blocked ? hit.point : end;
    if (hit.blocked) {
        if (snap) {
            if (!hit.component || !ProjectRakeGrid(hit.component, hit.point, ground)) {
                refuseFurrow = true;
                return true;
            }
        } else if (hit.component) {
            ue_wrap::FVector surface{};
            if (CT::TraceRakeGround(hit.component, hit.point, surface)) ground = surface;
        }
    }
    return CT::WriteRakeGround(tool, ground);
}

// Run a stroke on the host's mirror of the sender's equipped cleaning tool.
void RunStroke(coop::net::Session& session, const PendingStroke& pending, uint8_t senderSlot) {
    const auto& p = pending.payload;
    const bool rake = pending.tool == CT::Tool::Rake;
    const ue_wrap::FVector start{p.startX, p.startY, p.startZ}, end{p.endX, p.endY, p.endZ};
    const ue_wrap::FVector heading{p.fwdX, p.fwdY, p.fwdZ}, velocity{p.velX, p.velY, p.velZ};
    void* tool = coop::hand_item::MirrorActorForSlot(senderSlot);
    coop::RemotePlayer* rp = coop::players::Registry::Get().Puppet(senderSlot);
    void* holder = (rp && rp->valid()) ? rp->GetActor() : nullptr;
    // MTA answers a client's refused request to act (VEHICLE_ATTEMPT_FAILED and its siblings,
    // reference/mtasa-blue/Server/mods/deathmatch/logic/CGame.cpp:3042), because a denied request
    // there leaves the client holding a wrong belief. This lane deliberately stays silent: the client
    // cancelled its own stroke before sending, so a denial leaves nothing diverged, only a swing
    // that did nothing.
    if (!g_readsInstalled && !g_readsRefused) InstallReadSeams();
    const char* why = nullptr;
    if (!(rake ? g_rakeLive : g_live) || !sg::IsEnabled()) why = "the stroke's watches are not live here";
    else if (!g_readsInstalled) why = "the holder's heading and velocity cannot be answered here";
    else if (CT::Identify(tool) != pending.tool) why = "the sender's equipped tool mirror is unavailable";
    else if (!holder) why = "the sender has no body here";
    else if (!CT::ResolveLayout(tool)) why = "the cleaning tool's layout is not in this build";
    if (why) { Deny(senderSlot, why); return; }
    const auto tok = coop::element::IntentTarget::ForClientIntent(session, senderSlot, kBroomReachUU);
    const coop::element::IntentSubject sub = tok.AuthorizeSegment(start, end);
    if (!sub) {
        if (++g_denied <= 3)
            UE_LOGW("[BROOM-STROKE] DENIED slot=%u -- REASON=%s (dist=%.0f allowed=%.0f)", senderSlot,
                    coop::element::OutcomeName(sub.outcome), sub.distUU, sub.reachUU);
        return;
    }
    ue_wrap::FVector prevGround{};
    bool refuseFurrow = false;
    if (rake && !PrepareRakeGround(tool, start, end, p.velX == 1.f, prevGround, refuseFurrow)) {
        Deny(senderSlot, "the host could not resolve the rake's terrain preview");
        return;
    }
    if (refuseFurrow && !g_altSeamInstalled) {
        Deny(senderSlot, "the host could not guard the invalid rake grid point");
        return;
    }
    // Restore the tool's local fields and disarm the read seams after the native stroke.
    void* prevHolder = CT::ReadHolder(tool);
    CT::WriteHolder(tool, holder);
    g_sub = Substitution{};
    g_sub.open = true;
    g_sub.tool = tool;
    g_sub.holder = holder;
    g_sub.headingActor = rake ? tool : holder;
    g_sub.start = start;
    g_sub.end = end;
    g_sub.heading = heading;
    g_sub.velocity = velocity;
    g_sub.refuseFurrow = refuseFurrow;
    UH::SetArmed(g_fwdFn, &OnHolderForward, true);
    if (!rake) UH::SetArmed(g_velFn, &OnHolderVelocity, true);
    const bool dispatched = CT::FireStroke(tool);
    UH::SetArmed(g_fwdFn, &OnHolderForward, false);
    if (!rake) UH::SetArmed(g_velFn, &OnHolderVelocity, false);
    const Substitution done = g_sub;
    g_sub = Substitution{};
    CT::WriteHolder(tool, prevHolder);
    if (rake && !refuseFurrow) CT::WriteRakeGround(tool, prevGround);
    ++g_run;
    // Every body the push moves reads the heading and the velocity once each.
    if (!dispatched || done.aims != 1 || done.unwritable > 0 || (!rake && done.headings != done.velocities)) {
        if (++g_misaimed <= 3)
            UE_LOGW("[BROOM-STROKE] slot=%u stroke did not run as sent (dispatched=%d aims=%d "
                    "unwritable=%d headings=%d velocities=%d)", senderSlot, dispatched ? 1 : 0,
                    done.aims, done.unwritable, done.headings, done.velocities);
        return;
    }
    if (rake) {
        if (++g_rakeRun <= 3)
            UE_LOGI("[RAKE-STROKE] EXEC slot=%u on rake %p -- aimed as sent, %d furrow heading read(s)",
                    senderSlot, tool, done.headings);
        return;
    }
    g_pushesAnswered += done.headings;
    if (g_run <= 3)
        UE_LOGI("[BROOM-STROKE] EXEC slot=%u on broom %p (dist=%.0f allowed=%.0f) -- aimed as sent, %d "
                "push(es) given the client's heading and velocity", senderSlot, tool, sub.distUU,
                sub.reachUU, done.headings);
}

// Only the terrain branch asks for the collision object type. Leaf and scrap actions
// return earlier in the native graph.
void OnFurrowCollisionType(void* component, void* source, void*) {
    namespace R = ue_wrap::reflection;
    if (!ue_wrap::game_thread::IsGameThread() || CT::Identify(source) != CT::Tool::Rake) return;
    auto* kind = static_cast<uint8_t*>(UH::CurrentResult());
    constexpr uint8_t worldStatic = 0, worldDynamic = 1;
    if (!kind || *kind != worldStatic) return;

    const auto frame = UH::CurrentCallerFrame();
    if (!frame.function || !frame.locals ||
        !R::NameEquals(R::NameOf(frame.function), L"ExecuteUbergraph_prop_rake")) return;

    if (g_sub.open) {
        if (source == g_sub.tool && g_sub.refuseFurrow) {
            *kind = worldDynamic;
            UE_LOGI("[RAKE-ALT] HOST refused the guest's unsupported grid point");
        }
        return;
    }

    auto* session = g_session.load(std::memory_order_acquire);
    if (!session || session->role() != net::Role::Host || !session->running()) return;
    void* holder = CT::ReadHolder(source);
    if (!holder || !coop::players::Registry::Get().IsLocal(holder) || !CT::RakeGridSnap(holder)) return;

    const int32_t hitOff = R::FindPropertyOffset(frame.function, L"CallFunc_LineTraceSingleForObjects_OutHit");
    ue_wrap::hit_result::Hit hit{};
    ue_wrap::FVector surface{};
    if (hitOff >= 0 && ue_wrap::hit_result::Parse(frame.locals + hitOff, g_rakeHitSize, &hit) &&
        hit.blocking && hit.component == component && ProjectRakeGrid(component, hit.location, surface) &&
        CT::WriteRakeGround(source, surface)) return;

    *kind = worldDynamic;
    UE_LOGI("[RAKE-ALT] HOST refused its unsupported grid point");
}

void InstallRakeAltSeam() {
    if (g_altSeamInstalled || g_altSeamRefused) return;
    const auto collision = ue_wrap::facts::Resolve(kRowFurrowCollisionType);
    const auto trace = ue_wrap::facts::Resolve(kRowFurrowTrace);
    if (!collision || !trace || !ue_wrap::hit_result::Readable()) return;
    g_rakeHitSize = ue_wrap::reflection::FindParamSize(trace.Fn(), L"OutHit");
    g_altSeamInstalled = g_rakeHitSize > 0 &&
        ue_wrap::reflection::FindParamSize(collision.Fn(), L"ReturnValue") == sizeof(uint8_t) &&
        UH::InstallPostHook(collision, &OnFurrowCollisionType, true, UH::PostResult::Scalar);
    if (!g_altSeamInstalled) {
        g_altSeamRefused = true;
        UE_LOGE("[RAKE-ALT] the native terrain guard failed to install");
    }
}

}  // namespace

void Install(coop::net::Session* session) {
    g_session.store(session, std::memory_order_release);  // re-cache every call (reconnect)
    RegisterOnce(g_regFurrowAction, kRowFurrowAction, kTagFurrowAction, &OnFurrowAction);
    if (session && session->role() == coop::net::Role::Host) {
        if (!g_readsInstalled && !g_readsRefused) InstallReadSeams();
        InstallRakeAltSeam();
    }
    const bool broomSettled = g_live || g_liveAbsent || g_regStroke == Reg::Refused;
    const bool rakeSettled = g_rakeLive || g_rakeLiveTries >= kMaxTries || g_regRake == Reg::Refused;
    if (g_namesAbsent || (broomSettled && rakeSettled && g_regBroomed != Reg::Pending)) return;
    if (!CT::ResolveNames()) {
        if (++g_nameTries >= kMaxTries) {
            g_namesAbsent = true;
            UE_LOGE("[BROOM-STROKE] the broom's names did not resolve after %d tries -- for the rest of "
                    "this process no stroke is refused or run for a remote player", g_nameTries);
        }
        return;
    }
    RegisterOnce(g_regStroke, kRowStrokeNotify, kTagStroke, &OnStrokeNotify);
    RegisterOnce(g_regRake, kRowRakeNotify, kTagRake, &OnStrokeNotify);
    RegisterOnce(g_regArm, kRowArm, kTagArm, &OnArm);
    RegisterOnce(g_regBroomed, kRowBroomed, kTagBroomed, &OnBroomed, &OnBroomedDone);
    if (g_regArm != Reg::Registered) return;
    // A name watch is inert until the gate turns its literal into a name, and the resolve is shared,
    // so this lane drives it rather than waiting on another consumer's tick.
    sg::ResolvePendingNames();
    const bool armLive = sg::NameWatchLive(kRowArm, kTagArm);
    if (!broomSettled && g_regStroke == Reg::Registered) {
        if (armLive && sg::NameWatchLive(kRowStrokeNotify, kTagStroke)) {
            g_live = true;
            UE_LOGI("[BROOM-STROKE] watching the stroke, arm and '%ls' by name -- on a client every "
                    "stroke is the host's", kRowBroomed.Name());
        } else if (++g_liveTries >= kMaxTries) {
            g_liveAbsent = true;
            UE_LOGE("[BROOM-STROKE] the stroke and arm watches never went live after %d tries", g_liveTries);
        }
    }
    if (!rakeSettled && g_regRake == Reg::Registered) {
        if (armLive && sg::NameWatchLive(kRowRakeNotify, kTagRake)) {
            g_rakeLive = true;
            UE_LOGI("[RAKE-STROKE] watching the rake's clean notify and arm by name");
        } else if (++g_rakeLiveTries >= kMaxTries) {
            UE_LOGE("[RAKE-STROKE] the stroke and arm watches never went live after %d tries", g_rakeLiveTries);
        }
    }
}

namespace {

net::Served RunFurrowRemove(net::Session& session, const PendingFurrowRemove& request, uint8_t slot) {
    using namespace coop::element;
    using net::Served;
    namespace W = ue_wrap::world_identity;
    void* world = W::CurrentWorld();
    if (!world || request.actor.StampedWorld() != world || request.world != W::Generation() ||
        !session.IsSlotWorldReady(slot) || coop::active_drive::NowMs() >= request.expires ||
        !request.actor.Alive()) return Served::Done;

    // Reliable input can arrive before the first pose that creates this guest's puppet.
    const auto* puppet = coop::players::Registry::Get().Puppet(slot);
    void* holder = puppet && puppet->valid() && puppet->HasPose() ? puppet->GetActor() : nullptr;
    if (!holder || W::WorldOf(holder) != world) return Served::Wait;

    float reach = kFurrowMenuReachUU;
    float nativeReach = 0.f;
    if (E::ReadMainPlayerArmLength(holder, nativeReach) && std::isfinite(nativeReach) &&
        nativeReach > 0.f && nativeReach < 1000.f) reach = nativeReach;
    const auto target = IntentTarget::ForClientIntent(session, slot, reach).Resolve(request.eid, ElementType::WorldActor);
    if (target.outcome == IntentOutcome::NoBody) return Served::Wait;
    if (target && request.actor.Is(target.actor) && CT::RemoveFurrow(target.actor, holder))
        UE_LOGI("[RAKE-FURROW] HOST ran native removal eid=%u for slot=%u", request.eid, slot);
    return Served::Done;
}

}  // namespace

void OnRakeFurrowRemove(coop::net::Session& session, uint32_t eid, uint8_t senderSlot) {
    using namespace coop::element;
    if (session.role() != net::Role::Host || senderSlot == 0 || senderSlot >= net::kMaxPeers ||
        !session.IsSlotWorldReady(senderSlot) || !Registry::IsAllowedHostAllocatedEid(eid)) return;

    auto& queue = g_furrowRemovals[senderSlot];
    if (queue.size() >= kMaxPendingFurrowRemovals) return;
    auto* row = Registry::Get().Get(eid);
    if (!row || row->GetType() != ElementType::WorldActor) return;
    void* actor = row->GetActor();
    void* world = ue_wrap::world_identity::CurrentWorld();
    if (!world || !ue_wrap::reflection::IsLiveByIndex(actor, row->GetInternalIdx()) ||
        !CT::IsFurrow(actor) || ue_wrap::world_identity::WorldOf(actor) != world) return;

    PendingFurrowRemove request{eid, {}, ue_wrap::world_identity::Generation(),
                                 coop::active_drive::NowMs() + kFurrowPoseWaitMs};
    request.actor.Set(actor);
    if (queue.Push(std::move(request), kMaxPendingFurrowRemovals)) {
        const auto* puppet = coop::players::Registry::Get().Puppet(senderSlot);
        if (!puppet || !puppet->HasPose())
            UE_LOGI("[RAKE-FURROW] HOST waiting on first pose for removal eid=%u slot=%u", eid, senderSlot);
    }
}

void OnBroomStroke(coop::net::Session& session, const coop::net::BroomStrokePayload& p,
                   uint8_t senderSlot) {
    if (session.role() != coop::net::Role::Host || senderSlot == 0 || senderSlot >= coop::net::kMaxPeers) return;
    ++g_received;
    const ue_wrap::FVector heading{p.fwdX, p.fwdY, p.fwdZ};
    if (std::fabs(Length(heading) - 1.f) > kHeadingUnitTolerance) {
        Deny(senderSlot, "a heading that is not a unit vector");
        return;
    }
    coop::hand_item::ApplyOwedNow(session, senderSlot);
    // The reliable hand announcement preceding this payload determines which tool authored it.
    const CT::Tool tool = HeldTool(senderSlot);
    if (tool == CT::Tool::None) {
        Deny(senderSlot, "the sender has no equipped cleaning tool");
        return;
    }
    if (tool == CT::Tool::Rake) {
        if ((p.velX != 0.f && p.velX != 1.f) || p.velY != 0.f || p.velZ != 0.f) {
            Deny(senderSlot, "invalid rake grid input");
            return;
        }
    } else if (Length({p.velX, p.velY, p.velZ}) > kMaxHolderVelocityCmS) {
        Deny(senderSlot, "a velocity past terminal");
        return;
    }
    auto& q = g_pending[senderSlot];
    if (q.size() < kMaxPendingStrokes) {
        q.push_back({p, tool, coop::hand_item::HoldGeneration(senderSlot),
                     coop::active_drive::NowMs() + kMirrorWaitMs});
        return;
    }
    StrokeBucket& b = g_rate[senderSlot];
    const uint64_t now = coop::active_drive::NowMs();
    ++g_denied;
    if (now >= b.nextSayMs) {
        b.nextSayMs = now + kRefusalSayMs;
        UE_LOGW("[BROOM-STROKE] slot %u is sending strokes faster than the host runs them, %.0f a second "
                "-- refusing strokes past a queue of %zu", static_cast<unsigned>(senderSlot),
                kStrokeBudget.perSecond, kMaxPendingStrokes);
    }
}

void Tick(coop::net::Session& session) {
    if (session.role() != coop::net::Role::Host) return;
    for (uint8_t slot = 1; slot < coop::net::kMaxPeers; ++slot) {
        g_furrowRemovals[slot].Serve(kFurrowRemoveBudget, coop::active_drive::NowMs,
            [&](const PendingFurrowRemove& request) { return RunFurrowRemove(session, request, slot); });
        auto& q = g_pending[slot];
        if (q.empty()) continue;
        const uint32_t generation = coop::hand_item::HoldGeneration(slot);
        const CT::Tool equipped = HeldTool(slot);
        while (!q.empty() && (q.front().tool != equipped || q.front().holdGeneration != generation)) {
            q.pop_front();
            Deny(slot, "the sender's equipped cleaning tool changed");
        }
        if (q.empty()) continue;
        // Hand state is applied before the display mirrors tick. The previous tool can still
        // be visible while a new broom mirror is waiting for its turn or a budgeted class load.
        void* mirror = coop::hand_item::MirrorActorForSlot(slot);
        if (CT::Identify(mirror) != equipped) {
            if (coop::active_drive::NowMs() >= q.front().mirrorDeadline) {
                q.pop_front();
                Deny(slot, "the sender's cleaning tool mirror did not become ready");
            }
            continue;
        }
        if (!TakeToken(slot)) continue;
        const PendingStroke pending = q.front();
        q.pop_front();
        RunStroke(session, pending, slot);
    }
}

void OnPeerLeft(uint8_t slot) {
    if (slot >= coop::net::kMaxPeers) return;
    g_rate[slot] = StrokeBucket{};   // the next occupant's rate and queue are its own
    g_furrowRemovals[slot] = {};
    g_pending[slot].clear();
}

void OnSessionStart() {
    g_refused = g_sent = g_unaimed = g_received = g_run = g_denied = g_misaimed = g_pushesAnswered = 0;
    g_rakeSent = g_rakeRun = 0;
    for (StrokeBucket& b : g_rate) b = StrokeBucket{};
    for (auto& q : g_furrowRemovals) q = {};
    for (auto& q : g_pending) q.clear();
}

void OnDisconnect() {
    g_session.store(nullptr, std::memory_order_release);
    for (auto& q : g_furrowRemovals) q = {};
    for (auto& q : g_pending) q.clear();
    UE_LOGI("[BROOM-STROKE] session tally -- client: %d refused, %d sent, %d with no aim; host: %d "
            "received, %d run, %d denied, %d not run as sent, %d push(es) answered", g_refused, g_sent,
            g_unaimed, g_received, g_run, g_denied, g_misaimed, g_pushesAnswered);
    if (g_rakeSent || g_rakeRun)
        UE_LOGI("[RAKE-STROKE] session tally -- client: %d sent; host: %d run as sent", g_rakeSent, g_rakeRun);
}

}  // namespace coop::broom_stroke
