#pragma once
#include <cstddef>
namespace coop::net { class Session; struct EventCuePayload; }
namespace coop::white_door_sync {
void Tick(net::Session* session);
void OnJoin(int slot);
bool Take(const net::EventCuePayload& cue, const void* bytes, size_t length);
void Reset();
}
