#pragma once

#include "ue_wrap/actors/kerfur_visual.h"

#include <cstdint>

namespace coop::net { class Session; struct KerfurAccessoriesPayload; struct KerfurVisualPose; }

namespace coop::kerfur_visual_sync {

ue_wrap::kerfur_visual::VisualState DecodePose(const coop::net::KerfurVisualPose& p);

coop::net::KerfurVisualPose HostTick(coop::net::Session& session, uint32_t eid, void* actor);
void HostSnapshot(coop::net::Session& session, int slot, uint32_t eid, void* actor);
void OnAccessories(const coop::net::KerfurAccessoriesPayload& p);
void ClientTick();
void Retire(uint32_t eid);
void OnDisconnect();

}  // namespace coop::kerfur_visual_sync
