#pragma once

#include <cstddef>

namespace coop::net { class Session; }

namespace coop::workbench_sync {
// Only the native workbench output branches finish a spawn from this graph.
bool IsResultSpawn(void* caller);
void Install(net::Session* session);
void Reset();
void Tick();
void Reseed(int slot);
void OnMessage(const void* bytes, size_t size, int sender);
}  // namespace coop::workbench_sync
