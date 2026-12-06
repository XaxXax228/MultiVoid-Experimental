#include "coop/interactables/atv_passenger.h"

#include "coop/interactables/atv_authority.h"
#include "coop/interactables/atv_index_internal.h"
#include "coop/interactables/atv_sync_internal.h"
#include "coop/net/protocol.h"
#include "coop/net/session.h"
#include "coop/net/wire_key_util.h"
#include "coop/player/players_registry.h"
#include "coop/session/net_pump.h"

#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/devices/atv.h"
#include "ue_wrap/devices/atv_passenger.h"

#include <string>

namespace coop::atv_passenger {
namespace {

namespace A = coop::atv_sync;
namespace R = ue_wrap::reflection;
namespace Seat = ue_wrap::atv_passenger;
using A::detail::g_atvs;
using coop::net::AtvAnswerPayload;

constexpr uint8_t kFree = 0xFF;
constexpr uint64_t kAnswerMs = 3500;
std::wstring g_key;
Seat::Ride g_ride;
void* g_requestedPawn = nullptr;  // compared only with the registry's current live pawn
uint8_t g_enterSeq = 0;
uint8_t g_leaveSeq = 0;
uint64_t g_answerUntil = 0;
bool g_mounted = false;
bool g_leaving = false;

A::AtvEntry* Find(const std::wstring& key) {
    if (!A::IndexCurrent()) return nullptr;
    auto it = g_atvs.find(key);
    if (it == g_atvs.end() || !R::IsLiveByIndex(it->second.actor, it->second.idx)) return nullptr;
    return &it->second;
}

bool Send(coop::net::Session& session, const std::wstring& key, bool enter, uint8_t seq) {
    coop::net::AtvSeatPayload request{};
    coop::net::WireKeyFromString(key, request.key);
    request.seat = coop::net::kAtvRearSeat;
    request.action = enter ? 1 : 0;
    request.seq = seq;
    return session.SendReliable(coop::net::ReliableKind::AtvSeat, &request, sizeof(request));
}

void Dismount() {
    if (!g_mounted) return;
    Seat::Leave(g_ride);
    g_mounted = false;
    UE_LOGI("atv_passenger: dismounted from '%ls'", g_key.c_str());
}

void Clear() {
    Dismount();
    g_key.clear();
    g_requestedPawn = nullptr;
    g_enterSeq = 0;
    g_leaveSeq = 0;
    g_answerUntil = 0;
    g_leaving = false;
}

uint8_t LocalSlot() { return coop::players::Registry::Get().LocalPeerId(); }

}  // namespace

bool Use(coop::net::Session& session, void* pawn, void* aimed) {
    if (coop::players::Registry::Get().Local() != pawn) return false;
    if (!g_key.empty()) {
        // Input can repeat while the host is deciding. Only an established ride toggles off.
        if (g_mounted) {
            g_leaving = true;
            return true;
        }
        return !g_leaving && ue_wrap::atv::IsAtv(aimed) && ue_wrap::atv::GetKeyString(aimed) == g_key;
    }
    const bool host = session.role() == coop::net::Role::Host;
    const uint8_t slot = LocalSlot();
    if (slot >= coop::players::kMaxPeers || (!host && !coop::net_pump::HasAnnouncedWorldReady()) ||
        !ue_wrap::atv::IsAtv(aimed)) return false;

    const std::wstring key = ue_wrap::atv::GetKeyString(aimed);
    A::AtvEntry* vehicle = Find(key);
    if (!vehicle || vehicle->actor != aimed || vehicle->occupantSlot == kFree ||
        vehicle->occupantSlot == slot || vehicle->passengerSlot != kFree ||
        !Seat::CanBoard(pawn, aimed)) return false;

    if (host) {
        if (!coop::atv_authority::JudgeLocalPassenger(*vehicle, true)) return false;
    } else {
        const uint8_t seq = A::NextSeatRequestSeq();
        if (!Send(session, key, true, seq)) return false;
        g_enterSeq = seq;
        g_answerUntil = A::NowMs() + kAnswerMs;
    }
    g_key = key;
    g_requestedPawn = pawn;
    UE_LOGI("atv_passenger: rear seat requested on '%ls' (slot %u, seq %u)", g_key.c_str(),
            static_cast<unsigned>(slot), static_cast<unsigned>(g_enterSeq));
    return true;
}

void OnAnswer(const AtvAnswerPayload& answer) {
    if (g_key.empty() || !answer.seq || coop::net::StringFromWireKey(answer.key) != g_key) return;
    if (answer.seq == g_leaveSeq) {
        if (auto* vehicle = Find(g_key)) vehicle->passengerSlot = answer.passengerSlot;
        return Clear();
    }
    if (g_leaving || answer.seq != g_enterSeq) return;
    g_enterSeq = 0;
    if (!answer.admitted || answer.passengerSlot != LocalSlot()) {
        UE_LOGI("atv_passenger: host declined '%ls' (reason %u)", g_key.c_str(), static_cast<unsigned>(answer.reason));
        Clear();
        return;
    }
    if (auto* vehicle = Find(g_key)) vehicle->passengerSlot = answer.passengerSlot;
    UE_LOGI("atv_passenger: host granted '%ls' (seq %u)", g_key.c_str(), static_cast<unsigned>(answer.seq));
}

void Tick(coop::net::Session& session, void* pawn) {
    if (g_key.empty()) return;
    A::AtvEntry* vehicle = Find(g_key);
    const uint64_t now = A::NowMs();
    if (!g_leaving && (!vehicle || !pawn || g_requestedPawn != pawn)) {
        UE_LOGI("atv_passenger: ending '%ls' after vehicle or local pawn changed", g_key.c_str());
        g_leaving = true;
    }
    if (!g_leaving && g_enterSeq) {
        if (now < g_answerUntil) return;
        UE_LOGI("atv_passenger: no reply for '%ls' (seq %u)", g_key.c_str(), static_cast<unsigned>(g_enterSeq));
        g_leaving = true;
    }

    if (!g_leaving && vehicle->passengerSlot != LocalSlot()) {
        UE_LOGI("atv_passenger: host cleared rear seat '%ls'", g_key.c_str());
        return Clear();
    }
    if (!g_leaving && g_mounted &&
        (g_ride.pawn.Get() != pawn || g_ride.vehicle.Get() != vehicle->actor || !Seat::Follow(g_ride)))
        g_leaving = true;
    if (!g_leaving && !g_mounted) {
        g_mounted = Seat::Board(g_ride, pawn, vehicle->actor);
        if (g_mounted) UE_LOGI("atv_passenger: mounted '%ls'", g_key.c_str());
        else UE_LOGI("atv_passenger: could not place rear rider for '%ls'", g_key.c_str());
        g_leaving = !g_mounted;
    }
    if (!g_leaving) return;

    Dismount();
    if (session.role() == coop::net::Role::Host) {
        if (vehicle) coop::atv_authority::JudgeLocalPassenger(*vehicle, false);
        return Clear();
    }

    // The host may still have the ATV while our level reloads. Release by key even if
    // the local actor is gone, and let a successful answer unblock immediate reboarding.
    if (g_leaveSeq && now < g_answerUntil) return;
    if (!g_leaveSeq) {
        g_leaveSeq = A::NextSeatRequestSeq();
        g_answerUntil = 0;
    }
    if (Send(session, g_key, false, g_leaveSeq)) g_answerUntil = now + kAnswerMs;
}

void OnDisconnect() { Clear(); }

bool IsLocalRiding() { return g_mounted; }

void* VehicleForSlot(uint8_t slot) {
    if (slot >= coop::players::kMaxPeers || !A::IndexCurrent()) return nullptr;
    for (const auto& [key, vehicle] : g_atvs) {
        if (vehicle.passengerSlot == slot && R::IsLiveByIndex(vehicle.actor, vehicle.idx))
            return vehicle.actor;
    }
    return nullptr;
}

}  // namespace coop::atv_passenger
