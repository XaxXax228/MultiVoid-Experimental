#pragma once

#include "coop/net/wire_key_util.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

namespace coop::camera_name_wire {

// A camera row's native text commit takes Left(text, 16). Host state also carries saved and
// scripted names, which can exceed the edit limit (e.g. the cursed camera's name).
inline constexpr size_t kMaxEditUnits = 16;
inline constexpr size_t kMaxStateUnits = 96;
inline constexpr size_t kNameOffset = sizeof(net::WireKey) + 1;
inline constexpr size_t kMaxPacket = kNameOffset + 2 * kMaxStateUnits;
static_assert(kMaxPacket <= net::kMaxReliablePayload);

enum class Kind { Intent, State };

struct Name {
    std::wstring key;
    std::wstring text;
};

struct Packet {
    std::array<uint8_t, kMaxPacket> bytes{};
    int size = 0;
};

inline bool HighSurrogate(wchar_t unit) { return unit >= 0xd800 && unit <= 0xdbff; }
inline bool LowSurrogate(wchar_t unit) { return unit >= 0xdc00 && unit <= 0xdfff; }
inline bool ForbiddenUnit(wchar_t unit) {
    return !unit || unit == 0xfffe || unit == 0xffff || LowSurrogate(unit);
}

inline std::wstring NormalizeEdit(std::wstring_view text) {
    text = text.substr(0, kMaxEditUnits);
    if (!text.empty() && HighSurrogate(text.back())) text.remove_suffix(1);
    return std::wstring(text);
}

// Repair old saved or scripted text within the state envelope. An older editor could leave a
// lone high surrogate at the native 16-unit cutoff. Keep valid longer names and complete pairs.
inline std::wstring NormalizeState(std::wstring_view text) {
    std::wstring normalized(text.substr(0, kMaxStateUnits));
    for (size_t i = 0; i < normalized.size(); ++i) {
        wchar_t& unit = normalized[i];
        if (HighSurrogate(unit) && i + 1 < normalized.size() && LowSurrogate(normalized[i + 1])) {
            ++i;
        } else if (HighSurrogate(unit) || ForbiddenUnit(unit)) {
            unit = L'\ufffd';
        }
    }
    return normalized;
}

inline bool ValidText(std::wstring_view text, Kind kind) {
    if (text.size() > (kind == Kind::Intent ? kMaxEditUnits : kMaxStateUnits)) return false;
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t unit = text[i];
        if (ForbiddenUnit(unit)) return false;
        if (kind == Kind::Intent && (unit < 0x20 || unit == 0x7f)) return false;
        if (HighSurrogate(unit) && (++i == text.size() || !LowSurrogate(text[i]))) return false;
    }
    return true;
}

inline bool ValidKey(const std::wstring& key) {
    if (key.empty() || key.size() > sizeof(net::WireKey{}.data)) return false;
    for (wchar_t ch : key)
        if (ch < 0x21 || ch > 0x7e) return false;
    return true;
}

// WireKey, one UTF-16 unit count, then that many little-endian units. A clear has a zero count.
inline bool Encode(const std::wstring& key, std::wstring_view text, Kind kind, Packet& out) {
    if (!ValidKey(key) || !ValidText(text, kind)) return false;
    net::WireKey wire{};
    net::WireKeyFromString(key, wire);
    std::memcpy(out.bytes.data(), &wire, sizeof(wire));
    out.bytes[sizeof(wire)] = static_cast<uint8_t>(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const auto unit = static_cast<uint16_t>(text[i]);
        out.bytes[kNameOffset + 2 * i] = static_cast<uint8_t>(unit);
        out.bytes[kNameOffset + 2 * i + 1] = static_cast<uint8_t>(unit >> 8);
    }
    out.size = static_cast<int>(kNameOffset + 2 * text.size());
    return true;
}

inline bool Decode(const void* bytes, size_t size, Kind kind, Name& out) {
    if (!bytes || size < kNameOffset || size > kMaxPacket) return false;
    const auto* raw = static_cast<const uint8_t*>(bytes);
    net::WireKey wire{};
    std::memcpy(&wire, raw, sizeof(wire));
    if (!wire.len || wire.len > sizeof(wire.data)) return false;
    const size_t count = raw[sizeof(wire)];
    if (size != kNameOffset + 2 * count) return false;
    std::wstring key = net::StringFromWireKey(wire);
    if (!ValidKey(key)) return false;
    std::wstring text;
    text.reserve(count);
    for (size_t i = 0; i < count; ++i)
        text.push_back(static_cast<wchar_t>(raw[kNameOffset + 2 * i] | (raw[kNameOffset + 2 * i + 1] << 8)));
    if (!ValidText(text, kind)) return false;
    out.key = std::move(key);
    out.text = std::move(text);
    return true;
}

}  // namespace coop::camera_name_wire
