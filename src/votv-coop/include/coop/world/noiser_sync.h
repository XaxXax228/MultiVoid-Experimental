#pragma once

#include <cstdint>

namespace coop::net { class Session; struct EventSnapshotPayload; }

namespace coop::noiser_sync {
// The host owns membership. Each client's restored actor runs its own native
// movement, perception and positional audio. All calls are on the game thread.
void OnEdge(net::Session& session, void* sender, bool active);
void OnStopping(net::Session& session, void* sender);
bool Snapshot(net::Session& session, int slot, void* sender);
void Apply(const net::EventSnapshotPayload& p);
void Clear();
uint32_t Births();
uint32_t Ends();
}
