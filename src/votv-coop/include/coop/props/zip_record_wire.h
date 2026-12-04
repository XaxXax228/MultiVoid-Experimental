// Compact native white ZIP records on the world-prop and container lanes.
// Ordinary save records keep their current format. A compact record starts where the class
// string length would be and uses an otherwise invalid length as a marker:
// [marker:u32][metadata bytes:u16][ZIP bytes:u16][save record with empty strings[0]][ZIP bytes].
#pragma once

#include "coop/interactables/drive_drop_wire.h"
#include "coop/items/save_record_wire.h"

#include <numeric>
#include <utility>
#include <vector>

namespace coop::props::zip_record_wire {

namespace W = save_record_wire;
namespace SR = ue_wrap::save_record;
namespace FD = ue_wrap::floppy_disc;

inline constexpr uint32_t kMarker = 0xffffffffu;
inline constexpr size_t kHeadBytes = sizeof(uint32_t) + 2 * sizeof(uint16_t);
inline constexpr size_t kMaxMetadataBytes = 4096;
// Leave room for the surrounding key or container headers on each reliable lane.
inline constexpr size_t kMaxWireBytes = blob_chunks::MaxBlobBytes() - 64;
inline constexpr size_t kMaxExpandedBytes = drive_drop_wire::kMaxExpandedZip;
inline constexpr size_t kCompressAboveBytes = 2048;

inline bool HasMarker(const std::vector<uint8_t>& b, size_t offset) {
    uint32_t marker = 0;
    return W::RdU32(b, offset, marker) && marker == kMarker;
}

inline bool HasZipFields(const SR::SaveRecord& r) {
    return r.className == FD::kZipClassName && !r.ints.empty() && !r.ints[0].empty() &&
           !r.strings.empty();
}

inline bool Append(std::vector<uint8_t>& b, const SR::SaveRecord& r, size_t& expandedLeft) {
    if (HasZipFields(r)) {
        const auto& rows = r.strings[0];
        const size_t reportBytes = std::accumulate(rows.begin(), rows.end(), size_t{0},
            [](size_t total, const std::wstring& row) { return total + 4 + row.size() * 2; });
        if (reportBytes > kCompressAboveBytes) {
            auto zipped = drive_drop_wire::PackZip(r.ints[0][0], rows, kMaxWireBytes - kHeadBytes);
            if (!zipped.empty() && zipped.size() + kHeadBytes < reportBytes) {
                SR::SaveRecord header = r;
                header.strings[0].clear();
                std::vector<uint8_t> meta;
                W::SerSave(meta, header);
                const size_t expanded = reportBytes + 2 * sizeof(uint16_t);
                if (meta.size() <= kMaxMetadataBytes && meta.size() + zipped.size() + kHeadBytes <= kMaxWireBytes) {
                    if (expanded > expandedLeft) return false;
                    expandedLeft -= expanded;
                    W::AppU32(b, kMarker);
                    W::AppU16(b, static_cast<uint16_t>(meta.size()));
                    W::AppU16(b, static_cast<uint16_t>(zipped.size()));
                    b.insert(b.end(), meta.begin(), meta.end());
                    b.insert(b.end(), zipped.begin(), zipped.end());
                    return true;
                }
            }
        }
    }
    W::SerSave(b, r);
    return true;
}

inline bool Read(const std::vector<uint8_t>& b, size_t& offset, SR::SaveRecord& r, size_t& expandedLeft) {
    if (!HasMarker(b, offset)) return W::DeSave(b, offset, r);
    offset += sizeof(kMarker);
    uint16_t metaBytes = 0, zipBytes = 0;
    if (!W::RdU16(b, offset, metaBytes) || !W::RdU16(b, offset, zipBytes) || metaBytes == 0 ||
        metaBytes > kMaxMetadataBytes || zipBytes <= sizeof(uint32_t) ||
        kHeadBytes + metaBytes + zipBytes > kMaxWireBytes ||
        static_cast<size_t>(metaBytes) + zipBytes > b.size() - offset) return false;
    const auto begin = b.begin() + offset;
    const std::vector<uint8_t> meta(begin, begin + metaBytes);
    size_t metaOffset = 0;
    if (!W::DeSave(meta, metaOffset, r) || metaOffset != meta.size() || !HasZipFields(r) || !r.strings[0].empty())
        return false;
    const std::vector<uint8_t> zipped(begin + metaBytes, begin + metaBytes + zipBytes);
    FD::DiscContent contents;
    size_t zipOffset = 0;
    uint32_t expanded = 0;
    if (!W::RdU32(zipped, zipOffset, expanded) ||
        !drive_drop_wire::ParseZip(zipped, contents, expandedLeft) || contents.readWrites != r.ints[0][0])
        return false;
    offset += metaBytes + zipBytes;
    expandedLeft -= expanded;
    r.strings[0] = std::move(contents.data);
    return true;
}

}  // namespace coop::props::zip_record_wire
