#pragma once
#include <cstddef>
#include <cstdint>
namespace coop::net { class Session; }
namespace coop::build_wall_requests {
void Install(net::Session* session);
void Reset();
void Tick();
void OnMessage(const void* data, size_t size, int sender);
void ResetSlot(int slot);
// Physical reach from the ready guest to the nearest surface of an existing native wall.
bool WallInReach(net::Session& session,uint8_t slot,void* wall);
// A new guest prop touched a real wall as an admissible ingredient in this world.
bool IsLocalIngredient(void* actor);
// A newly observed physical prop may reach the site's overlap after its spawn callback returns.
void* NearbyIngredientSite(void* actor);
bool ConfirmIngredientOverlap(void* wall,void* actor);
}
