#pragma once

#include <cstdint>

namespace coop::net { class Session; struct BatteryChargerPayload; }

namespace coop::battery_charger_sync {

void Tick(net::Session& session);
void OnReliable(net::Session& session, const net::BatteryChargerPayload& payload, int sender);
void OnPeerWorldReady();
void Reset();

}  // namespace coop::battery_charger_sync
