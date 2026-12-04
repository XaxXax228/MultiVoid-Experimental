#pragma once
#include "coop/net/protocol.h"
#include "ue_wrap/core/types.h"
#include <cstdint>

namespace coop::build_wall_requests::wire {
enum class Op : uint8_t { Place=1, Contribute, Cancel };
struct Header { Op op; uint8_t reserved[3]; uint32_t sequence; };
struct Place {
    Header header;
    ue_wrap::FVector location, scale;
    ue_wrap::FRotator rotation;
    int32_t shape, material;
    ue_wrap::FVector pivotB;
};
struct Target {
    Header header;
    net::WireKey wall, ingredient;
    uint32_t ingredientEid;
};
static_assert(sizeof(Place)==64 && sizeof(Target)==76);
}
