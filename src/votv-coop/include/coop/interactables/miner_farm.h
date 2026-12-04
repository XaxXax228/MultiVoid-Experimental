#pragma once

#include <cstddef>
#include <cstdint>

namespace coop::net { class Session; }

namespace coop::miner_farm {

void Install(net::Session* session);
void Tick();
void Reseed(int slot);
void OnPeerLeft(uint8_t slot);
void Reset();
void OnMessage(net::Session& session, const void* data, size_t bytes, uint8_t sender);

}  // namespace coop::miner_farm
