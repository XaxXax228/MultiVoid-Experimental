#pragma once

#include <cstdint>
namespace coop::net { class Session; }
namespace coop::hole_patrol_sync {
bool PrepareMirror(void* actor, bool igetis);
void EndSession();
bool ReadMontage(void* actor, float (&state)[3]);
void ApplyMontage(void* actor, const float (&state)[3]);
void VisitSpheres(void* actor, net::Session& host, uint8_t& entered);
}
