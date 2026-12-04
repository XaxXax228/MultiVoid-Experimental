#pragma once

#include <cstddef>
#include <cstdint>

namespace coop::net { class Session; }

namespace coop::camera_name_sync {

// Game-thread camera-list commits and authoritative cameraName state.
void Install(net::Session* session);
void Tick(net::Session& session);
void OnIntent(net::Session& session, const void* bytes, size_t size, uint8_t senderSlot);
void OnState(net::Session& session, const void* bytes, size_t size, uint8_t senderSlot);
void OnCursedTick(void* camera);
void QueueConnectBroadcastForSlot(int slot);
void OnDisconnect();

}  // namespace coop::camera_name_sync
