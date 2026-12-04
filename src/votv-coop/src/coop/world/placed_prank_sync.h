#pragma once
namespace coop::net {class Session;}
namespace coop::placed_prank_sync {
void Tick(net::Session* session);
void Reset();
void OnFollowerAllocation(void* source, void* actor);
}
