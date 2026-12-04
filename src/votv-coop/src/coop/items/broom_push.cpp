#include <string_view>
// coop/items/broom_push.cpp -- see coop/items/broom_push.h.

#include "coop/items/broom_push.h"

#include "coop/net/session.h"
#include "coop/props/prop_drive_host.h"
#include "coop/props/prop_lifecycle.h"
#include "coop/props/prop_element_tracker.h"
#include "coop/element/registry.h"
#include "coop/props/trash_sweep.h"
#include "ue_wrap/actors/broom.h"          // IsBroom
#include "ue_wrap/actors/prop.h"           // IsGarbageClump / IsDescendantOfProp
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/game_thread.h"      // IsGameThread
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/sdk_profile.h"
#include "ue_wrap/core/ufunction_hook.h"
#include "ue_wrap/facts/function_row.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <vector>

namespace coop::broom_push {
namespace {

namespace R = ue_wrap::reflection;
namespace P = ue_wrap::profile;

UE_FACT_FN(kRowFinishSpawningActor, "broom_push", L"GameplayStatics", L"FinishSpawningActor", Declared);
UE_FACT_FN(kRowSetPhysicsLinearVelocity, "broom_push", L"PrimitiveComponent", L"SetPhysicsLinearVelocity",
           Declared);

std::atomic<coop::net::Session*> g_session{nullptr};
bool g_seamInstalled = false;
bool g_seamRefused   = false;

// The actors pushed since the last tick, each once, by pointer and the index it had when pushed.
// The seam fires inside the stroke, on the game thread; the streams open on the tick, outside it.
struct Pushed {
    ue_wrap::CachedObjRef actor;
    const char* event = nullptr;
    bool spawned = false;
    bool expressed = false;
    std::chrono::steady_clock::time_point retryUntil{};
};
std::vector<Pushed> g_pushed;
int g_seen = 0;
void (*g_observeTrash)(void*) = nullptr;
void (*g_observePrank)(const char*, void*) = nullptr;

// The finish of a deferred spawn, armed while a dispenser pile's `broomed` body runs, the pile whose
// body it is, and the props that pile's own bytecode finished spawning there.
bool  g_dispenseInstalled = false;
bool  g_dispenseRefused   = false;
bool  g_dispenseArmed     = false;
void* g_finishFn          = nullptr;
void* g_dispensePile      = nullptr;
std::vector<Pushed> g_dispensed;
int g_dispenseSeen = 0;

// The broom and the trashBase controller both add velocity to a prop's root body. The event
// also sets its newly spawned garbage clump moving. Only the host runs that random selection.
void OnSetLinearVelocityPost(void* component, void* sourceObject, void* /*result*/) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!component || !sourceObject || !s || !s->connected() || s->role() != coop::net::Role::Host ||
        !ue_wrap::game_thread::IsGameThread()) return;
    const char* event = nullptr;
    bool spawned = false;
    if (!ue_wrap::broom::IsBroom(sourceObject)) {
        const auto name = R::NameOf(R::ClassOf(sourceObject));
        if (R::NameEquals(name, L"arirTrasher_C")) event = "trashBase";
        else if (R::NameEquals(name, L"prop_vent_C")) event = "vent";
        else {
            if (R::NameEquals(name, L"rockThrower_C")) event = "rockThrow";
            else if (R::NameEquals(name, L"hillRollerSpawner_C")) event = "hillRoller";
            else if (R::NameEquals(name, L"alienJump_C")) event = "alienJump";
            else if (R::NameEquals(name, L"begoExplosion_C")) event = "begos";
            else if (R::NameEquals(name, L"ariralThrowStuff_C")) {
                // throwType stores the selected dispatcher value before calling throw().
                // The shared velocity node is reached after the game's own item initialization.
                static R::InstanceOffset type(L"type");
                const int off = type.Of(sourceObject);
                if (off < 0) return;
                const int choice = *reinterpret_cast<const int32_t*>(static_cast<uint8_t*>(sourceObject) + off);
                constexpr const char* rows[] = {"poisonFood", "expDrive", "food", "drive"};
                if (choice < 0 || choice > 3) return;
                event = rows[choice];
            }
            else return;
            spawned = true;
        }
    }
    void* owner = R::OuterOf(component);
    if (!owner) return;
    if (event) {
        void* world = ue_wrap::world_identity::CurrentWorld();
        if (!world || ue_wrap::world_identity::WorldOf(sourceObject) != world ||
            ue_wrap::world_identity::WorldOf(owner) != world ||
            !(ue_wrap::prop::IsDescendantOfProp(owner) || ue_wrap::prop::IsGarbageClump(owner))) return;
        if (event==std::string_view("trashBase") && g_observeTrash) g_observeTrash(owner);
    }
    for (const Pushed& p : g_pushed)
        if (p.actor.Is(owner)) return;
    auto& push = g_pushed.emplace_back();
    push.actor.Set(owner);
    push.event = event;
    push.spawned = spawned;
    if (spawned) push.retryUntil=std::chrono::steady_clock::now()+std::chrono::seconds(8);
    if (!event) ++g_seen;
}

// A spawn the pile's own bytecode finished inside its `broomed` body is a prop the stroke knocked out
// of the pile. The source is the object whose bytecode made the call, so a spawn nested in a new
// prop's own BeginPlay, or one of ours through ProcessEvent, is never taken for it.
void OnDispensedPost(void* /*context*/, void* source, void* spawned) {
    if (!spawned || !source || source != g_dispensePile || !ue_wrap::game_thread::IsGameThread()) return;
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->connected() || s->role() != coop::net::Role::Host) return;
    if (!ue_wrap::prop::IsDescendantOfProp(spawned)) return;
    g_dispensed.emplace_back().actor.Set(spawned);
    ++g_dispenseSeen;
}

void SetDispenseArmed(void* pile) {
    g_dispensePile = pile;
    const bool armed = pile != nullptr;
    if (!g_dispenseInstalled || g_dispenseArmed == armed) return;
    ue_wrap::ufunction_hook::SetArmed(g_finishFn, &OnDispensedPost, armed);
    g_dispenseArmed = armed;
}

void InstallDispenseSeam() {
    if (g_dispenseInstalled || g_dispenseRefused) return;
    void* cls = R::FindClass(P::name::GameplayStaticsClass);
    if (!cls) return;   // an engine class: present from boot, asked again next pass until then
    const ue_wrap::facts::Resolved finish = ue_wrap::facts::Resolve(kRowFinishSpawningActor);
    g_finishFn = finish.Fn();
    if (!finish || !ue_wrap::ufunction_hook::InstallPostHook(finish, &OnDispensedPost, /*armed=*/false)) {
        g_dispenseRefused = true;
        UE_LOGE("[BROOM-PUSH] the dispense seam did NOT install (%s) -- trash a host's broom knocks out of "
                "a dispenser pile falls unstreamed for the rest of this process",
                g_finishFn ? "native hook table full" : "the function is not on the class in this build");
        return;
    }
    g_dispenseInstalled = true;
    UE_LOGI("[BROOM-PUSH] installed on %ls, armed only inside a dispenser pile's `broomed` and for that pile's "
            "own spawns -- the trash a host's broom knocks out streams its fall", P::name::FinishSpawningActorFn);
}

}  // namespace

void Install(coop::net::Session* session) {
    g_session.store(session, std::memory_order_release);
    // A dispense is caught for a host alone, so a peer that never hosts never patches the finish of
    // every deferred spawn in the game.
    if (session && session->connected() && session->role() == coop::net::Role::Host) InstallDispenseSeam();
    if (g_seamInstalled || g_seamRefused) return;
    void* cls = R::FindClass(P::name::PrimitiveComponentClass);
    if (!cls) return;   // an engine class: present from boot, asked again next pass until then
    const ue_wrap::facts::Resolved fn = ue_wrap::facts::Resolve(kRowSetPhysicsLinearVelocity);
    const bool installed = fn && ue_wrap::ufunction_hook::InstallPostHook(fn, &OnSetLinearVelocityPost);
    if (!installed) {
        g_seamRefused = true;
        UE_LOGE("[BROOM-PUSH] the velocity-setter seam did NOT install (%s) -- what a broom pushes on "
                "the host slides there alone this session",
                fn ? "native hook table full" : "the function is not on the class in this build");
        return;
    }
    g_seamInstalled = true;
    UE_LOGI("[BROOM-PUSH] installed on %ls -- a host's broom push streams what it moves",
            P::name::SetPhysicsLinearVelocityFn);
}

void OnDispenseBegin(void* pile) { SetDispenseArmed(pile); }
void OnDispenseEnd()             { SetDispenseArmed(nullptr); }
void ObserveTrashPush(void (*observer)(void*)) { g_observeTrash = observer; }
void ObservePrankThrow(void (*observer)(const char*, void*)) { g_observePrank = observer; }

void Tick() {
    // A window closes as its body returns. A body that faulted fires no end, and its window closes
    // here instead, having caught nothing but that pile's own spawns in between.
    SetDispenseArmed(nullptr);
    if (g_pushed.empty() && g_dispensed.empty()) return;
    std::vector<Pushed> pending;
    pending.swap(g_pushed);
    for (Pushed& p : pending) {
        void* actor = p.actor.Get();
        if (!actor) continue;
        // A clump is trash, not a prop: its roll rides the clump stream. A prop coasts on the
        // driven-prop channel until it rests; one a verb holds stays that verb's.
        if (ue_wrap::prop::IsGarbageClump(actor))
            coop::trash_sweep::NotePushed(actor);
        else {
            // These prank controllers create their own keyed props inside Blueprint. An ordinary
            // Init may already have announced the prop; ExpressSpawnedProp shares its dedupe.
            if (p.spawned) {
                if (!p.expressed) {
                    coop::prop_lifecycle::ExpressSpawnedProp(actor);
                    p.expressed=true;
                }
                if (!coop::element::Registry::IsAllowedHostAllocatedEid(coop::prop_element_tracker::GetPropElementIdForActor(actor))) {
                    if (std::chrono::steady_clock::now()<p.retryUntil) g_pushed.push_back(p);
                    continue;
                }
            }
            coop::prop_drive_host::Coast(actor, p.event ? p.event : "broom push");
            if (p.spawned && g_observePrank) g_observePrank(p.event, actor);
        }
    }
    // What the same stroke both dispensed and pushed is coasting already; this starts its rest clock
    // again, and opens the fall of the rest.
    for (const Pushed& p : g_dispensed) {
        if (void* actor = p.actor.Get()) coop::prop_drive_host::Coast(actor, "broom dispense");
    }
    g_dispensed.clear();
}

void OnDisconnect() {
    g_observeTrash = nullptr;
    g_observePrank = nullptr;
    g_session.store(nullptr, std::memory_order_release);
    SetDispenseArmed(nullptr);
    if (g_seen > 0 || g_dispenseSeen > 0)
        UE_LOGI("[BROOM-PUSH] session tally -- %d push(es), %d dispensed prop(s) seen", g_seen, g_dispenseSeen);
    g_pushed.clear();
    g_dispensed.clear();
    g_seen = 0;
    g_dispenseSeen = 0;
}

}  // namespace coop::broom_push
