#pragma once

#include <cstddef>
#include <cstdint>

namespace coop::net { class Session; }
namespace coop::fishing_line {
// Game-thread pointer equality against the native rod in the local player's hand.
bool IsLocalCatch(void* actor);
void Install();
void Reset();
void Tick(net::Session& session);
void OnMessage(net::Session& session, const void* data, size_t size, int sender);
void OnPeerGone(uint8_t slot);
}  // namespace coop::fishing_line
