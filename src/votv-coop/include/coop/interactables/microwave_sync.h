#pragma once

#include <cstdint>

namespace coop::net { class Session; }

namespace coop::microwave_sync {

void Install(net::Session* session);
void Tick();
void QueueConnectBroadcastForSlot(int slot);
void OnDisconnect();
void OnMessage(net::Session& session, const uint8_t* payload, int payloadBytes, uint8_t senderSlot);

}  // namespace coop::microwave_sync
