#pragma once

#include <cstddef>

namespace coop::net { class Session; }
namespace coop::cloaking_panel_sync {

void Install(net::Session* session);
void Tick();
void OnIntent(const void* payload, size_t size, int sender);
void OnImage(const void* payload, size_t size, int sender);
void Reseed(int slot);
void ResetSlot(int slot);
void Reset(bool hostWorldContinues);

}  // namespace coop::cloaking_panel_sync
