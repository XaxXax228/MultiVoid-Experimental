#pragma once

namespace coop::net { class Session; }

namespace coop::prop_body_push {
// Game thread. Feed the existing driven-prop lane from the local player's physical contacts.
void Tick(net::Session& session, bool isHost);
void Reset();
}
