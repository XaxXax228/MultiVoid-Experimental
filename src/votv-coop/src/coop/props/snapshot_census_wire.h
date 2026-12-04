#pragma once

#include "miniz.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace coop::snapshot_census::wire {

using Counts = std::unordered_map<std::wstring, uint32_t>;
using Bytes = std::vector<uint8_t>;
static_assert(sizeof(wchar_t) == 2, "the census names use Windows UTF-16");

// Experimental wire extension. A plain tail begins with its class count and fits inside one packet,
// so this value cannot be the count of a plain tail. The expanded size is capped on both peers.
constexpr uint16_t kDeflated = 0xffff;
constexpr size_t kMaxExpanded = 8192;

template<class T>
inline void Append(Bytes& out, T value) {
    const auto* p = reinterpret_cast<const uint8_t*>(&value);
    out.insert(out.end(), p, p + sizeof(value));
}

inline void AppendRow(Bytes& out, const std::wstring& name, uint32_t count) {
    Append(out, static_cast<uint16_t>(name.size()));
    const auto* p = reinterpret_cast<const uint8_t*>(name.data());
    out.insert(out.end(), p, p + name.size() * sizeof(wchar_t));
    Append(out, count);
}

inline size_t Encode(const Counts& counts, size_t budget, Bytes& out) {
    out.clear();
    if (budget < sizeof(uint16_t)) return 0;
    std::vector<Counts::const_iterator> ranked;
    for (auto it = counts.begin(); it != counts.end(); ++it) ranked.push_back(it);
    std::sort(ranked.begin(), ranked.end(), [](auto l, auto r) {
        return l->second != r->second ? l->second > r->second : l->first < r->first;
    });

    Bytes all(sizeof(uint16_t), 0);
    out.resize(sizeof(uint16_t), 0);
    bool complete = ranked.size() < kDeflated;
    uint16_t emitted = 0;
    for (auto it : ranked) {
        const auto& name = it->first;
        if (name.empty() || name.size() > UINT16_MAX || it->second == 0) {
            complete = false;
            continue;
        }
        const size_t bytes = sizeof(uint16_t) + name.size() * sizeof(wchar_t) + sizeof(uint32_t);
        if (out.size() + bytes <= budget) {
            AppendRow(out, name, it->second);
            ++emitted;
        }
        if (all.size() + bytes > kMaxExpanded) complete = false;
        if (complete) AppendRow(all, name, it->second);
    }
    std::memcpy(out.data(), &emitted, sizeof(emitted));
    // Keep the existing encoding when it carries all classes, or when compressing the complete
    // list cannot help. The plain fallback retains the largest populations first.
    if (emitted == ranked.size() || !complete || budget <= 4) return emitted;
    const auto total = static_cast<uint16_t>(ranked.size());
    std::memcpy(all.data(), &total, sizeof(total));
    Bytes packed;
    Append(packed, kDeflated);
    Append(packed, static_cast<uint16_t>(all.size()));
    packed.resize(budget);
    mz_ulong size = static_cast<mz_ulong>(budget - 4);
    if (mz_compress2(packed.data() + 4, &size, all.data(), static_cast<mz_ulong>(all.size()), 1) != MZ_OK)
        return emitted;
    packed.resize(4 + size);
    out.swap(packed);
    return total;
}

template<class T>
inline bool Take(const uint8_t*& p, size_t& remaining, T& value) {
    if (remaining < sizeof(T)) return false;
    std::memcpy(&value, p, sizeof(T));
    p += sizeof(T);
    remaining -= sizeof(T);
    return true;
}

inline bool Decode(const uint8_t* p, size_t remaining, Counts& out) {
    out.clear();
    uint16_t rows = 0;
    if (!p || !Take(p, remaining, rows)) return false;
    Bytes expanded;
    if (rows == kDeflated) {
        uint16_t size = 0;
        if (!Take(p, remaining, size) || size < 2 || size > kMaxExpanded) return false;
        expanded.resize(size);
        mz_ulong written = size, consumed = static_cast<mz_ulong>(remaining);
        if (mz_uncompress2(expanded.data(), &written, p, &consumed) != MZ_OK ||
            written != size || consumed != remaining) return false;
        p = expanded.data();
        remaining = size;
        if (!Take(p, remaining, rows)) return false;
    }
    Counts parsed;
    for (uint16_t i = 0; i < rows; ++i) {
        uint16_t chars = 0;
        if (!Take(p, remaining, chars) || !chars) return false;
        const size_t bytes = static_cast<size_t>(chars) * sizeof(wchar_t);
        if (bytes > remaining) return false;
        std::wstring name(chars, L'\0');
        std::memcpy(name.data(), p, bytes);
        p += bytes;
        remaining -= bytes;
        uint32_t count = 0;
        if (!Take(p, remaining, count) || !count || count > INT32_MAX ||
            !parsed.emplace(std::move(name), count).second) return false;
    }
    if (remaining) return false;
    out.swap(parsed);
    return true;
}

}  // namespace coop::snapshot_census::wire
