#pragma once
#include "coop/net/protocol.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace coop::photo_print_wire {
constexpr uint32_t kMaxImage = 2 * 1024 * 1024; // stock 704 x 576 JPEG
constexpr size_t kHead = 18;
inline bool KeyChar(uint8_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}
struct Part {
    std::wstring key;
    uint32_t size = 0, offset = 0;
    uint64_t hash = 0;
    const uint8_t* data = nullptr;
    size_t len = 0;
};
inline bool Parse(const net::BlobChunkPayload& p, Part& v) {
    if (!p.blobSeq || p.chunks != 1 || p.chunkIdx || p.chunkLen <= kHead || p.chunkLen > sizeof(p.data) ||
        p.data[0] != 1) {
        return false;
    }
    const size_t n = p.data[1];
    if (!n || n > 63 || kHead + n >= p.chunkLen) {
        return false;
    }
    std::memcpy(&v.size, p.data + 2, 4);
    std::memcpy(&v.offset, p.data + 6, 4);
    std::memcpy(&v.hash, p.data + 10, 8);
    v.len = p.chunkLen - kHead - n;
    if (!v.size || v.size > kMaxImage || v.offset >= v.size || v.len > v.size - v.offset) {
        return false;
    }
    v.key.clear();
    for (size_t i = 0; i < n; ++i) {
        const auto c = p.data[kHead + i];
        if (!KeyChar(c)) {
            return false;
        }
        v.key.push_back(static_cast<wchar_t>(c));
    }
    v.data = p.data + kHead + n;
    return true;
}
inline size_t Make(net::BlobChunkPayload& p, uint32_t seq, const std::wstring& key,
                   const std::vector<uint8_t>& data, uint64_t hash, size_t offset) {
    if (!seq || key.empty() || key.size() > 63 || data.size() > kMaxImage || offset >= data.size()) {
        return 0;
    }
    for (auto c : key) {
        if (c > 127 || !KeyChar(static_cast<uint8_t>(c))) {
            return 0;
        }
    }
    p = {};
    p.blobSeq = seq;
    p.chunks = 1;
    p.data[0] = 1;
    p.data[1] = static_cast<uint8_t>(key.size());
    const uint32_t n = static_cast<uint32_t>(data.size()), off = static_cast<uint32_t>(offset);
    std::memcpy(p.data + 2, &n, 4);
    std::memcpy(p.data + 6, &off, 4);
    std::memcpy(p.data + 10, &hash, 8);
    for (size_t i = 0; i < key.size(); ++i) {
        p.data[kHead + i] = static_cast<uint8_t>(key[i]);
    }
    const size_t begin = kHead + key.size(), count = (std::min)(data.size() - offset, sizeof(p.data) - begin);
    std::memcpy(p.data + begin, data.data() + offset, count);
    p.chunkLen = static_cast<uint16_t>(begin + count);
    return count;
}
struct Receiver {
    std::wstring key;
    uint32_t seq = 0, size = 0;
    uint64_t hash = 0;
    std::vector<uint8_t> image;
    bool Feed(const Part& p, uint32_t id) {
        if (p.offset == 0) {
            key = p.key;
            seq = id;
            size = p.size;
            hash = p.hash;
            image.clear();
        }
        if (p.key != key || id != seq || size != p.size || hash != p.hash || p.offset != image.size()) {
            return false;
        }
        image.insert(image.end(), p.data, p.data + p.len);
        return image.size() == size;
    }
};
} // namespace coop::photo_print_wire
