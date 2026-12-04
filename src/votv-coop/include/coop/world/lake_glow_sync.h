#pragma once

namespace coop::net { class Session; struct EventCuePayload; }

namespace coop::lake_glow_sync {
void Install(net::Session* session);
bool OnCue(const net::EventCuePayload& payload);
void OnJoin(int slot);
void Reset();
}
