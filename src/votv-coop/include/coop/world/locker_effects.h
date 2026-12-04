#pragma once
#include <cstddef>
namespace coop::net { class Session; struct EventCuePayload; }
namespace coop::locker_effects {
void Tick(net::Session* session);
void NoteCorpse(void* actor);
bool Take(const net::EventCuePayload& cue, const void* bytes, size_t length);
void Reset();
}
