#pragma once
#include <cstddef>
namespace coop::net { class Session; struct EventCuePayload; }
namespace coop::ambient_witness {
void Tick(net::Session* session);
void OnJoin(int peerSlot);
void OnRequest(int sender, const void* bytes, size_t length);
void OnDepart(int peerSlot);
bool Take(const net::EventCuePayload& cue, const void* bytes, size_t length);
void Reset();
}
