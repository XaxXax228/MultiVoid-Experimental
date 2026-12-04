#pragma once

#include "coop/interactables/signal_wire.h"
#include "coop/net/blob_chunks.h"
#include "coop/net/protocol.h"

#include <array>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace coop::meadow_rename_wire {

struct Target {
    uint64_t hash = 0;
    uint16_t ordinal = 0;
    uint16_t count = 0;
};

struct Rename {
    Target target;
    std::wstring name;
    uint64_t newHash = 0;
};

using RepairKey = std::array<uint64_t, 2>;
inline constexpr uint16_t kMaxRows = 4096;

// Content hashes distinguish existing rows that share one native ID. The old count
// distinguishes a retry or conflicting rename when another identical copy remains.
inline bool ValidTarget(Target target) {
    return target.hash && target.count <= kMaxRows && target.ordinal < target.count;
}

inline int32_t Locate(std::span<const uint64_t> rows, Target target) {
    if (!ValidTarget(target)) return -1;
    uint32_t seen = 0;
    int32_t result = -1;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i] != target.hash) continue;
        if (seen++ == target.ordinal) result = static_cast<int32_t>(i);
    }
    return seen == target.count ? result : -1;
}

inline bool ValidName(std::wstring_view name) {
    if (name.size() > signal_wire::kNameCap) return false;
    for (size_t i = 0; i < name.size(); ++i) {
        const auto unit = static_cast<uint32_t>(name[i]);
        if (!unit || unit >= 0xfffe || (unit >= 0xdc00 && unit <= 0xdfff)) return false;
        if (unit >= 0xd800 && unit <= 0xdbff) {
            if (++i == name.size() || name[i] < 0xdc00 || name[i] > 0xdfff) return false;
        }
    }
    return true;
}

// Hash, ordinal, count, one name-length byte and little-endian UTF-16. The IO
// shares the existing signal name limit so a later join delta uses the same key.
inline constexpr size_t kHeader = 13;
inline constexpr size_t kMaxRequest = kHeader + 2 * signal_wire::kNameCap;
inline constexpr size_t kMaxPacket = kMaxRequest + sizeof(uint64_t);
static_assert(kMaxPacket <= net::kMaxReliablePayload);

struct Packet {
    std::array<uint8_t, kMaxPacket> bytes{};
    int size = 0;
};

inline bool Encode(Target target, std::wstring_view name, Packet& out) {
    if (!ValidTarget(target) || !ValidName(name)) return false;
    std::memcpy(out.bytes.data(), &target.hash, sizeof(target.hash));
    std::memcpy(out.bytes.data() + 8, &target.ordinal, sizeof(target.ordinal));
    std::memcpy(out.bytes.data() + 10, &target.count, sizeof(target.count));
    out.bytes[12] = static_cast<uint8_t>(name.size());
    for (size_t i = 0; i < name.size(); ++i) {
        const auto unit = static_cast<uint16_t>(name[i]);
        out.bytes[kHeader + 2 * i] = static_cast<uint8_t>(unit);
        out.bytes[kHeader + 2 * i + 1] = static_cast<uint8_t>(unit >> 8);
    }
    out.size = static_cast<int>(kHeader + 2 * name.size());
    return true;
}

inline bool Decode(const uint8_t* bytes, size_t size, Rename& out) {
    if (!bytes || size < kHeader || size > kMaxRequest || size != kHeader + 2u * bytes[12]) return false;
    Rename value;
    std::memcpy(&value.target.hash, bytes, sizeof(value.target.hash));
    std::memcpy(&value.target.ordinal, bytes + 8, sizeof(value.target.ordinal));
    std::memcpy(&value.target.count, bytes + 10, sizeof(value.target.count));
    if (!ValidTarget(value.target)) return false;
    for (size_t i = 0; i < bytes[12]; ++i)
        value.name.push_back(static_cast<wchar_t>(bytes[kHeader + 2 * i] | (bytes[kHeader + 2 * i + 1] << 8)));
    if (!ValidName(value.name)) return false;
    out = std::move(value);
    return true;
}

inline void AppendStateHash(Packet& packet, uint64_t hash) {
    std::memcpy(packet.bytes.data() + packet.size, &hash, sizeof(hash));
    packet.size += sizeof(hash);
}

inline bool DecodeState(const uint8_t* bytes, size_t size, Rename& out) {
    if (size < sizeof(out.newHash) || !Decode(bytes, size - sizeof(out.newHash), out)) return false;
    std::memcpy(&out.newHash, bytes + size - sizeof(out.newHash), sizeof(out.newHash));
    return out.newHash != 0;
}

inline bool ValidRepairKey(const RepairKey& key) {
    return key[0] && key[1] && key[0] != key[1];
}

inline std::array<int32_t, 2> RepairDelta(std::span<const uint64_t> live, const RepairKey& key,
                                         const std::array<uint16_t, 2>& counts) {
    std::array<int32_t, 2> delta{counts[0], counts[1]};
    for (uint64_t hash : live) {
        if (hash == key[0]) --delta[0];
        else if (hash == key[1]) --delta[1];
    }
    return delta;
}

struct RepairState {
    RepairKey key{};
    uint32_t ticket = 0;
    std::array<uint16_t, 2> counts{};
    std::array<std::vector<uint8_t>, 2> rows;
};

inline std::vector<uint8_t> EncodeRepairKey(const RepairKey& key) {
    std::vector<uint8_t> blob(sizeof(key));
    std::memcpy(blob.data(), key.data(), sizeof(key));
    return blob;
}

inline bool DecodeRepairKey(std::span<const uint8_t> blob, RepairKey& key) {
    if (blob.size() != sizeof(key)) return false;
    std::memcpy(key.data(), blob.data(), sizeof(key));
    return ValidRepairKey(key);
}

// One row of each hash is sufficient. The regular Meadow row codec keeps the
// receiving store's content identity consistent with append and join.
inline constexpr size_t kRepairHeader = sizeof(RepairKey) + sizeof(uint32_t) + 4 * sizeof(uint16_t);
inline constexpr size_t kRepairBlobLimit = blob_chunks::MaxBlobBytes();

inline std::vector<uint8_t> EncodeRepairState(const RepairState& state) {
    auto blob = EncodeRepairKey(state.key);
    blob.resize(kRepairHeader);
    std::memcpy(blob.data() + 16, &state.ticket, 4);
    std::memcpy(blob.data() + 20, state.counts.data(), 4);
    for (size_t i = 0; i < state.rows.size(); ++i) {
        if (blob.size() + state.rows[i].size() > kRepairBlobLimit) return {};
        const auto size = static_cast<uint16_t>(state.rows[i].size());
        std::memcpy(blob.data() + 24 + 2 * i, &size, 2);
        blob.insert(blob.end(), state.rows[i].begin(), state.rows[i].end());
    }
    return blob;
}

inline bool DecodeRepairState(std::span<const uint8_t> blob, RepairState& state) {
    if (blob.size() < kRepairHeader || blob.size() > kRepairBlobLimit ||
        !DecodeRepairKey(blob.first(sizeof(RepairKey)), state.key)) return false;
    std::memcpy(&state.ticket, blob.data() + 16, 4);
    std::memcpy(state.counts.data(), blob.data() + 20, 4);
    if (!state.ticket || size_t{state.counts[0]} + state.counts[1] > kMaxRows) return false;
    size_t offset = kRepairHeader;
    for (size_t i = 0; i < state.rows.size(); ++i) {
        uint16_t size = 0;
        std::memcpy(&size, blob.data() + 24 + 2 * i, 2);
        if (offset + size > blob.size() || (size == 0) != (state.counts[i] == 0)) return false;
        state.rows[i].assign(blob.begin() + offset, blob.begin() + offset + size);
        offset += size;
    }
    return offset == blob.size();
}

}  // namespace coop::meadow_rename_wire
