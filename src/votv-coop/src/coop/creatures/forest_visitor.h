#pragma once
#include <cstdint>

namespace coop::forest_visitor {
uint8_t ReadFunguy(void* actor);
bool ApplyFunguy(void* actor, uint8_t state, uint8_t previous);
void CheckWakeRadius(void* actor, uint8_t& knownSlots, uint8_t& insideSlots);
void CheckPlayerContact(void* actor, uint8_t state, bool& known, bool& inside);
bool ReadFiguraHidden(void* actor, bool& hidden);
bool ReadFacing(void* actor, float& yaw);
void ApplyFacing(void* actor, float yaw);
}
