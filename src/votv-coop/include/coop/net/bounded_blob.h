// A reliable lane can keep small native payloads raw and compress larger ones.
// The envelope carries one bounded length and one complete zlib stream.
#pragma once

#include "miniz.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace coop::bounded_blob {

inline constexpr uint8_t kCompressed = 0xe3;
inline constexpr size_t kHeaderBytes = 1 + sizeof(uint32_t);
inline constexpr size_t kMaxExpandedBytes = 4u * 1024u * 1024u;

inline bool Wrap(std::vector<uint8_t>& bytes, size_t limit, size_t expandedLimit = kMaxExpandedBytes) {
    if (bytes.empty() || bytes.front() == kCompressed || bytes.size() > expandedLimit) return false;
    if (bytes.size() <= limit) return true;
    if (limit <= kHeaderBytes) return false;
    std::vector<uint8_t> packed(limit);
    packed.front() = kCompressed;
    const auto expanded = static_cast<uint32_t>(bytes.size());
    std::memcpy(packed.data() + 1, &expanded, sizeof(expanded));
    mz_ulong compressed = static_cast<mz_ulong>(limit - kHeaderBytes);
    if (mz_compress2(packed.data() + kHeaderBytes, &compressed, bytes.data(), expanded, 1) != MZ_OK)
        return false;
    packed.resize(kHeaderBytes + compressed);
    bytes = std::move(packed);
    return true;
}

inline bool Unwrap(std::vector<uint8_t>& bytes, size_t limit, size_t expandedLimit = kMaxExpandedBytes) {
    if (bytes.empty() || bytes.size() > limit) return false;
    if (bytes.front() != kCompressed) return true;
    if (bytes.size() <= kHeaderBytes) return false;
    uint32_t expanded = 0;
    std::memcpy(&expanded, bytes.data() + 1, sizeof(expanded));
    if (expanded <= limit || expanded > expandedLimit) return false;
    std::vector<uint8_t> raw(expanded);
    mz_ulong written = expanded;
    mz_ulong consumed = static_cast<mz_ulong>(bytes.size() - kHeaderBytes);
    if (mz_uncompress2(raw.data(), &written, bytes.data() + kHeaderBytes, &consumed) != MZ_OK ||
        written != expanded || consumed != bytes.size() - kHeaderBytes || raw.front() == kCompressed)
        return false;
    bytes = std::move(raw);
    return true;
}

}  // namespace coop::bounded_blob

