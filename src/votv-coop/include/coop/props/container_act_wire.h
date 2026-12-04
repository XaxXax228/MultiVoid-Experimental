// coop/props/container_act_wire.h -- the BYTES of a container act's request and commit, and nothing else. Pure
// byte work, no engine access, through the coop/items/save_record_wire grammar; what an act MEANS belongs to
// container_act_host and container_act_request.
//
// Request: `[u16 id][u8 family][u8 pad=0][u32 eid]`, then by family
//   1 (take)        `[u16 index][u64 hash]`   the record's address: the index it had, the hash of its wire form
//   2 (put record)  `[u16 n][n bytes]`        one record in the save_record_wire grammar
// Commit: `[u16 id][u8 committed][u8 pad=0][u32 eid]`, then iff the commit carries a record
//   `[u16 index][u16 n][n bytes]`             a put's done: where it landed and the record, as the host stored it
//
// HOSTILE-INPUT CONTRACT: the peer is not trusted. Every field is bounds-checked, a record's declared length is held
// to the ordinary prop ceiling or (for compact native ZIPs) the ZIP ceiling before decoding.
// Any byte after a family's tail is malformed. The assembler also bounds the whole blob.

#pragma once

#include "ue_wrap/actors/save_record.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace coop::props::container_act_wire {

// The container can add its own flag to bools[0]. A client leaves this room in the appropriate
// wire ceiling before asking, so the committed record also fits.
inline constexpr size_t kPutStoredSlack = 64;
// The most the fridge flag adds to a record's wire form: a new bools group (its u32 element count) and the flag's byte.
inline constexpr size_t kFridgeElementBytes = sizeof(uint32_t) + sizeof(uint8_t);
struct Request {
    uint16_t id = 0;
    uint8_t family = 0;
    uint32_t eid = 0;
    uint16_t index = 0;                       // Take
    uint64_t hash = 0;                        // Take
    ue_wrap::save_record::SaveRecord record{};  // PutRecord
};

struct Commit {
    uint16_t id = 0;
    uint8_t committed = 0;
    uint32_t eid = 0;
    bool hasRecord = false;                   // a PutRecord's done
    uint16_t index = 0;
    ue_wrap::save_record::SaveRecord record{};
};

enum class Parse : uint8_t { Ok, Malformed, UnknownFamily };

bool CanAskPut(const ue_wrap::save_record::SaveRecord& record);

// PackRequest and PackCommit return an empty vector for a record past its wire ceiling.
std::vector<uint8_t> PackRequest(const Request& r);

// Ok, Malformed (`why` names it), or UnknownFamily: the head parsed and the family is none of ours; `out.id`,
// `out.family` and `out.eid` are set so the host can answer it.
Parse ParseRequest(const std::vector<uint8_t>& b, Request& out, const char** why);

// PackCommit appends the record tail iff `c.hasRecord && c.committed == 1`.
std::vector<uint8_t> PackCommit(const Commit& c);
Parse ParseCommit(const std::vector<uint8_t>& b, Commit& out, const char** why);

}  // namespace coop::props::container_act_wire
