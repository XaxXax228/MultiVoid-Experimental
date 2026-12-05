#pragma once

namespace coop::net { class Session; struct EventCuePayload; }

namespace coop::arir_visit_sync {
void Tick(net::Session* current);
bool OnCue(const net::EventCuePayload& cue);
void OnJoin(int slot);
void Reset();
}
