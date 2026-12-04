#pragma once
#include <cstddef>
namespace coop::net { class Session; }
namespace coop::build_wall_hit {
constexpr unsigned char kOperation = 0xD4;
void Install(net::Session* session);
void Reset();
void ResetSlot(int slot);
void OnMessage(const void* data, size_t bytes, int sender);
}
