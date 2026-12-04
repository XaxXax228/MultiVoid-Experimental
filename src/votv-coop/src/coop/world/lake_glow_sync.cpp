#include "coop/world/lake_glow_sync.h"

#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/world/world_singleton.h"

#include <chrono>
#include <cstdint>

namespace coop::lake_glow_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace W = ue_wrap::world_identity;
namespace SG = ue_wrap::script_gate;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kLakeState = 118;
UE_FACT_FN(kSetActive, "lake_glow_sync", L"lakeglow_C", L"setActive", Declared);
net::Session* session = nullptr;
uint32_t sequence = 0, received = 0, world = 0;
int lastSent = -1;
bool desired = false, applying = false, registered = false, reported = false;
bool savedLocal = false, localBeforeSync = false;
Clock::time_point next{};

void SyncWorld() {
    (void)W::CurrentWorld();
    if (world == W::Generation()) return;
    world = W::Generation();
    received = 0;
    lastSent = -1;
    savedLocal = reported = false;
    next = {};
}

void* Lake() {
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay) return nullptr;
    void* gm = ue_wrap::world_singleton::Gamemode();
    static R::InstanceOffset link(L"event_lakeglow");
    const int off = gm ? link.Of(gm) : -1;
    if (off < 0) return nullptr;
    void* lake = *reinterpret_cast<void**>(static_cast<uint8_t*>(gm) + off);
    if (!lake || !R::IsLive(lake) || W::WorldOf(lake) != W::CurrentWorld()) return nullptr;
    return R::NameEquals(R::NameOf(R::ClassOf(lake)), L"lakeglow_C") ? lake : nullptr;
}

bool Read(void* lake, bool& active) {
    static int off = -1;
    static uint8_t mask = 0;
    if (off < 0 && !R::FindBoolProperty(R::ClassOf(lake), L"isActive", off, mask)) return false;
    active = (static_cast<uint8_t*>(lake)[off] & mask) != 0;
    return true;
}

bool Set(void* lake, bool active) {
    const auto function = ue_wrap::facts::Resolve(kSetActive);
    ue_wrap::ParamFrame frame(function.Fn());
    if (!frame.valid() || !frame.Set<bool>(L"activate", active)) return false;
    applying = true;
    const bool ok = ue_wrap::Call(lake, frame);
    applying = false;
    return ok;
}

SG::Verdict OnSet(const SG::Call& call) {
    if (ue_wrap::game_thread::IsGameThread() && !applying && session && session->connected() &&
        session->role() == net::Role::Client && call.object == Lake() &&
        (received || call.callerObject == ue_wrap::world_singleton::Gamemode())) {
        // Refuse the shared result only. The native timer can re-arm, and local
        // overlap, pull, sound, and damage graphs keep their player-specific targets.
        if (!reported) {
            reported = true;
            UE_LOGI("lake_sync: refused local lake state on client");
        }
        return SG::Verdict::Cancel;
    }
    return SG::Verdict::Run;
}

bool Send(int slot, bool active) {
    if (++sequence == 0) ++sequence;
    const net::EventCuePayload msg{kLakeState, float(active), 0.f, 0.f, sequence};
    return slot >= 0 ? session->SendReliableToSlot(slot, net::ReliableKind::EventCue, &msg, sizeof(msg))
                     : session->SendReliable(net::ReliableKind::EventCue, &msg, sizeof(msg));
}
}

void Install(net::Session* current) {
    session = current;
    if (!session || !ue_wrap::game_thread::IsGameThread()) return;
    SyncWorld();
    if (!registered) registered = SG::WatchName(kSetActive, 0x4c414b45, &OnSet, nullptr);
    const auto now = Clock::now();
    if (now < next) return;
    next = now + std::chrono::milliseconds(100);
    void* lake = Lake();
    bool actual;
    if (!lake || !Read(lake, actual)) return;
    if (current->role() == net::Role::Host) {
        if (int(actual) != lastSent && current->AnyWorldReadyPeer() && Send(-1, actual)) lastSent = int(actual);
    } else if (current->role() == net::Role::Client && received) {
        if (!savedLocal) { localBeforeSync = actual; savedLocal = true; }
        if (actual != desired) Set(lake, desired);
    }
}

bool OnCue(const net::EventCuePayload& msg) {
    if (msg.cueId != kLakeState) return false;
    SyncWorld();
    if (!session || session->role() != net::Role::Client || !msg.occurrence ||
        (received && int32_t(msg.occurrence - received) <= 0) ||
        !(msg.x == 0.f || msg.x == 1.f) || msg.y != 0.f || msg.z != 0.f) return true;
    received = msg.occurrence;
    desired = msg.x == 1.f;
    next = {};
    return true;
}

void OnJoin(int slot) {
    if (!session || session->role() != net::Role::Host) return;
    SyncWorld();
    void* lake = Lake();
    bool active;
    if (lake && Read(lake, active)) Send(slot, active);
}

void Reset() {
    if (ue_wrap::game_thread::IsGameThread()) {
        SyncWorld();
        void* lake = savedLocal ? Lake() : nullptr;
        bool active;
        if (lake && Read(lake, active) && active != localBeforeSync) Set(lake, localBeforeSync);
    }
    session = nullptr;
    received = sequence = 0;
    lastSent = -1;
    savedLocal = reported = false;
    next = {};
}
}
