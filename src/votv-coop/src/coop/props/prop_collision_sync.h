#pragma once

namespace coop::net { class Session; }

namespace coop::prop_collision_sync {
// Game thread. Open driven-prop streams for physical contacts with a locally driven prop.
void Tick(net::Session& session, bool isHost);
void Reset();
}
