#pragma once

#include <cstddef>

namespace coop::net { class Session; }

namespace coop::erie_plush_sync {

// The regular Erie plush runs its physical gift exchange on the host. Game thread.
void Install(net::Session* session);
void Tick();
void Reset();
void ResetSlot(int slot);
void Reseed(int slot);
void OnHitMessage(const void* data, size_t bytes, int sender);
void OnStateMessage(const void* data, size_t bytes, int sender);

}  // namespace coop::erie_plush_sync
