// A pose held between game ticks is sampled by the network thread. Keep one repeat
// after a change, then refresh once a second while the source still publishes it.
#pragma once

#include "coop/net/protocol.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace coop::net {

class WorldActorStreamGate {
public:
    bool Due(std::size_t slot, const WorldActorPoseSnapshot& pose, std::int64_t nowMs) {
        auto& sent = slots_[slot];
        // The packed 48 bytes include the eid, root transform, visible heading, look
        // target and its eid. Reordering may request a fresh sample, never mix actors.
        if (slot >= previousSize_ || std::memcmp(&sent.pose, &pose, sizeof(pose)) != 0) {
            sent = {pose, nowMs, false};
            return true;
        }
        if (sent.repeated && nowMs - sent.sentAt < 1000) return false;
        sent.repeated = true;
        sent.sentAt = nowMs;
        return true;
    }

    void FinishRound(std::size_t size) { previousSize_ = size; }

private:
    struct Slot {
        WorldActorPoseSnapshot pose{};
        std::int64_t sentAt = 0;
        bool repeated = false;
    };
    std::array<Slot, kMaxWorldActorBatchEntries> slots_{};
    std::size_t previousSize_ = 0;
};

}  // namespace coop::net
