#pragma once

#include <cstdint>
#include <vector>

namespace coop::event_stain_save {
// 0.9.0n removes duplicate primitive rows while saving. Only a host-authored
// oil or locker stain gets a tagged extension to its native numeric array.
void Install();
void Remember(void* actor, uint32_t id);
void Forget(void* actor, uint32_t id);
uint32_t Identity(void* actor);
std::vector<void*> LoadedActors(bool refresh);
}
