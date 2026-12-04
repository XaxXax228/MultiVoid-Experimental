// Reliable profile transport. Most packets are the raw v3 bytes; a profile that needs
// compression uses [marker:u8][expanded length:u32][zlib]. The envelope is never persisted.
#pragma once

#include "coop/items/inventory_wire.h"
#include "coop/net/bounded_blob.h"
#include "coop/net/blob_chunks.h"

#include <vector>

namespace coop::inventory_profile_transport {

inline bool Wrap(std::vector<uint8_t>& bytes) {
    return !bytes.empty() && bytes.front() == inventory_wire::kVersion &&
           bounded_blob::Wrap(bytes, blob_chunks::MaxBlobBytes(), inventory_wire::kMaxProfileBytes);
}

inline bool Unwrap(std::vector<uint8_t>& bytes) {
    return bounded_blob::Unwrap(bytes, blob_chunks::MaxBlobBytes(), inventory_wire::kMaxProfileBytes) &&
           bytes.front() == inventory_wire::kVersion;
}

}  // namespace coop::inventory_profile_transport
