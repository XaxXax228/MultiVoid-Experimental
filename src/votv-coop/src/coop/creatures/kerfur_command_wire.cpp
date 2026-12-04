// coop/creatures/kerfur_command_wire.cpp -- see coop/creatures/kerfur_command_wire.h.

#include "coop/creatures/kerfur_command_wire.h"

#include "coop/creatures/kerfur_command.h"
#include "coop/net/blob_chunks.h"
#include "coop/net/bounded_blob.h"
#include "coop/items/save_record_wire.h"
#include "ue_wrap/actors/kerfur_visual.h"

#include <chrono>
#include <cstring>

namespace coop::kerfur_command_wire {
namespace {

namespace prw = coop::props::prop_record_wire;

// A half-assembled command is dropped after this long, swept once a second.
constexpr std::chrono::seconds kAssemblyTtl{10};
constexpr std::chrono::seconds kSweepEvery{1};

coop::blob_chunks::Assembler g_asm;
std::chrono::steady_clock::time_point g_nextSweep{};

bool Fail(const char** why, const char* text) {
    if (why) *why = text;
    return false;
}

bool TakesAccessory(uint8_t command) {
    using C = coop::kerfur_command::Command;
    return command == static_cast<uint8_t>(C::Equip) || command == static_cast<uint8_t>(C::Unequip);
}

bool AccessoryOk(uint8_t row) {
    return row != 0 && row <= ue_wrap::kerfur_visual::kAccessoryCount;
}

}  // namespace

std::vector<uint8_t> Pack(const Request& r) {
    if (r.hasRecord && r.head.command != static_cast<uint8_t>(coop::kerfur_command::Command::GetReports)) return {};
    if (TakesAccessory(r.head.command) ? !AccessoryOk(r.accessory) : r.accessory != 0) return {};
    coop::net::KerfurCommandPayload head = r.head;
    head.flags = r.hasRecord ? kFlagRecord : 0;
    head._pad[0] = head._pad[1] = 0;
    std::vector<uint8_t> tail;
    if (r.hasRecord && !prw::AppRecord(tail, r.record)) {
        // A fixed first byte distinguishes a raw extended record from its compressed envelope.
        tail = {0};
        save_record_wire::SerSave(tail, r.record);
        if (!bounded_blob::Wrap(tail, kMaxBlobBytes - kHeadBytes, kMaxExpandedDisc)) return {};
        head.flags |= kFlagLargeRecord;
    }
    std::vector<uint8_t> b(kHeadBytes);
    std::memcpy(b.data(), &head, kHeadBytes);
    if (r.accessory) b.push_back(r.accessory);
    b.insert(b.end(), tail.begin(), tail.end());
    return b;
}

Parse ParseBlob(const std::vector<uint8_t>& blob, Request& out, const char** why) {
    if (why) *why = "";
    out = Request{};
    if (blob.size() < kHeadBytes || blob.size() > kMaxBlobBytes) {
        Fail(why, "command size outside bounds");
        return Parse::Malformed;
    }
    std::memcpy(&out.head, blob.data(), kHeadBytes);
    if (out.head.flags != 0 && out.head.flags != kFlagRecord && out.head.flags != (kFlagRecord | kFlagLargeRecord)) {
        Fail(why, "unknown flag bits");
        return Parse::Malformed;
    }
    if (out.head._pad[0] != 0 || out.head._pad[1] != 0) {
        Fail(why, "pad not zero");
        return Parse::Malformed;
    }
    out.hasRecord = (out.head.flags & kFlagRecord) != 0;
    if (!out.hasRecord) {
        if (TakesAccessory(out.head.command)) {
            if (blob.size() != kHeadBytes + 1 || !AccessoryOk(blob[kHeadBytes])) {
                Fail(why, "invalid accessory row");
                return Parse::Malformed;
            }
            out.accessory = blob[kHeadBytes];
            return Parse::Ok;
        }
        if (blob.size() != kHeadBytes) {
            Fail(why, "bytes after the head");
            return Parse::Malformed;
        }
        return Parse::Ok;
    }
    if (out.head.command != static_cast<uint8_t>(coop::kerfur_command::Command::GetReports)) {
        Fail(why, "a record on a command that takes none");
        return Parse::Malformed;
    }
    if (out.head.flags & kFlagLargeRecord) {
        std::vector<uint8_t> raw(blob.begin() + kHeadBytes, blob.end());
        size_t pos = 1;
        if (!bounded_blob::Unwrap(raw, kMaxBlobBytes - kHeadBytes, kMaxExpandedDisc) ||
            raw.empty() || raw[0] != 0 || !save_record_wire::DeSave(raw, pos, out.record) || pos != raw.size()) {
            Fail(why, "extended disc record did not decode exactly");
            return Parse::Malformed;
        }
        return Parse::Ok;
    }
    size_t o = kHeadBytes;
    if (!prw::RdRecordToEnd(blob, o, out.record, why)) return Parse::Malformed;
    return Parse::Ok;
}

bool Send(coop::net::Session* session, const Request& r) {
    const std::vector<uint8_t> blob = Pack(r);
    return !blob.empty() &&
           coop::blob_chunks::SendBlob(session, coop::net::ReliableKind::KerfurCommand, r.head.requestId, blob);
}

Feed OnChunk(const coop::net::BlobChunkPayload& chunk, uint8_t senderSlot, Request& out, const char** why) {
    // A header that declares more chunks than the ceiling needs is refused before the assembler reserves for it, as MTA's
    // latent receiver refuses a declared size at the first part (CLatentReceiver.cpp:128-129).
    if (chunk.chunks == 0 || chunk.chunks > kMaxChunks) {
        Fail(why, "header declares more chunks than a command needs");
        return Feed::Malformed;
    }
    std::vector<uint8_t> blob;
    if (!g_asm.OnChunk(chunk, senderSlot, blob)) return Feed::Incomplete;
    if (blob.size() > kMaxBlobBytes) {
        Fail(why, "blob past the ceiling");
        return Feed::Malformed;
    }
    return ParseBlob(blob, out, why) == Parse::Ok ? Feed::Ok : Feed::Malformed;
}

void Sweep() {
    if (g_asm.Idle()) return;
    const auto now = std::chrono::steady_clock::now();
    if (now < g_nextSweep) return;
    g_nextSweep = now + kSweepEvery;
    g_asm.Sweep(now, kAssemblyTtl);
}

void OnPeerGone(uint8_t slot) { g_asm.ClearSlot(slot); }

void OnDisconnect() { g_asm.Clear(); }

}  // namespace coop::kerfur_command_wire
