#pragma once

#include <cstddef>

namespace coop::net { class Session; }

namespace coop::drawing_paper {

void Install(net::Session* session);
void Tick();
void OnMessage(const void* payload, size_t size, int sender);
void ResetSlot(int slot);
void Reset();

}  // namespace coop::drawing_paper
