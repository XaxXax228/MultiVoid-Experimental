#pragma once

#include <cstddef>

namespace coop::net { class Session; }

namespace coop::desk_panels_sync {
void Install(net::Session* session);
void Tick();
void Reset();
void Reseed(int slot);
void OnIntent(const void* bytes, size_t size, int sender);
void OnState(const void* bytes, size_t size, int sender);
}
