#include "coop/world/arir_visit_sync.h"

#include "coop/net/session.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/keyed_objects.h"

#include <chrono>

namespace coop::arir_visit_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace W = ue_wrap::world_identity;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kVisitAppearance = 0x41534850;
net::Session* session = nullptr;
uint32_t generation = 0, sequence = 0, received = 0;
float lastSent = -1.f, desired = 0.f, original = 0.f;
bool applied = false, saved = false;
Clock::time_point poll{};

void Clear() {
    received = 0;
    lastSent = -1.f;
    applied = saved = false;
    poll = {};
}
void CheckWorld() {
    (void)W::CurrentWorld();
    if (generation != W::Generation()) {
        generation = W::Generation();
        Clear();
    }
}

void* Ship() {
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay) return nullptr;
    void* actor = ue_wrap::keyed_objects::Resolve(L"HCGFNAWobUW2KmIs7QGtIA");
    return actor && W::WorldOf(actor) == W::CurrentWorld() &&
        R::NameEquals(R::NameOf(R::ClassOf(actor)), L"arirShipAppear_C") ? actor : nullptr;
}

float* Phase(void* ship) {
    // The a timeline's float output in the installed 0.9.0n Blueprint.
    static R::InstanceOffset alpha(L"a_a_2C6617ED4975EC563C73D5B0DBE0638B");
    const int offset = ship ? alpha.Of(ship) : -1;
    return offset >= 0 ? reinterpret_cast<float*>(static_cast<uint8_t*>(ship) + offset) : nullptr;
}

bool Paint(void* ship, float& phase, float value) {
    // The update graph sets the mesh material and point light. Calling appear
    // instead would also run the host's reputation, mail and viewer decisions.
    ue_wrap::ParamFrame update(R::FindDispatchFunctionCached(R::ClassOf(ship), L"a__UpdateFunc"));
    if (!update.valid()) return false;
    phase = value;
    return ue_wrap::Call(ship, update);
}

bool Send(int slot, float value) {
    if (++sequence == 0) ++sequence;
    const net::EventCuePayload cue{kVisitAppearance, value, 0.f, 0.f, sequence};
    return slot >= 0 ? session->SendReliableToSlot(slot, net::ReliableKind::EventCue, &cue, sizeof(cue)) :
                       session->SendReliable(net::ReliableKind::EventCue, &cue, sizeof(cue));
}
}

void Tick(net::Session* current) {
    session = current;
    if (!session || !session->running() || !ue_wrap::game_thread::IsGameThread()) return;
    CheckWorld();
    if (Clock::now() < poll) return;
    poll = Clock::now() + std::chrono::milliseconds(125);
    if (session->role() == net::Role::Host && !session->AnyWorldReadyPeer()) return;
    if (session->role() == net::Role::Client && !received) return;
    void* ship = Ship();
    float* phase = Phase(ship);
    if (!phase) return;
    if (session->role() == net::Role::Host) {
        if (*phase >= 0.f && *phase <= 1.f && *phase != lastSent && Send(-1, *phase)) lastSent = *phase;
    } else if (session->role() == net::Role::Client && (!applied || *phase != desired)) {
        if (!saved) {original = *phase; saved = true;}
        applied = Paint(ship, *phase, desired);
    }
}

bool OnCue(const net::EventCuePayload& cue) {
    if (cue.cueId != kVisitAppearance) return false;
    CheckWorld();
    if (!session || session->role() != net::Role::Client || !cue.occurrence ||
        (received && int32_t(cue.occurrence - received) <= 0) ||
        !(cue.x >= 0.f && cue.x <= 1.f) || cue.y != 0.f || cue.z != 0.f) return true;
    received = cue.occurrence;
    desired = cue.x;
    poll = {};
    return true;
}

void OnJoin(int slot) {
    if (!session || session->role() != net::Role::Host) return;
    CheckWorld();
    float* phase = Phase(Ship());
    if (!phase || !(*phase >= 0.f && *phase <= 1.f) || !Send(slot, *phase)) lastSent = -1.f;
}

void Reset() {
    if (ue_wrap::game_thread::IsGameThread()) {
        CheckWorld();
        if (saved) {
            void* ship = Ship();
            if (float* phase = Phase(ship)) Paint(ship, *phase, original);
        }
    }
    session = nullptr;
    sequence = 0;
    Clear();
}
}
