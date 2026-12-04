#pragma once

namespace coop::net { class Session; struct EventCuePayload; }
namespace coop::agrav_sync {
struct View { float cloak = 0; bool light = false, hover = false; };
bool Inspect(View& view);
// Actual material parameters on the installed ship mesh. Used by the paired QA drill.
bool InspectHull(float& outer, float& inner);
void NativeGravityEdges(unsigned& lifted, unsigned& released);
void Install(net::Session* session);
bool OnCue(const net::EventCuePayload& payload);
void OnJoin(int slot);
void Reset();
}
