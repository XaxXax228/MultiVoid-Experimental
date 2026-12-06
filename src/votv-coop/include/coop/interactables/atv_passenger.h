#pragma once

#include <cstdint>

namespace coop::net {
class Session;
struct AtvAnswerPayload;
}

namespace coop::atv_passenger {

// Called from the stock Use input gate. True consumes this use as a boarding or exit action.
bool Use(coop::net::Session& session, void* pawn, void* aimed);
void OnAnswer(const coop::net::AtvAnswerPayload& answer);
void Tick(coop::net::Session& session, void* pawn);
void OnDisconnect();
bool IsLocalRiding();

// Read-only presentation lookup. A rear rider never acquires the vehicle's syncer or driver seat.
void* VehicleForSlot(uint8_t slot);

}  // namespace coop::atv_passenger
