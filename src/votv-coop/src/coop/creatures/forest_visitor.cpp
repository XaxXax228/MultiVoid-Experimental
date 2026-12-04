#include "forest_visitor.h"
#include "coop/creatures/npc_mirror_brain.h"
#include "coop/creatures/npc_sync.h"
#include "coop/net/session.h"
#include "ue_wrap/core/script_gate.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "ue_wrap/engine/capsule_overlap.h"
#include "ue_wrap/core/log.h"

#include "ue_wrap/core/call.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/facts/function_row.h"

namespace coop::forest_visitor {
namespace {
namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
UE_FACT_FN(kVoice, "forest_visitor", L"npc_funguy_C", L"setVoice", Declared);

UE_FACT_FN(kNativeAwake, "forest_visitor", L"npc_funguy_C", L"awake", Declared);
UE_FACT_FN(kWakeTouch, "forest_visitor", L"npc_funguy_C", L"BndEvt__funguy_awakeRadius_K2Node_ComponentBoundEvent_0_ComponentBeginOverlapSignature__DelegateSignature", Declared);
UE_FACT_FN(kKnockTouch, "forest_visitor", L"npc_funguy_C", L"BndEvt__funguy_knockOutRadius_K2Node_ComponentBoundEvent_1_ComponentBeginOverlapSignature__DelegateSignature", Declared);
UE_FACT_FN(kZoneBegin, "forest_visitor", L"npc_funguy_C", L"BndEvt__funguy_eventRadius_K2Node_ComponentBoundEvent_4_ComponentBeginOverlapSignature__DelegateSignature", Declared);
UE_FACT_FN(kZoneEnd, "forest_visitor", L"npc_funguy_C", L"BndEvt__funguy_eventRadius_K2Node_ComponentBoundEvent_5_ComponentEndOverlapSignature__DelegateSignature", Declared);
UE_FACT_FN(kFunguyGraph, "forest_visitor", L"npc_funguy_C", L"ExecuteUbergraph_npc_funguy", Declared);
constexpr uint8_t kKnockEnabled = 0x80;
constexpr uint8_t kHidden = 1, kAwake = 2, kPanic = 4, kPlaying = 32, kBuried = 64;
constexpr unsigned kModeShift = 3;
R::InstanceOffset meshField(L"Mesh"), animField(L"anim"), voiceField(L"funguyVoice"), modeField(L"voiceMode");

void* Member(void* owner, R::InstanceOffset& field) {
    const int off = owner ? field.Of(owner) : -1;
    if (off < 0) return nullptr;
    void* obj = *reinterpret_cast<void**>(static_cast<uint8_t*>(owner) + off);
    return obj && R::IsLive(obj) ? obj : nullptr;
}

// Each cache belongs to one concrete cooked class (or to its inherited bit).
struct Flag {
    const wchar_t* name;
    int32_t offset = -1;
    uint8_t mask = 0;
    uint8_t* Address(void* owner) {
        if (!owner || (offset < 0 && !R::FindBoolProperty(R::ClassOf(owner), name, offset, mask))) return nullptr;
        return static_cast<uint8_t*>(owner) + offset;
    }
    bool Get(void* owner) {
        auto* at = Address(owner);
        return at && (*at & mask);
    }
    void Set(void* owner, bool value) {
        if (auto* at = Address(owner)) *at = value ? (*at | mask) : (*at & ~mask);
    }
};
Flag seen{L"seen"};
R::InstanceOffset zoneField(L"eventRadius");
Flag hidden{L"bHidden"}, awoken{L"awoken"}, panic{L"panic"}, active{L"bIsActive"}, buried{L"inGround"};
R::InstanceOffset capsuleField(L"CapsuleComponent"), wakeField(L"awakeRadius"), knockField(L"knockOutRadius");
bool NativeOverlap(void* actor, const ue_wrap::facts::Function& event, void* sphere, void* pawn, void* capsule) {
    ue_wrap::ParamFrame f(ue_wrap::facts::Resolve(event).Fn());
    return f.valid() && f.Set<void*>(L"OverlappedComponent", sphere) && f.Set<void*>(L"OtherActor", pawn) &&
           f.Set<void*>(L"OtherComp", capsule) && ue_wrap::Call(actor, f);
}
bool QueryEnabled(void* sphere) {
    if (!sphere) return false;
    ue_wrap::ParamFrame state(R::FindDispatchFunctionCached(R::ClassOf(sphere), L"GetCollisionEnabled"));
    return state.valid() && ue_wrap::Call(sphere, state) && (state.Get<uint8_t>(L"ReturnValue") & 1);
}
// In 0.9.0n both delegate bodies simply toggle "seen" and call lib.setEvent.
// The registry belongs to the world. Leaving while another player is still
// inside must retain the same single entry.
thread_local void* applyingZone = nullptr;
namespace SG = ue_wrap::script_gate;
bool watchingZone = false;
SG::Verdict OnZone(const SG::Call& call) {
    if (applyingZone == call.object) return SG::Verdict::Run;
    static R::ParamOffset entry(L"EntryPoint");
    const int off = entry.Of(call.function);
    if (off < 0 || !call.locals) return SG::Verdict::Run;
    const int32_t code = *reinterpret_cast<const int32_t*>(call.locals + off);
    if (code != 10589 && code != 10695) return SG::Verdict::Run;
    auto* session = npc_sync::GetSession();
    if (session && session->running() && session->role() == net::Role::Host &&
        players::Registry::Get().Local() && npc_sync::GetNpcIdForActor(call.object) != element::kInvalidId)
        return SG::Verdict::Cancel;
    return SG::Verdict::Run;
}
void UpdatePresence(void* actor) {
    if (!watchingZone) {
        watchingZone = SG::WatchName(kFunguyGraph, 0x46555a4e, &OnZone, nullptr);
        if (!watchingZone) return;
        SG::ResolvePendingNames();
    }
    auto& registry = players::Registry::Get();
    void* local = registry.Local();
    void* zone = Member(actor, zoneField);
    if (!local || !zone) return;
    void* touching = nullptr;
    bool complete = true;
    if (QueryEnabled(zone)) {
        for (uint8_t i = 0; i < players::kMaxPeers; ++i) {
            void* pawn = local;
            if (i != 0) {
                auto* puppet = registry.Puppet(i);
                if (!puppet || !puppet->valid() || registry.LifeOf(i) != players::PuppetLife::Alive) continue;
                pawn = puppet->GetActor();
            }
            const auto near = E::PlayerTouchesSphere(Member(pawn, capsuleField), zone);
            if (!near) complete = false;
            else if (*near) { touching = pawn; break; }
        }
    }
    if ((!touching && !complete) || seen.Get(actor) == (touching != nullptr)) return;
    void* pawn = touching ? touching : local;
    void* capsule = Member(pawn, capsuleField);
    if (!capsule) return;
    void* outer = applyingZone;
    applyingZone = actor;
    const bool dispatched = NativeOverlap(actor, touching ? kZoneBegin : kZoneEnd, zone, pawn, capsule);
    applyingZone = outer;
    if (dispatched && seen.Get(actor) == (touching != nullptr))
        UE_LOGI("forest_visitor: shared danger zone %s", touching ? "entered" : "cleared");
}

int32_t* VoiceMode(void* actor) {
    const int off = modeField.Of(actor);
    return off < 0 ? nullptr : reinterpret_cast<int32_t*>(static_cast<uint8_t*>(actor) + off);
}
}

uint8_t ReadFunguy(void* actor) {
    int32_t* mode = VoiceMode(actor);
    if (!mode || *mode < 0 || *mode > 2) return 0;
    return uint8_t((uint32_t(*mode + 1) << kModeShift) |
                   (QueryEnabled(Member(actor, knockField)) ? kKnockEnabled : 0) | (hidden.Get(actor) ? kHidden : 0) |
                   (awoken.Get(actor) ? kAwake : 0) | (panic.Get(actor) ? kPanic : 0) |
                   (active.Get(Member(actor, voiceField)) ? kPlaying : 0) |
                   (buried.Get(Member(actor, animField)) ? kBuried : 0));
}

bool ApplyFunguy(void* actor, uint8_t state, uint8_t previous) {
    const int encodedMode = int((state >> kModeShift) & 3) - 1;
    const bool isHidden = (state & kHidden) != 0;
    if (encodedMode < 0) return false;
    auto* mode = VoiceMode(actor);
    auto* anim = Member(actor, animField);
    auto* voice = Member(actor, voiceField);
    if (!mode || !anim || !voice) return false;
    if (hidden.Get(actor) != isHidden && !E::SetActorHiddenInGame(actor, isHidden)) return false;
    awoken.Set(actor, (state & kAwake) != 0);
    panic.Set(actor, (state & kPanic) != 0);
    buried.Set(anim, (state & kBuried) != 0);
    *mode = encodedMode;
    // A new listener never retransmits or replays the start of an old cry.
    // Subsequent changes start the native spatial cue once per audible edge.
    if (previous && (state & kPlaying) && (!(previous & kPlaying) || int((previous >> kModeShift) & 3) - 1 != encodedMode)) {
        ue_wrap::ParamFrame frame(ue_wrap::facts::Resolve(kVoice).Fn());
        if (!frame.valid() || !ue_wrap::Call(actor, frame)) return false;
    } else if (!(state & kPlaying) && active.Get(voice)) {
        ue_wrap::ParamFrame stop(R::FindDispatchFunctionCached(R::ClassOf(voice), L"Stop"));
        if (!stop.valid() || !ue_wrap::Call(voice, stop)) return false;
    }
    if (previous && !(previous & kAwake) && (state & kAwake)) {
        // A live emergence starts the original jump montage. A newly joined
        // viewer only takes the current stance; it never wakes the creature again.
        npc_mirror_brain::ScopedEntryPass pass(actor, {6594});
        ue_wrap::ParamFrame emerge(ue_wrap::facts::Resolve(kNativeAwake).Fn());
        if (!emerge.valid() || !ue_wrap::Call(actor, emerge)) return false;
        UE_LOGI("forest_visitor: live emergence montage dispatched");
    }
    return true;
}

void CheckWakeRadius(void* actor, uint8_t& knownSlots, uint8_t& insideSlots) {
    UpdatePresence(actor);
    if (awoken.Get(actor)) return;
    void* sphere = Member(actor, wakeField);
    if (!QueryEnabled(sphere)) return;
    auto& registry = players::Registry::Get();
    for (uint8_t i = 1; i < players::kMaxPeers; ++i) {
        const uint8_t bit = uint8_t(1u << i);
        auto* puppet = registry.Puppet(i);
        if (!puppet || registry.LifeOf(i) != players::PuppetLife::Alive) {
            knownSlots &= ~bit;
            insideSlots &= ~bit;
            continue;
        }
        void* pawn = puppet->GetActor();
        void* capsule = Member(pawn, capsuleField);
        const auto contact = E::PlayerTouchesSphere(capsule, sphere);
        if (!contact) continue;
        if (*contact && (knownSlots & bit) && !(insideSlots & bit)) {
            // If UE delivered the overlap through its normal collision pair,
            // the original graph has already scheduled its own delayed roll.
            ue_wrap::ParamFrame native(R::FindDispatchFunctionCached(R::ClassOf(sphere), L"IsOverlappingActor"));
            if (native.valid() && native.Set<void*>(L"Other", pawn) && ue_wrap::Call(sphere, native) &&
                !native.Get<bool>(L"ReturnValue") && NativeOverlap(actor, kWakeTouch, sphere, pawn, capsule))
                UE_LOGI("forest_visitor: remote slot %u entered native wake radius", i);
        }
        knownSlots |= bit;
        if (*contact) insideSlots |= bit;
        else insideSlots &= ~bit;
    }
}

void CheckPlayerContact(void* actor, uint8_t state, bool& known, bool& inside) {
    if (!(state & kKnockEnabled)) {
        inside = false;
        known = true;
        return;
    }
    void* pawn = players::Registry::Get().Local();
    void* capsule = Member(pawn, capsuleField);
    void* sphere = Member(actor, knockField);
    const auto contact = E::PlayerTouchesSphere(capsule, sphere);
    if (!contact) return;
    if (known && !inside && *contact) {
        // The cooked mainPlayer branch calls punch on this player's own pawn.
        // Every independent prop-damage path stays parked on a guest.
        npc_mirror_brain::ScopedEntryPass pass(actor, {8551});
        if (NativeOverlap(actor, kKnockTouch, sphere, pawn, capsule))
            UE_LOGI("forest_visitor: local pawn entered native knock-out radius");
    }
    known = true;  // arriving inside an existing encounter never repeats a punch
    inside = *contact;
}

bool ReadFiguraHidden(void* actor, bool& value) {
    static Flag figureHidden{L"bHidden"};
    const auto* address = figureHidden.Address(actor);
    if (!address) return false;
    value = (*address & figureHidden.mask) != 0;
    return true;
}

bool ReadFacing(void* actor, float& yaw) {
    ue_wrap::FRotator rot{};
    void* mesh = Member(actor, meshField);
    if (!mesh || !E::TryGetComponentWorldRotation(mesh, rot)) return false;
    yaw = rot.Yaw;
    return true;
}

void ApplyFacing(void* actor, float yaw) {
    void* mesh = Member(actor, meshField);
    ue_wrap::FRotator rot{};
    if (mesh && E::TryGetComponentWorldRotation(mesh, rot)) {
        rot.Yaw = yaw;
        E::SetComponentWorldRotation(mesh, rot);
    }
}
}
