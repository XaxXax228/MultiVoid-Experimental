#pragma once
#include "coop/items/player_profile.h"
#include <cstddef>
#include <cstdint>
namespace coop::net { class Session; }
namespace coop::build_wall_repair {
inline constexpr uint8_t kOperation = 0xD5;
void Install(net::Session* session);
void Tick();
// An unconfirmed debit is uploaded only in the explicitly identified payment snapshot.
bool HoldingPayment();
void Reset();
void ResetSlot(int slot);
void OnMessage(const void* data, size_t bytes, int sender);
// Called once for each fully decoded personal profile, before persisting it in the same game thread.
// True if a refused payment was returned into this copy and it must be reserialized.
bool OnProfile(uint8_t slot, uint32_t sequence, player_profile::Profile& profile);
}
