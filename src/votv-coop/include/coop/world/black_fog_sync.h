#pragma once
namespace coop::net { class Session; struct EventCuePayload; }
namespace coop::black_fog_sync {
void Tick(net::Session* session);
void OnJoin(int slot);
bool OnCue(const net::EventCuePayload& payload);
bool MirrorBirth();
void HostThump(void* source, float volume);
void Reset();
// Game-thread readback of the actual postprocess material.
bool Inspect(bool& present, float& alpha);
}
