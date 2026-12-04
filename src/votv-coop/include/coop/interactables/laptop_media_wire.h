// Lossless slot and buffer payloads. An oversized laptop ZIP entry is the single
// device in its canonical or claim. The buffer lane wraps its entire message separately.
#pragma once

#include "coop/net/bounded_blob.h"
#include "coop/props/disc_record_ceiling.h"
#include "coop/text/utf8_codec.h"
#include "ue_wrap/devices/floppy_slot.h"
#include "ue_wrap/devices/laptop.h"

namespace coop::laptop_media_wire {

namespace FS = ue_wrap::floppy_slot;
namespace L = ue_wrap::laptop;

inline void PutU16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>(v >> 8));
}
inline void PutU32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
}
inline void PutU64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
}
inline void PutStr(std::vector<uint8_t>& b, const std::wstring& w) {
    const std::string u = coop::text::ToUtf8Exact(w);
    PutU32(b, static_cast<uint32_t>(u.size()));
    b.insert(b.end(), u.begin(), u.end());
}

struct Reader {
    const uint8_t* p; size_t n, off = 0;
    bool ok = true;
    template<class Integer>
    Integer ReadInteger() {
        if (sizeof(Integer) > n - off) {
            ok = false;
            return 0;
        }
        Integer value = 0;
        std::memcpy(&value, p + off, sizeof(value));
        off += sizeof(value);
        return value;
    }
    uint8_t U8() { return ReadInteger<uint8_t>(); }
    uint16_t U16() { return ReadInteger<uint16_t>(); }
    uint32_t U32() { return ReadInteger<uint32_t>(); }
    uint64_t U64() { return ReadInteger<uint64_t>(); }
    std::wstring Str() {
        const uint32_t len = U32();
        if (!ok || len > n - off) { ok = false; return std::wstring(); }
        std::wstring w;
        const bool wellFormed = coop::text::FromUtf8Strict(reinterpret_cast<const char*>(p + off), len, &w);
        off += len;
        if (!wellFormed) { ok = false; return std::wstring(); }
        return w;
    }
};

struct Slot {
    FS::Scalars st;
    FS::Content c;
};

// An empty slot is a type and nothing else. What the device still holds in its other fields is
// residue its own eject left behind, so carrying it would put a stale disc's JSON on the wire for
// every empty box in the connect set.
inline void PackSlot(std::vector<uint8_t>& b, const Slot& s) {
    PutU32(b, static_cast<uint32_t>(s.st.floppyType));
    if (s.st.floppyType < 0) return;
    PutU32(b, static_cast<uint32_t>(s.st.readWrites));
    b.push_back(s.st.zip ? 1 : 0);
    PutStr(b, s.c.nametype);
    PutStr(b, s.c.objectData);
    PutU16(b, static_cast<uint16_t>(s.c.data.size()));
    for (const auto& row : s.c.data) PutStr(b, row);
}

inline bool ParseSlot(Reader& r, Slot& out) {
    out.st.floppyType = static_cast<int32_t>(r.U32());
    if (!r.ok) return false;
    if (out.st.floppyType < 0) return true;  // empty: the type is the whole body
    out.st.readWrites = static_cast<int32_t>(r.U32());
    out.st.zip        = r.U8() != 0;
    out.c.nametype    = r.Str();
    out.c.objectData  = r.Str();
    const uint16_t rows = r.U16();
    if (rows > 4096) return false;  // bound used by the engine field reader
    for (uint16_t i = 0; i < rows && r.ok; ++i) out.c.data.push_back(r.Str());
    return r.ok;
}

inline bool ReadEntry(Reader& r, FS::DeviceKind kind, uint8_t& index, Slot& out) {
    index = r.U8();
    if (!r.ok) return false;
    if (index != coop::bounded_blob::kCompressed) return ParseSlot(r, out);
    if (kind != FS::DeviceKind::Laptop) return false;
    // The laptop is the sole device in its canonical set; one envelope fills the remaining entry.
    std::vector<uint8_t> bytes(r.p + r.off - 1, r.p + r.n);
    if (!coop::bounded_blob::Unwrap(bytes, coop::disc_record::MaxBodyBytes())) return false;
    Reader expanded{bytes.data(), bytes.size()};
    index = expanded.U8();
    r.off = r.n;
    return index == 0 && ParseSlot(expanded, out) && expanded.off == expanded.n &&
           out.st.floppyType >= 0 && out.st.zip;
}

// A slot that packs within the ceiling, or nothing.
inline bool PackOne(uint8_t index, const Slot& cur, std::vector<uint8_t>& out) {
    out.clear();
    if (cur.c.data.size() > 4096) return false;
    out.push_back(index);
    PackSlot(out, cur);
    if (out.size() <= coop::disc_record::MaxBodyBytes()) return true;
    return cur.st.zip && index == 0 && coop::bounded_blob::Wrap(out, coop::disc_record::MaxBodyBytes());
}

inline std::vector<uint8_t> PackCanonical(const L::BufferQuad& q, uint32_t gen) {
    std::vector<uint8_t> b;
    b.push_back(1);
    PutU32(b, gen);
    PutU32(b, static_cast<uint32_t>(q.readWrites));
    PutU16(b, static_cast<uint16_t>(q.data.size()));
    for (const auto& s : q.data) PutStr(b, s);
    PutU16(b, static_cast<uint16_t>(q.buffer.size()));
    for (const auto& s : q.buffer) PutStr(b, s);
    PutU16(b, static_cast<uint16_t>(q.bufferUids.size()));
    for (int32_t u : q.bufferUids) PutU32(b, static_cast<uint32_t>(u));
    return b;
}

// Preserve the complete disk and internal buffer when a full ZIP needs compression.
inline std::vector<uint8_t> PackCanonicalBounded(const L::BufferQuad& q, uint32_t gen) {
    // The native field reader supports at most 4096 entries per array.
    if (q.data.size() > 4096 || q.buffer.size() > 4096 || q.bufferUids.size() > 4096) return {};
    auto bytes = PackCanonical(q, gen);
    if (!coop::bounded_blob::Wrap(bytes, coop::blob_chunks::MaxBlobBytes())) bytes.clear();
    return bytes;
}

inline bool ParseCanonical(Reader& r, L::BufferQuad& q) {
    q.readWrites = static_cast<int32_t>(r.U32());
    uint16_t n = r.U16();
    if (n > 4096) return false;
    for (uint16_t i = 0; i < n && r.ok; ++i) q.data.push_back(r.Str());
    n = r.U16();
    if (n > 4096) return false;
    for (uint16_t i = 0; i < n && r.ok; ++i) q.buffer.push_back(r.Str());
    n = r.U16();
    if (n > 4096) return false;
    for (uint16_t i = 0; i < n && r.ok; ++i) q.bufferUids.push_back(static_cast<int32_t>(r.U32()));
    return r.ok;
}

}  // namespace coop::laptop_media_wire
