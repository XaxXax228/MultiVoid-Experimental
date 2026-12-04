// coop/world/event_cue_sync.h -- HOST-AUTHORITATIVE cosmetic emitter-cue mirror.
//
// Many of VOTV's scheduled, random and story events manifest ONLY as a one-shot cosmetic particle
// emitter spawned through UGameplayStatics::SpawnEmitterAtLocation -- an EX_CallMath native call
// that BYPASSES our ProcessEvent detour, the same trap as the fireflies, and leaves NO mirrorable
// artifact: no actor, no Key, no spawn UFunction. So a client sees nothing at all. The case that
// started it is the meteor shower: trigger_eventer.runEvent('starRain') calls
// SpawnEmitterAtLocation with eff_shootingStar_rain at (0, 0, 6000).
//
// Unlike the fireflies, which are peer-symmetric because each peer rolls its own near its camera,
// these are WORLD events with a SINGLE producer, the host -- a client runs a dormant scheduler,
// since time_sync pins its TimeScale to 0, so it never fires an event itself. The host sees the
// emitter's component birth and sends its identity, template and world location.

#pragma once

namespace coop::net { class Session; struct EventCuePayload; }

namespace coop::event_cue_sync {

// Watch the host's ParticleSystemComponent births for the unpooled meteor shower
// and plant glow templates. The world-ready census uses the same engine weak
// serial as the live send, including when a component is still awaiting a drain.
void Install(coop::net::Session* session);

// CLIENT: replay a cue's emitter at the host's broadcast position; an emitter the game has not loaded here is loaded by its asset
// path first, once per cue. Game thread.
void OnReliable(const coop::net::EventCuePayload& payload);

// HOST, the answer to joining mid-event: at a joiner's world-ready edge, send every live cue
// component's {cueId, pos} to that slot alone (ConnectReplayForSlot), found through the object
// index's particle-component list. Each was broadcast as it spawned and dropped for this
// still-loading slot, and the send gate opens in the same handler, so each arrives once. A mid-shower
// joiner replays the emitter fresh -- emitter PHASE is not synced, so it sees the remaining shower
// from t=0, accepted for transient cosmetics. No-op on a client, or when no cue template is loaded.
// Game thread.
void QueueConnectBroadcastForSlot(int peerSlot);

// Teardown: drop the session pointer.
void OnDisconnect();

// [dev] How many cue emitters this peer has replayed, for the event drill. Any thread.
unsigned ReplayCount();

// [dev] How many cues this peer, as host, has sent (to every peer or to one slot), for the plant drill. Any thread.
unsigned SentCount();

// [dev] The place of this peer's latest sent / replayed cue, for the plant drill. Game thread.
void LastSentAt(float (&xyz)[3]);
void LastReplayAt(float (&xyz)[3]);

}  // namespace coop::event_cue_sync
