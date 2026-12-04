#pragma once

#include "coop/items/save_record_wire.h"
#include "coop/net/blob_chunks.h"

#include <string_view>
#include <utility>

namespace coop::notebook_append_wire {

namespace W = coop::save_record_wire;
inline constexpr uint8_t kFree = 0xff;
inline constexpr size_t kMaxBytes = coop::blob_chunks::MaxBlobBytes();
inline constexpr size_t kMaxKeyChars = sizeof(coop::net::WireKey{}.data);

struct Request {
    std::wstring notebook;
    std::wstring sheet;
    std::vector<std::wstring> pages;
};

inline bool KeyOk(std::wstring_view key) {
    if (key.empty() || key.size() > kMaxKeyChars || key == L"None") return false;
    for (wchar_t unit : key)
        if (unit <= L' ' || unit > L'~') return false;
    return true;
}

inline std::vector<uint8_t> Pack(const Request& request) {
    if (!KeyOk(request.notebook) || !KeyOk(request.sheet) || request.notebook == request.sheet ||
        request.pages.empty() || request.pages.size() > W::kMaxRecords) return {};
    std::vector<uint8_t> bytes;
    W::AppWStr(bytes, request.notebook);
    W::AppWStr(bytes, request.sheet);
    W::AppU32(bytes, static_cast<uint32_t>(request.pages.size()));
    for (const auto& page : request.pages) {
        if (bytes.size() + 4 > kMaxBytes || page.size() > (kMaxBytes - bytes.size() - 4) / 2) return {};
        W::AppWStr(bytes, page);
    }
    return bytes;
}

inline bool Parse(const std::vector<uint8_t>& bytes, Request& request) {
    if (bytes.size() > kMaxBytes) return false;
    Request parsed;
    size_t offset = 0;
    uint32_t count = 0;
    if (!W::RdWStr(bytes, offset, parsed.notebook) || !KeyOk(parsed.notebook) ||
        !W::RdWStr(bytes, offset, parsed.sheet) || !KeyOk(parsed.sheet) || parsed.notebook == parsed.sheet ||
        !W::RdU32(bytes, offset, count) || count == 0 || count > W::kMaxRecords ||
        count > (bytes.size() - offset) / sizeof(uint32_t)) return false;
    parsed.pages.resize(count);
    for (auto& page : parsed.pages)
        if (!W::RdWStr(bytes, offset, page)) return false;
    if (offset != bytes.size()) return false;
    request = std::move(parsed);
    return true;
}

inline bool MergePages(uint8_t holder, const std::vector<std::wstring>& current,
                       const std::vector<std::wstring>& sheet, std::vector<std::wstring>& result) {
    if (holder != kFree || sheet.empty() || sheet.size() > W::kMaxRecords ||
        current.size() > W::kMaxRecords - sheet.size()) return false;
    result = current;
    result.insert(result.end(), sheet.begin(), sheet.end());
    return true;
}

// The host can append while the guest is opening its editor. Apply only what the editor changed to
// the host's newer pages, retaining pages appended past the editor's original last page.
inline bool RebaseEditorPages(const std::vector<std::wstring>& before, const std::vector<std::wstring>& edited,
                              const std::vector<std::wstring>& canonical, std::vector<std::wstring>& result) {
    if (canonical.size() < before.size() || edited.size() > W::kMaxRecords ||
        canonical.size() - before.size() > W::kMaxRecords - edited.size()) return false;
    result = canonical;
    if (before.size() == edited.size()) {
        for (size_t i = 0; i < before.size(); ++i)
            if (before[i] != edited[i]) result[i] = edited[i];
        return true;
    }
    size_t prefix = 0;
    while (prefix < before.size() && prefix < edited.size() && before[prefix] == edited[prefix]) ++prefix;
    size_t oldEnd = before.size(), newEnd = edited.size();
    while (oldEnd > prefix && newEnd > prefix && before[oldEnd - 1] == edited[newEnd - 1]) {
        --oldEnd;
        --newEnd;
    }
    const auto insertion = result.erase(result.begin() + prefix, result.begin() + oldEnd);
    result.insert(insertion, edited.begin() + prefix, edited.begin() + newEnd);
    return true;
}

}  // namespace coop::notebook_append_wire
