#pragma once

#include <cstdint>

namespace coop::net { class Session; struct BlobChunkPayload; }

namespace coop::furrow_burial {

void Install(net::Session* session);
void Tick();
void OnPeerLeft(int slot);
void OnDisconnect();

void OnChunk(net::Session& session, const net::BlobChunkPayload& chunk, uint8_t senderSlot);
void OnResult(net::Session& session, uint32_t requestId, uint8_t accepted);

// The native replacement belongs to its buried-item marker until the game pulls it out.
bool IsBuriedPayload(void* actor);

}  // namespace coop::furrow_burial
