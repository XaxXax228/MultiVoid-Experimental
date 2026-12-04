// The complete contents are the cross-peer delete identity as well as the appended row.
#pragma once
#include "ue_wrap/world/email.h"
#include "coop/net/bounded_blob.h"
#include "coop/net/protocol.h"
#include <algorithm>

namespace coop::email_wire {

using ue_wrap::email::Row;

inline std::vector<uint8_t> SerializeRow(const Row& r) {
    const bool wide = r.topic.size() > UINT16_MAX || r.text.size() > UINT16_MAX || r.pfpLeaf.size() > UINT16_MAX;
    const size_t width = wide ? 4 : 2;
    const std::wstring* fields[] = {&r.topic, &r.text, &r.pfpLeaf};
    size_t bytes = 2 + 3 * width;
    for (auto field : fields) {
        if (field->size() > (bounded_blob::kMaxExpandedBytes - bytes) / 2) return {};
        bytes += 2 * field->size();
    }
    std::vector<uint8_t> out;
    out.reserve(bytes);
    out.push_back(wide ? 2 : 1);
    out.push_back(r.username);
    for (auto field : fields)
        for (size_t i = 0; i < width; ++i) out.push_back(static_cast<uint8_t>(field->size() >> (8 * i)));
    for (auto field : fields) {
        for (wchar_t ch : *field) {
            out.push_back(static_cast<uint8_t>(ch));
            out.push_back(static_cast<uint8_t>(ch >> 8));
        }
    }
    return out;
}

inline bool DeserializeRow(const std::vector<uint8_t>& raw, Row& out) {
    if (raw.empty() || (raw[0] != 1 && raw[0] != 2)) return false;
    const size_t width = raw[0] == 1 ? 2 : 4;
    const size_t head = 2 + 3 * width;
    if (raw.size() < head || raw.size() > bounded_blob::kMaxExpandedBytes) return false;
    uint32_t sizes[3]{};
    size_t off = 2;
    size_t remaining = raw.size() - head;
    for (auto& length : sizes) {
        for (size_t i = 0; i < width; ++i) length |= static_cast<uint32_t>(raw[off++]) << (8 * i);
        if (length > remaining / 2) return false;
        remaining -= length * 2;
    }
    if (remaining != 0) return false;
    out.username = raw[1];
    std::wstring* fields[] = {&out.topic, &out.text, &out.pfpLeaf};
    for (size_t i = 0; i < 3; ++i) {
        fields[i]->resize(sizes[i]);
        for (auto& ch : *fields[i]) {
            ch = static_cast<wchar_t>(raw[off] | (raw[off + 1] << 8));
            off += 2;
        }
    }
    return true;
}


// Large incompressible rows use consecutive envelopes on the same ordered mail lane.
inline constexpr uint8_t kPart = 0xe4;
inline constexpr size_t kPartHead = 13;
inline constexpr size_t kPartPayload = 32 * 1024;
inline constexpr size_t kTransportMax = sizeof(coop::net::BlobChunkPayload{}.data) * 255;

struct Delivery {
    std::vector<uint8_t> bytes;

    bool Prepare(std::vector<uint8_t> row) {
        if (row.empty() || row.size() > bounded_blob::kMaxExpandedBytes) return false;
        // Wrap leaves the original intact if a whole row cannot fit in one compressed message.
        bounded_blob::Wrap(row, kTransportMax);
        bytes = std::move(row);
        return true;
    }

    bool Split() const { return bytes.size() > kTransportMax; }
    size_t Count() const { return Split() ? (bytes.size() + kPartPayload - 1) / kPartPayload : 1; }

    std::vector<uint8_t> Piece(uint32_t transfer, size_t index) const {
        if (!Split()) return index == 0 ? bytes : std::vector<uint8_t>{};
        if (index >= Count()) return {};
        const size_t offset = index * kPartPayload;
        const size_t length = std::min(kPartPayload, bytes.size() - offset);
        std::vector<uint8_t> part(kPartHead + length);
        part[0] = kPart;
        const uint32_t total = static_cast<uint32_t>(bytes.size());
        const uint32_t position = static_cast<uint32_t>(offset);
        std::memcpy(part.data() + 1, &transfer, 4);
        std::memcpy(part.data() + 5, &total, 4);
        std::memcpy(part.data() + 9, &position, 4);
        std::memcpy(part.data() + kPartHead, bytes.data() + offset, length);
        return part;
    }
};

enum class PieceResult { Complete, Waiting, Invalid };

struct Receiver {
    uint32_t transfer = 0;
    uint32_t total = 0;
    std::vector<uint8_t> bytes;

    PieceResult Accept(std::vector<uint8_t>& part) {
        if (part.empty() || part.size() > kTransportMax) return PieceResult::Invalid;
        if (part.front() != kPart) {
            if (!bounded_blob::Unwrap(part, kTransportMax)) return PieceResult::Invalid;
            return PieceResult::Complete;
        }
        if (part.size() <= kPartHead) return PieceResult::Invalid;
        uint32_t id, size, offset;
        std::memcpy(&id, part.data() + 1, 4);
        std::memcpy(&size, part.data() + 5, 4);
        std::memcpy(&offset, part.data() + 9, 4);
        if (!id || size <= kTransportMax || size > bounded_blob::kMaxExpandedBytes || offset >= size ||
            offset % kPartPayload != 0 || part.size() - kPartHead != std::min(kPartPayload, size_t(size - offset)))
            return PieceResult::Invalid;
        if (!offset) {
            transfer = id;
            total = size;
            bytes.clear();
        }
        if (id != transfer || size != total || offset != bytes.size()) return PieceResult::Invalid;
        bytes.insert(bytes.end(), part.begin() + kPartHead, part.end());
        if (bytes.size() != total) return PieceResult::Waiting;
        part = std::move(bytes);
        transfer = total = 0;
        return PieceResult::Complete;
    }
};

}  // namespace coop::email_wire
