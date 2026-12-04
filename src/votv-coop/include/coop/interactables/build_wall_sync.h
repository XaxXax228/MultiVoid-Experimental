#pragma once
#include <cstddef>

namespace coop::net { class Session; }
namespace coop::build_wall_sync {
void Install(net::Session* session);
void Tick();
void Reset();
void Reseed(int slot);
void OnMessage(const void* data, size_t bytes, int sender);
}
