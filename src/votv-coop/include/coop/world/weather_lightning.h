// Lightning presentation and host-only gameplay consequences in 0.9.0n.
#pragma once

namespace coop::net { class Session; struct LightningStrikePayload; struct EventCuePayload; }

namespace coop::weather_lightning {

void SetSession(coop::net::Session* session);
// Called on the host. A Blueprint or native spawner uses the same actor BeginPlay.
void RegisterHostObserver();
// Materialize the host's impact at the authoritative location. The replicated
// explosion, prop and device lanes carry the world changes. Each viewer gets the
// original camera flash, audio attenuation and bolt illumination.
void Apply(const coop::net::LightningStrikePayload& payload);
void OnDisconnect();

// Ambient thunder and light changes are separate from the gameplay strike actor.
void TickFlash();
void SendActiveFlash(int slot);
bool ApplyFlash(const coop::net::EventCuePayload& cue);
struct FlashCounts { unsigned starts, ends; };
FlashCounts ObservedFlash();

}  // namespace coop::weather_lightning
