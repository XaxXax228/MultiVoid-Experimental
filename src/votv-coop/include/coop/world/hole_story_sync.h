#pragma once

namespace coop::net {
class Session;
struct EventCuePayload;
}

namespace coop::hole_story_sync {
void Tick(net::Session* session);
bool OnCue(const net::EventCuePayload& payload);
void OnJoin(int slot);
void Reset();
}
