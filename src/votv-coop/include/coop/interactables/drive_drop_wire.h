// The guest's drop of a signal drive or a floppy disk: [flags: u8][placement][contents].
// The whole request is read before spawning the host's copy.
#pragma once

#include "coop/interactables/signal_wire.h"
#include "coop/items/save_record_wire.h"
#include "coop/net/blob_chunks.h"
#include "coop/net/protocol.h"
#include "ue_wrap/actors/floppy_disc.h"

#include "miniz.h"

#include <cmath>
#include <cstring>
#include <cwctype>
#include <optional>
#include <utility>
#include <vector>

namespace coop::drive_drop_wire {

inline constexpr size_t kHeadBytes = 1 + sizeof(net::PropDropIntentPayload);
inline constexpr size_t kMaxBytes = blob_chunks::MaxBlobBytes();
inline constexpr size_t kMaxDriveBytes = 4 * sizeof(net::BlobChunkPayload{}.data);
inline constexpr size_t kMaxExpandedZip = 4u * 1024u * 1024u;
inline constexpr uint16_t kZipWrites = 1024;
inline constexpr uint8_t kFlagBirth = 1;
inline constexpr uint8_t kFlagDisc = 2;

struct Request {
    net::PropDropIntentPayload drop{};
    ue_wrap::signal_dynamic::Row row;
    std::optional<ue_wrap::floppy_disc::DiscContent> disc;
    bool freshBirth = false;
};

inline bool IsNoneLeaf(const std::wstring& name) {
    return name.size() == 4 && std::towlower(name[0]) == L'n' && std::towlower(name[1]) == L'o' &&
           std::towlower(name[2]) == L'n' && std::towlower(name[3]) == L'e';
}

inline bool RowSane(const ue_wrap::signal_dynamic::Row& row) {
    for (float v : {row.size, row.decoded, row.downloadedAtQuality, row.locX, row.locY})
        if (!std::isfinite(v)) return false;
    return row.size >= 0.f && row.decoded >= 0.f && !IsNoneLeaf(row.object) && !IsNoneLeaf(row.signal);
}

inline std::vector<uint8_t> PackDrive(const ue_wrap::signal_dynamic::Row& row) {
    if (!RowSane(row) || !row.image.empty() || row.name.size() > signal_wire::kNameCap ||
        row.id.size() > signal_wire::kIdCap || row.object.size() > signal_wire::kObjectCap ||
        row.signal.size() > signal_wire::kSignalCap) return {};
    return signal_wire::Serialize(row);
}

inline std::vector<uint8_t> PackZip(int32_t readWrites, const std::vector<std::wstring>& rows, size_t maxBytes) {
    namespace W = save_record_wire;
    constexpr size_t kPrefix = sizeof(uint32_t);
    if (maxBytes <= kPrefix || readWrites < 0 || readWrites > kZipWrites || rows.size() > kZipWrites) return {};
    std::vector<uint8_t> raw;
    W::AppU16(raw, static_cast<uint16_t>(readWrites));
    W::AppU16(raw, static_cast<uint16_t>(rows.size()));
    for (const auto& row : rows) {
        if (row.size() > W::kMaxStrLen || raw.size() + 4 + row.size() * 2 > kMaxExpandedZip) return {};
        W::AppWStr(raw, row);
    }
    std::vector<uint8_t> bytes;
    W::AppU32(bytes, static_cast<uint32_t>(raw.size()));
    mz_ulong size = static_cast<mz_ulong>(maxBytes - kPrefix);
    bytes.resize(kPrefix + size);
    if (mz_compress2(bytes.data() + kPrefix, &size, raw.data(), static_cast<mz_ulong>(raw.size()), 1) != MZ_OK)
        return {};
    bytes.resize(kPrefix + size);
    return bytes;
}

inline bool ParseZip(const std::vector<uint8_t>& bytes, ue_wrap::floppy_disc::DiscContent& zip,
                     size_t maxExpandedBytes = kMaxExpandedZip) {
    namespace W = save_record_wire;
    size_t offset = 0;
    uint32_t expandedSize = 0;
    if (!W::RdU32(bytes, offset, expandedSize) || expandedSize < 4 ||
        expandedSize > kMaxExpandedZip || expandedSize > maxExpandedBytes) return false;
    std::vector<uint8_t> raw(expandedSize);
    mz_ulong written = expandedSize, consumed = static_cast<mz_ulong>(bytes.size() - offset);
    if (mz_uncompress2(raw.data(), &written, bytes.data() + offset, &consumed) != MZ_OK ||
        written != expandedSize || consumed != bytes.size() - offset) return false;
    offset = 0;
    uint16_t writes = 0, rows = 0;
    if (!W::RdU16(raw, offset, writes) || writes > kZipWrites ||
        !W::RdU16(raw, offset, rows) || rows > kZipWrites) return false;
    zip.readWrites = writes;
    zip.data.resize(rows);
    for (auto& row : zip.data)
        if (!W::RdWStr(raw, offset, row)) return false;
    return offset == raw.size();
}

inline std::vector<uint8_t> Pack(const Request& request) {
    const auto bytes = request.disc ? PackZip(request.disc->readWrites, request.disc->data, kMaxBytes - kHeadBytes)
                                   : PackDrive(request.row);
    if (bytes.empty()) return {};
    std::vector<uint8_t> blob(kHeadBytes);
    blob[0] = (request.freshBirth ? kFlagBirth : 0) | (request.disc ? kFlagDisc : 0);
    std::memcpy(blob.data() + 1, &request.drop, sizeof(request.drop));
    blob.insert(blob.end(), bytes.begin(), bytes.end());
    return blob;
}

inline bool Parse(const std::vector<uint8_t>& blob, Request& out) {
    if (blob.size() <= kHeadBytes || blob.size() > kMaxBytes || (blob[0] & ~(kFlagBirth | kFlagDisc))) return false;
    Request request;
    request.freshBirth = (blob[0] & kFlagBirth) != 0;
    std::memcpy(&request.drop, blob.data() + 1, sizeof(request.drop));
    const auto& p = request.drop;
    if (p.key.len > sizeof(p.key.data) || p.className.len > sizeof(p.className.data) ||
        p.propName.len > sizeof(p.propName.data)) return false;
    for (float v : {p.locX, p.locY, p.locZ, p.rotPitch, p.rotYaw, p.rotRoll, p.scaleX, p.scaleY, p.scaleZ})
        if (!std::isfinite(v)) return false;
    const std::vector<uint8_t> bytes(blob.begin() + kHeadBytes, blob.end());
    if (blob[0] & kFlagDisc) {
        if (!ParseZip(bytes, request.disc.emplace())) return false;
    } else if (blob.size() > kMaxDriveBytes || !signal_wire::Deserialize(bytes, request.row) ||
               bytes != PackDrive(request.row)) {
        return false;
    }
    out = std::move(request);
    return true;
}

}  // namespace coop::drive_drop_wire
