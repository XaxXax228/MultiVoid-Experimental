// coop/world/email_sync.cpp -- the email mirror: the shadow diff, the chunked append and the
// content-hash delete, the apply park and the join seed adapter. See coop/world/email_sync.h.

#include "coop/world/email_sync.h"
#include "coop/world/email_wire.h"

#include "coop/config/config.h"  // ReadEnv (drill mutate knob)
#include "coop/net/blob_chunks.h"
#include "coop/net/refusal_tally.h"
#include "coop/net/session.h"

#include "coop/comms/peer_action_feed.h"
#include "coop/player/players_registry.h"
#include "coop/session/join_seed.h"
#include "coop/session/net_pump.h"
#include "coop/session/world_load_episode.h"

#include "ue_wrap/world/email.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/core/log.h"

#include <array>
#include <atomic>
#include <memory>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace coop::email_sync {
namespace {

namespace UE = ue_wrap::email;
using Clock = std::chrono::steady_clock;
using coop::blob_chunks::Fnv64;

std::atomic<coop::net::Session*> g_session{nullptr};

constexpr auto kPollInterval = std::chrono::milliseconds(1000);
constexpr auto kAssemblyTTL  = std::chrono::seconds(20);
constexpr auto kTombstoneTTL = std::chrono::seconds(20);
// A single poll that adds more than this many rows is a save load (the history materialising
// at once), never gameplay, which trickles a mail or two per event. Such a batch is adopted as
// baseline and never broadcast: the joiner already has the history from the save transfer. The
// timing-independent catch-all behind stabilise-before-prime.
constexpr size_t kBulkAppendThreshold = 32;

// The shadow: one entry per email row, prefix-aligned with the array between polls (the game
// only appends at the tail; every other mutation flows through the poll diff or
// ApplyDeleteByHash, which keep alignment). The steady-state cost is one raw key read per row
// per second.
struct ShadowRow {
    UE::RowKey   key;       // per-process instance identity (raw bytes)
    uint64_t     hash = 0;  // cross-peer identity (serialized-blob FNV-1a 64)
    uint64_t     localHash = 0;  // the installed row can resolve a missing texture differently
    bool         outsideFormat = false;
    bool         sent = true;
    std::wstring topic;     // truncated subject -- so a delete can name the email in
                            // the peer-action feed ("<nick> deleted an email: X")
};
std::vector<ShadowRow> g_shadow;

// Truncate a topic for the shadow and the announce without splitting a surrogate pair: a
// dangling high surrogate would encode as invalid UTF-8 in the feed line.
std::wstring TruncTopic(const std::wstring& topic) {
    std::wstring t = topic.substr(0, 80);
    if (!t.empty() && t.back() >= 0xD800 && t.back() <= 0xDBFF) t.pop_back();
    return t;
}
uint32_t g_worldGeneration = 0;
bool g_primed = false;
// Stabilise before prime: the save's emails load asynchronously, so the array climbs over the
// first seconds, and priming at first sight would classify the rest as new local appends and
// broadcast them to a joiner that already has them, an echo flood with a multi-second
// game-thread freeze. So the prime waits until the count has held for two consecutive polls;
// the bulk-append re-baseline below is the catch-all if a mid-load pause defeats it.
int32_t g_primeLastCount = -1;
int     g_primeStable    = 0;
uint32_t g_nextSeq = 1;  // per-sender email id
Clock::time_point g_nextPoll{};

// Receiver assembly: (sender slot, blob seq) to blob, the shared transport.
coop::blob_chunks::Assembler g_assembler;

// Wire-applied rows awaiting shadow registration, keyed by the content hash, the stable
// cross-peer identity: the poll's append branch finds the freshly appended tail row by hash and
// marks it sent, so it never echoes. Not by the per-process row key: addEmail rebuilds the
// laptop list, which can re-touch the row's text between the apply-time read and the next poll
// and drift the key, and a wire row mis-flagged as local is re-broadcast.
struct AppliedMark {
    uint64_t hash;
    Clock::time_point at;
};
std::vector<AppliedMark> g_applied;

// Deletes not yet appliable (row not here, the delete beat the append, a transient
// misalignment), hash to arrival; retried each poll, swept by TTL.
std::map<uint64_t, Clock::time_point> g_tombstones;

// The receive-side apply park, for the rows that arrive while the lane cannot ask the game at all
// (unsettled, or no gamemode): FIFO once non-empty, drained each tick, anchored on the lane's own
// settle rather than a wall-clock TTL. "Not yet" is the lane's state and never a row's, so a settled
// lane tries each row once and it leaves, applied or refused. Reaching kParkCap raises the session's
// receive pause. signal_sync carries the same machinery, and the reason MTA has none.
struct ParkedRow {
    std::vector<uint8_t> blob;
    uint8_t senderSlot = 0;
};
std::deque<ParkedRow> g_applyPark;
constexpr size_t kParkCap = 256;
constexpr size_t kParkBytes = 16u * 1024u * 1024u;
size_t g_parkBytes = 0;
std::deque<uint64_t> g_clientDeletes;

coop::net::RefusalTally g_refusals{"email_sync"};

// Emails are host-authored: the host's receive edge refuses a client's append (client_authorship.h), so
// every row this lane receives arrives on a client, from the host. Logged only: bounds are for clients,
// never the host.
void NoteRefusal(uint8_t slot, const char* why) {
    g_refusals.Note(slot, why, Clock::now());
}

bool IsHostRole() {
    auto* s = g_session.load(std::memory_order_acquire);
    return s && s->role() == coop::net::Role::Host;
}
// The client lane is mute until its own world-ready announce; email deletes are the client's
// only send. The host is always ready.
bool CanSend() {
    return IsHostRole() || coop::net_pump::HasAnnouncedWorldReady();
}

using coop::email_wire::SerializeRow;

enum class SendResult { Sent, Retry, TooLarge };
using Delivery = email_wire::Delivery;
using Payload = std::shared_ptr<const Delivery>;
struct PendingDelivery {
    Payload mail;
    uint32_t transfer = 0;
    size_t next = 0;
    int copies = 1;
    uint64_t deleteHash = 0;
};
struct Mailbox {
    std::deque<PendingDelivery> rows;
    size_t queuedBytes = 0;
    Clock::time_point retryAt{};
    std::map<uint64_t, int> deferredSeeds;
    // A joining peer receives each current row from its save or seed, even when the host poll
    // has not yet observed that native row. Older peers still need the same live append.
    std::vector<UE::RowKey> covered;
};
std::array<Mailbox, net::kMaxPeers> g_outbox;
email_wire::Receiver g_parts;
int g_coverSlot = -1;
bool HasJoinSnapshot(int slot);
constexpr size_t kMaxMailBacklog = 2 * bounded_blob::kMaxExpandedBytes;

Payload Prepare(const UE::Row& row) {
    auto packet = std::make_shared<Delivery>();
    return packet->Prepare(SerializeRow(row)) ? packet : nullptr;
}

bool HasRoom(const Mailbox& box, const Payload& p) {
    return p && box.rows.size() < 4096 && p->bytes.size() <= kMaxMailBacklog - box.queuedBytes;
}

void QueueMail(Mailbox& box, const Payload& p, int copies) {
    box.queuedBytes += p->bytes.size();
    uint32_t transfer = g_nextSeq++;
    if (!transfer) transfer = g_nextSeq++;
    box.rows.push_back({p, transfer, 0, copies});
}

void FlushMail(net::Session* session) {
    const auto now = Clock::now();
    for (size_t slot = 1; slot < g_outbox.size(); ++slot) {
        auto& box = g_outbox[slot];
        if (box.rows.empty() || now < box.retryAt || !session->IsSlotWorldReady(static_cast<int>(slot))) continue;
        // Small rows pass without costly per-frame delays; large rows yield after one piece.
        for (int i = 0; i < 8 && !box.rows.empty(); ++i) {
            auto& item = box.rows.front();
            if (!item.mail) {
                const net::ContentHashPayload deletion{item.deleteHash};
                if (!session->SendReliableToSlot(static_cast<int>(slot), net::ReliableKind::EmailDelete, &deletion, sizeof(deletion))) {
                    box.retryAt = now + std::chrono::milliseconds(100);
                    break;
                }
                if (--item.copies == 0) box.rows.pop_front();
                continue;
            }
            const auto part = item.mail->Piece(item.transfer, item.next);
            if (!blob_chunks::SendBlobToSlot(session, static_cast<int>(slot), net::ReliableKind::EmailAppend, g_nextSeq++, part)) {
                box.retryAt = now + std::chrono::milliseconds(100);
                break;
            }
            const bool large = item.mail->Split();
            if (++item.next == item.mail->Count()) {
                item.next = 0;
                if (--item.copies == 0) {
                    box.queuedBytes -= item.mail->bytes.size();
                    box.rows.pop_front();
                }
            }
            if (large) break;
        }
    }
}

bool NeedsLive(int slot, const UE::RowKey& key) {
    const auto& covered = g_outbox[slot].covered;
    return !HasJoinSnapshot(slot) && std::find(covered.begin(), covered.end(), key) == covered.end();
}

SendResult SendRow(net::Session* s, const UE::Row& r, const UE::RowKey& key) {
    const auto payload = Prepare(r);
    if (!payload) return SendResult::TooLarge;
    for (int slot = 1; slot < static_cast<int>(g_outbox.size()); ++slot)
        if (s->IsSlotWorldReady(slot) && NeedsLive(slot, key) && !HasRoom(g_outbox[slot], payload))
            return SendResult::Retry;
    for (int slot = 1; slot < static_cast<int>(g_outbox.size()); ++slot) {
        if (!s->IsSlotWorldReady(slot)) continue;
        if (NeedsLive(slot, key)) QueueMail(g_outbox[slot], payload, 1);
        auto& covered = g_outbox[slot].covered;
        auto found = std::find(covered.begin(), covered.end(), key);
        if (found != covered.end()) covered.erase(found);
    }
    UE_LOGI("email_sync: row broadcast queued (%zu B, %zu piece(s), topic '%ls')",
            payload->bytes.size(), payload->Count(), r.topic.c_str());
    return SendResult::Sent;
}

// Delete the local row whose shadow hash matches, after verifying the shadow row still aligns
// with the array (a player delete in the same poll window shifts indexes; on a mismatch the
// next poll's diff resyncs and the tombstone retry lands it). True means applied, with the
// shadow updated inline.
bool SameWorld();
bool ApplyDeleteByHash(uint64_t hash, std::wstring* outTopic = nullptr) {
    if (!g_primed || !SameWorld()) return false;
    if (hash == 0) return false;  // 0 marks hash-unknown shadow rows (unreadable at scan)
    for (size_t i = 0; i < g_shadow.size(); ++i) {
        if (g_shadow[i].hash != hash) continue;
        UE::RowKey live;
        if (!UE::ReadRowKey(static_cast<int32_t>(i), live) || !(live == g_shadow[i].key))
            return false;  // misaligned this instant; retry after the next diff
        if (outTopic) *outTopic = g_shadow[i].topic;  // subject for the feed (before delete)
        if (!UE::DelEmail(static_cast<int32_t>(i))) return false;
        g_shadow.erase(g_shadow.begin() + static_cast<ptrdiff_t>(i));
        UE_LOGI("email_sync: applied remote delete (row %zu, hash %016llx)",
                i, static_cast<unsigned long long>(hash));
        return true;
    }
    return false;
}

// The apply core, shared by the completion path and the park. Terminal: a tombstone won, the blob is
// malformed, or the game was asked and the row could not be added -- each final, since the same row
// would meet the same answer again. NotNow: the game cannot be asked yet, which the caller parks.
enum class ApplyVerdict { Applied, Terminal, NotNow };

uint64_t LocalRowHash(int32_t index) {
    UE::Row row;
    if (!UE::ReadRow(index, row)) return 0;
    const auto bytes = SerializeRow(row);
    return bytes.empty() ? 0 : Fnv64(bytes);
}
void PollRows(coop::net::Session* s, Clock::time_point now);
bool CheckWorld();
bool ShadowAligned(int32_t count) {
    if (count < 0 || static_cast<size_t>(count) != g_shadow.size()) return false;
    for (int32_t i = 0; i < count; ++i) {
        UE::RowKey key{};
        if (!UE::ReadRowKey(i, key) || !(key == g_shadow[i].key)) return false;
    }
    return true;
}
bool SameWorld() { return ue_wrap::world_identity::Generation() == g_worldGeneration && !coop::world_load_episode::InEpisode(); }


ApplyVerdict ApplyRowBlob(const std::vector<uint8_t>& blob, uint8_t senderSlot) {
    const auto& raw = blob;
    const uint64_t hash = Fnv64(raw.data(), raw.size());
    auto t = g_tombstones.find(hash);
    if (t != g_tombstones.end()) {
        // The delete outran its own row's chunked append: honour it.
        g_tombstones.erase(t);
        UE_LOGI("email_sync: append from slot %u dropped -- tombstoned delete won the race",
                static_cast<unsigned>(senderSlot));
        return ApplyVerdict::Terminal;
    }
    UE::Row row;
    if (!coop::email_wire::DeserializeRow(raw, row)) {
        NoteRefusal(senderSlot, "the email blob is malformed");
        return ApplyVerdict::Terminal;
    }
    if (!UE::EnsureResolved() || !SameWorld()) return ApplyVerdict::NotNow;
    const int32_t before = UE::EmailCount();
    if (before < 0) return ApplyVerdict::NotNow;
    // Register preceding local changes before adopting this native append at its exact index.
    if (!ShadowAligned(before)) {
        auto* session = g_session.load(std::memory_order_acquire);
        if (!session) return ApplyVerdict::NotNow;
        PollRows(session, Clock::now());
        if (!g_primed || !ShadowAligned(before)) return ApplyVerdict::NotNow;
    }
    const ue_wrap::RowApply r = UE::AddEmail(row);
    if (r.result == ue_wrap::RowApplyResult::NotNow) return ApplyVerdict::NotNow;
    if (r.result == ue_wrap::RowApplyResult::Refused) {
        NoteRefusal(senderSlot, r.why);
        return ApplyVerdict::Terminal;
    }
    // Register the exact committed tail before the guest can press Delete. Capture its installed
    // identity as well, since loading an unavailable picture can change the local content hash.
    UE::RowKey key{};
    if (UE::EmailCount() == before + 1 && UE::ReadRowKey(before, key)) {
        ShadowRow installed;
        installed.key = key;
        installed.hash = hash;
        installed.localHash = row.pfpLeaf.empty() ? hash : LocalRowHash(before);
        installed.topic = TruncTopic(row.topic);
        g_shadow.push_back(std::move(installed));
    } else {
        g_applied.push_back({hash, Clock::now()});
    }
    UE_LOGI("email_sync: applied email from slot %u (topic '%ls')",
            static_cast<unsigned>(senderSlot), row.topic.c_str());
    return ApplyVerdict::Applied;
}

// The session's receive pause for this lane: raised at the flood bound, lowered once the park is half
// drained. The session holds the state (coop/net/apply_pause.h) and resets it when it starts, so no
// copy here can outlive the session that raised it.
void UpdateParkPause() {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s) return;
    constexpr auto kKind = coop::net::ReliableKind::EmailAppend;
    const size_t depth = g_applyPark.size();
    if (depth >= kParkCap || g_parkBytes >= kParkBytes) {
        if (s->SetApplyPause(kKind, true))
            UE_LOGW("email_sync: apply park BACKPRESSURE ON (depth %zu)", depth);
    } else if (depth < kParkCap / 2 && g_parkBytes < kParkBytes / 2 && s->ApplyPausedBy(kKind)) {  // a load, not a write, each tick
        if (s->SetApplyPause(kKind, false))
            UE_LOGW("email_sync: apply park drained (depth %zu)", depth);
    }
}

void ParkRow(const std::vector<uint8_t>& blob, uint8_t senderSlot) {
    g_parkBytes += blob.size();
    g_applyPark.push_back({blob, senderSlot});
    UpdateParkPause();
}

void CompleteAssembly(const std::vector<uint8_t>& blob, uint8_t senderSlot) {
    // FIFO once non-empty: while rows are parked a newly completed blob applies behind them, never
    // ahead. An unsettled lane (not primed: a join load, a world travel, the array still filling)
    // parks every arrival too, so the park is the one ordering point for the whole unsettled
    // window.
    if (!g_applyPark.empty() || !g_primed || !SameWorld()) { ParkRow(blob, senderSlot); return; }
    if (ApplyRowBlob(blob, senderSlot) == ApplyVerdict::NotNow)
        ParkRow(blob, senderSlot);
}

void DrainApplyPark() {
    // The drain anchor is the lane's own settle predicate (primed encodes count stability), not
    // bare engine resolve: after a mid-session world travel the array resolves while still filling
    // asynchronously, and applying into that window loses rows. While unprimed the park only
    // absorbs. Settled, each row is tried once and leaves; the first that meets NotNow keeps its
    // place and is tried again next tick (NotNow is decided before any call into the game).
    if (!g_primed) return;
    while (!g_applyPark.empty()) {
        const ParkedRow& front = g_applyPark.front();
        if (ApplyRowBlob(front.blob, front.senderSlot) == ApplyVerdict::NotNow) break;
        g_parkBytes -= front.blob.size();
        g_applyPark.pop_front();
    }
    UpdateParkPause();
}

// The ready-edge join seed: the shared helper and this lane's adapter.

bool SeedHashArray(std::map<uint64_t, int32_t>& out) {
    if (!UE::EnsureResolved()) return false;
    const int32_t n = UE::EmailCount();
    if (n < 0) return false;
    std::vector<UE::RowKey> covered;
    for (int32_t i = 0; i < n; ++i) {
        UE::Row r;
        if (!UE::ReadRow(i, r)) return false;  // unreadable => fail the WHOLE capture
        const std::vector<uint8_t> blob = SerializeRow(r);
        if (blob.empty()) continue;  // every serializable row fits in one envelope or bounded pieces
        ++out[Fnv64(blob.data(), blob.size())];
        if (g_coverSlot > 0) {
            UE::RowKey key{};
            if (!UE::ReadRowKey(i, key)) return false;
            if (static_cast<size_t>(i) < g_shadow.size() && g_shadow[i].sent && g_shadow[i].key == key) continue;
            const bool published = std::any_of(g_shadow.begin(), g_shadow.end(), [&](const ShadowRow& entry) {
                return entry.sent && entry.key == key;
            });
            if (!published) covered.push_back(key);
        }
    }
    if (g_coverSlot > 0) g_outbox[g_coverSlot].covered = std::move(covered);
    return true;
}

bool QueueSeed(Mailbox& box, uint64_t hash, int count) {
    if (!UE::EnsureResolved()) return false;
    const int32_t n = UE::EmailCount();
    if (n < 0) return false;
    for (int32_t i = 0; i < n; ++i) {
        UE::Row row;
        if (!UE::ReadRow(i, row)) return false;
        auto raw = SerializeRow(row);
        if (raw.empty() || Fnv64(raw) != hash) continue;
        auto payload = std::make_shared<Delivery>();
        if (!payload->Prepare(std::move(raw)) || !HasRoom(box, payload)) return false;
        QueueMail(box, payload, count);
        return true;
    }
    return true;  // the source row was deleted before pressure eased
}

int SeedSendAppendToSlot(net::Session*, int slot, uint64_t hash, int count) {
    if (slot < 1 || slot >= static_cast<int>(g_outbox.size()) || count <= 0) return 0;
    auto& box = g_outbox[slot];
    if (!QueueSeed(box, hash, count)) box.deferredSeeds[hash] += count;
    return count;  // this lane owns the deferred delivery across transport refusal
}

int SeedSendDeleteToSlot(net::Session*, int slot, uint64_t hash, int count) {
    if (slot < 1 || slot >= static_cast<int>(g_outbox.size()) || count <= 0) return 0;
    auto& box = g_outbox[slot];
    const int requested = count;
    auto pending = box.deferredSeeds.find(hash);
    if (pending != box.deferredSeeds.end()) {
        // This peer never received those occurrences. Cancel matching undelivered adds before
        // emitting a delete, so a tombstone cannot swallow a later identical real message.
        const int cancelled = std::min(pending->second, count);
        count -= cancelled;
        pending->second -= cancelled;
        if (!pending->second) box.deferredSeeds.erase(pending);
    }
    if (count) box.rows.push_back({nullptr, 0, 0, count, hash});
    return requested;
}

constexpr coop::join_seed::LaneAdapter kSeedAdapter{
    "email_sync", &SeedHashArray, &SeedSendAppendToSlot, &SeedSendDeleteToSlot};
coop::join_seed::Seeder g_seeder{kSeedAdapter};
bool HasJoinSnapshot(int slot) { return g_seeder.Captured(slot); }

}  // namespace

void CaptureJoinSnapshot(int peerSlot) {
    if (!IsHostRole() || !CheckWorld()) return;
    // The drill's mutate control: with the capture disabled the in-window drill email must not
    // arrive, proving the seed, not a leftover retry, is the delivery mechanism. Env-gated, drill
    // only.
    if (coop::config::ReadEnv("VOTVCOOP_SEED_DISABLE") == "1") {
        UE_LOGW("%s: capture DISABLED by drill knob VOTVCOOP_SEED_DISABLE", "email_sync");
        return;
    }
    g_seeder.Capture(peerSlot);
}

void CancelJoinSnapshot(int peerSlot) { g_seeder.Cancel(peerSlot); }

bool Settled() { return g_primed; }

void QueueConnectBroadcastForSlot(int peerSlot) {
    if (!IsHostRole() || !CheckWorld()) return;
    if (peerSlot <= 0 || peerSlot >= static_cast<int>(g_outbox.size())) return;
    g_coverSlot = peerSlot;
    g_seeder.SeedForSlot(g_session.load(std::memory_order_acquire), peerSlot);
    g_coverSlot = -1;
}

void OnDisconnectSlot(int peerSlot) {
    // Slot teardown is a row transition: the leaver's half assemblies and seed bracket must not
    // survive into a recycled occupant.
    if (peerSlot >= 0 && peerSlot < 256) g_assembler.ClearSlot(static_cast<uint8_t>(peerSlot));
    g_seeder.Cancel(peerSlot);
    if (peerSlot >= 0 && peerSlot < static_cast<int>(g_outbox.size())) g_outbox[peerSlot] = {};
}

void Install(coop::net::Session* session) {
    g_session.store(session, std::memory_order_release);
}

namespace {
void PollRows(coop::net::Session* s, Clock::time_point now) {

    // The join-episode boundary: while this client is inside its own join world load, the email
    // array is torn down and re-materialised by the load, not by any player verb, so the shadow
    // must never prime against or diff across that window. Otherwise a mid-load prime latches onto
    // rows the load then replaces, a small save's default rows read as removed under the bulk
    // gate, and the client broadcasts deletes the host then applies to its own content-identical
    // rows. Placed before the TTL sweeps, so a host delete arriving mid-load parks unswept and
    // lands after the post-load re-prime. Only a client arms the episode.
    if (coop::world_load_episode::InEpisode()) {
        if (g_primed) {
            g_primed = false;
            g_shadow.clear();
            g_applied.clear();
        }
        g_primeLastCount = -1;  // re-stabilize on the settled post-load array
        g_primeStable = 0;
        return;
    }

    // The stale-state sweeps, 1 Hz over handfuls; sweeping only on arrival would leave a quiet
    // session holding dead entries.
    g_assembler.Sweep(now, kAssemblyTTL);
    // A non-empty apply park is a live cross-dependency: a parked append's tombstone must not
    // expire before the park drains, since the TTL is a leak guard only. Expiry resumes once the
    // park is empty.
    if (g_applyPark.empty())
    for (auto it = g_tombstones.begin(); it != g_tombstones.end();) {
        if (now - it->second > kTombstoneTTL) {
            UE_LOGW("email_sync: delete for hash %016llx expired unmatched",
                    static_cast<unsigned long long>(it->first));
            it = g_tombstones.erase(it);
        } else ++it;
    }
    for (auto it = g_applied.begin(); it != g_applied.end();) {
        if (now - it->at > kAssemblyTTL) it = g_applied.erase(it);
        else ++it;
    }

    const int32_t n = UE::EmailCount();
    if (n < 0) {
        // World down (a level transition) or the array unresolved: the next world's rows are fresh
        // allocations with fresh keys, never diffed across that boundary. Drop and re-prime
        // silently at world-up; the tombstones go too, since a prior world's tombstone must never
        // eat a new world's append.
        if (g_primed) {
            g_primed = false;
            g_shadow.clear();
            g_applied.clear();
            g_tombstones.clear();
        }
        g_primeLastCount = -1;  // re-stabilize before the next world's prime
        g_primeStable = 0;
        return;
    }

    if (!g_primed) {
        // First sight of the array this world: the rows are the save's history (a joiner got them
        // from the save transfer, the host's are its own), shadowed without broadcasting. The array
        // loads asynchronously, so the prime waits until the count has held for two consecutive
        // polls; rows loading after the prime would read as new local appends and be
        // mass-broadcast.
        if (n != g_primeLastCount) {
            g_primeLastCount = n;
            g_primeStable = 0;
            return;  // count still moving -- the save is still loading
        }
        if (++g_primeStable < 2) return;  // need one more identical poll (~1s) to confirm settled

        g_shadow.clear();
        g_shadow.reserve(static_cast<size_t>(n));
        for (int32_t i = 0; i < n; ++i) {
            ShadowRow srow;
            UE::ReadRowKey(i, srow.key);
            UE::Row r;
            if (UE::ReadRow(i, r)) {
                const std::vector<uint8_t> blob = SerializeRow(r);
                if (!blob.empty()) srow.localHash = srow.hash = Fnv64(blob.data(), blob.size());
                srow.topic = TruncTopic(r.topic);
            }
            g_shadow.push_back(srow);
        }
        g_primed = true;
        UE_LOGI("email_sync: shadow primed at %d existing email(s) (settled)", n);
    } else {
        // The positional diff under the append-at-tail invariant: surviving rows keep their
        // relative order, anything in the shadow that no longer matches the array prefix was
        // deleted, and the tail past the matched prefix is new.
        std::vector<UE::RowKey> cur(static_cast<size_t>(n));
        bool readable = true;
        for (int32_t i = 0; i < n; ++i) {
            if (!UE::ReadRowKey(i, cur[static_cast<size_t>(i)])) {
                readable = false;
                break;
            }
        }
        if (!readable) return;  // transient; retry next poll

        std::vector<ShadowRow> next;
        next.reserve(static_cast<size_t>(n));
        std::vector<uint64_t> removed;
        // The local slot for the deleted-an-email feed line; the removed loop is the local-delete
        // branch (a remote delete erased the shadow synchronously in ApplyDeleteByHash). The raw
        // peer id: the announce resolves the local slot to the local nickname itself.
        const uint8_t localSlot = coop::players::Registry::Get().LocalPeerId();
        size_t j = 0;
        std::vector<std::wstring> removedTopics;  // announces deferred past the bulk gate below
        for (ShadowRow& srow : g_shadow) {
            if (j < cur.size() && (srow.key == cur[j] ||
                (srow.localHash && srow.localHash == LocalRowHash(static_cast<int32_t>(j))))) {
                srow.key = cur[j];
                // Moved, not copied: the topic copied per surviving row per poll was thousands of
                // allocations a second on a big save, and the shadow is replaced wholesale below.
                next.push_back(std::move(srow));
                ++j;
            } else if (srow.hash != 0) {
                // Hash 0 means unreadable at shadow time; the sentinel is not a wire key.
                removed.push_back(srow.hash);
                removedTopics.push_back(std::move(srow.topic));
            }
        }
        // The bulk-removed gate, symmetric with the append threshold: the game's only remover from
        // the email array is the laptop's delete, a player action, so a bulk batch of removals in
        // one poll cannot be gameplay; it is a shadow desync (a world swap, an array reset).
        // Re-baselined silently, with no announce and no delete broadcast, each of which would
        // misattribute and mass-delete the peers' inboxes.
        if (removed.size() > kBulkAppendThreshold) {
            UE_LOGW("email_sync: %zu rows removed in one poll -- shadow desync "
                    "re-baseline (adopted, NOT announced/broadcast)", removed.size());
            removed.clear();
            removedTopics.clear();
        }
        // Each user delete goes to the shared feed, so the other peers learn who deleted what; only
        // in a session.
        if (s->connected())
            for (const std::wstring& topic : removedTopics)
                coop::peer_action_feed::Announce(localSlot, coop::peer_action_feed::Action::DeletedEmail,
                                                 topic);
        // A bulk batch of new rows in one poll is a save load, adopted as baseline and never
        // broadcast. It catches a prime that ran before the real save loaded (the count sat stable
        // at a menu or partial value), which the stabilise guard alone can miss.
        const bool bulkLoad = (cur.size() - j) > kBulkAppendThreshold;
        if (bulkLoad)
            UE_LOGW("email_sync: %zu new rows in one poll -- save-load re-baseline "
                    "(adopted as sent, NOT broadcast)", cur.size() - j);
        for (; j < cur.size(); ++j) {
            ShadowRow srow;
            srow.key = cur[j];
            // The row's stable content hash first, the identity a wire-applied row is correlated
            // on.
            UE::Row r;
            uint64_t rowHash = 0;
            bool rowReadable = UE::ReadRow(static_cast<int32_t>(j), r);
            if (rowReadable) {
                const std::vector<uint8_t> blob = SerializeRow(r);
                rowReadable = !blob.empty();
                if (rowReadable) rowHash = Fnv64(blob.data(), blob.size());
                srow.topic = TruncTopic(r.topic);
            }
            srow.localHash = srow.hash = rowHash;
            bool wireApplied = false;
            if (rowReadable && !bulkLoad) {
                for (auto it = g_applied.begin(); it != g_applied.end(); ++it) {
                    if (it->hash == rowHash) {  // applied from the wire -> never echo back
                        srow.sent = true;
                        g_applied.erase(it);
                        wireApplied = true;
                        break;
                    }
                }
            }
            if (!wireApplied) {
                if (bulkLoad) {
                    srow.sent = true;   // save-load batch: adopt as baseline, never broadcast
                } else if (rowReadable) {
                    srow.sent = false;  // genuine local append: broadcast below
                } else {
                    srow.sent = true;   // unreadable: skip past it (never broadcast garbage)
                    UE_LOGW("email_sync: unreadable new row %zu -- skipped", j);
                }
            }
            next.push_back(srow);
        }
        g_shadow = std::move(next);

        if (!removed.empty() && s->connected() && CanSend()) {
            for (uint64_t h : removed) {
                if (s->role() == net::Role::Host) {
                    for (int slot = 1; slot < static_cast<int>(g_outbox.size()); ++slot)
                        if (s->IsSlotWorldReady(slot)) SeedSendDeleteToSlot(s, slot, h, 1);
                } else g_clientDeletes.push_back(h);
                UE_LOGI("email_sync: delete broadcast (hash %016llx)",
                        static_cast<unsigned long long>(h));
            }
        }
        // Disconnected deletes stay local: a later joiner converges through the save transfer, and
        // there is no peer to inform now.
    }

    // Retry the parked deletes against the freshly synced shadow.
    for (auto it = g_tombstones.begin(); it != g_tombstones.end();) {
        if (ApplyDeleteByHash(it->first)) it = g_tombstones.erase(it);
        else ++it;
    }

    // Broadcast pending appends in array order, host only: email is host-owned world state, since
    // every addEmail site is world, story or system authored, so a client is not an email
    // authority. Gating the send on the role closes the shared-inbox pollution vector (a client's
    // diverged simulation authoring a false email into a permanent host row) and the startup
    // transient before a client-side source kill latches. The client keeps all apply and
    // echo-proof bookkeeping, since the shadow and the diff are load-bearing for the mirror; only
    // the send is gated, and its locally authored rows stay pending. Delete stays symmetric: a
    // client's user delete must propagate. Host rows stay pending while disconnected; dropping
    // them would skip rows produced before the first connect.
    if (s->connected() && s->role() == coop::net::Role::Host) {
        for (size_t i = 0; i < g_shadow.size(); ++i) {
            ShadowRow& srow = g_shadow[i];
            if (srow.sent || srow.outsideFormat) continue;
            // No world-ready receiver is vacuous success: every absent peer gets this row through
            // the save and the seed, and retrying across a future ready edge delivered a row the
            // joiner had already loaded from its save. Asked before the send, so a broadcast
            // nobody could receive is not sent; a peer lost between this check and the send is
            // still refused once (a net-thread disconnect), and the next poll counts the row as
            // sent.
            if (!s->AnyWorldReadyPeer()) { srow.sent = true; continue; }
            UE::Row r;
            if (!UE::ReadRow(static_cast<int32_t>(i), r)) {
                srow.sent = true;  // unreadable: skip past it (prime parity)
                continue;
            }
            const auto status = SendRow(s, r, srow.key);
            if (status == SendResult::Retry) break;
            srow.sent = status == SendResult::Sent;
            if (status == SendResult::TooLarge) {
                srow.outsideFormat = true;
                UE_LOGW("email_sync: row kept local outside the expanded format bound (topic %zu, body %zu)",
                        r.topic.size(), r.text.size());
            }

        }
    }
}

}  // namespace

namespace {
bool CheckWorld() {
    const uint32_t generation = ue_wrap::world_identity::Generation();
    if (generation != g_worldGeneration || coop::world_load_episode::InEpisode()) {
        g_primed = false;
        g_shadow.clear();
        g_applied.clear();
        if (generation != g_worldGeneration) {
            g_tombstones.clear();
            g_outbox = {};
            g_parts = {};
            g_clientDeletes.clear();
            if (g_worldGeneration != 0) {
                g_applyPark.clear();
                g_parkBytes = 0;
                UpdateParkPause();
                g_assembler.Clear();
                g_seeder.Reset();
            }
        }
        g_primeLastCount = -1;
        g_primeStable = 0;
        g_worldGeneration = generation;
    }
    return !coop::world_load_episode::InEpisode();
}
}  // namespace

void Tick() {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->running() || !CheckWorld() || !UE::EnsureResolved()) return;
    DrainApplyPark();
    if (s->role() == net::Role::Client && s->connected() && CanSend()) {
        for (int i = 0; i < 16 && !g_clientDeletes.empty(); ++i) {
            const net::ContentHashPayload p{g_clientDeletes.front()};
            if (!s->SendReliable(net::ReliableKind::EmailDelete, &p, sizeof(p))) break;
            g_clientDeletes.pop_front();
        }
    }
    if (s->role() == net::Role::Host) FlushMail(s);
    const auto now = Clock::now();
    g_refusals.Flush(now);
    if (now < g_nextPoll) return;
    g_nextPoll = now + kPollInterval;
    PollRows(s, now);
    if (s->role() == net::Role::Host) {
        for (auto& box : g_outbox) {
            if (g_primed) std::erase_if(box.covered, [&](const UE::RowKey& key) {
                return std::none_of(g_shadow.begin(), g_shadow.end(), [&](const ShadowRow& row) {
                    return !row.sent && row.key == key;
                });
            });
            if (box.deferredSeeds.empty() || box.queuedBytes >= kMaxMailBacklog / 2) continue;
            const auto it = box.deferredSeeds.begin();
            if (QueueSeed(box, it->first, it->second)) box.deferredSeeds.erase(it);
        }
    }
}

void OnReliable(const coop::net::BlobChunkPayload& p, uint8_t senderSlot) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s) return;
    if (s->role() != net::Role::Client || senderSlot != 0) return;
    CheckWorld();
    std::vector<uint8_t> blob;
    if (!g_assembler.OnChunk(p, senderSlot, blob)) return;
    const auto result = g_parts.Accept(blob);
    if (result == email_wire::PieceResult::Complete) CompleteAssembly(blob, senderSlot);
    else if (result == email_wire::PieceResult::Invalid) NoteRefusal(senderSlot, "invalid mail stream");
}

void OnDelete(const coop::net::ContentHashPayload& p, uint8_t senderSlot) {
    if (senderSlot >= coop::net::kMaxPeers) return;
    CheckWorld();
    std::wstring topic;
    if (ApplyDeleteByHash(p.contentHash, &topic)) {
        // A remote peer deleted this shared email: surface who, to the local feed.
        coop::peer_action_feed::Announce(senderSlot, coop::peer_action_feed::Action::DeletedEmail, topic);
    } else {
        // Deferred (row not present yet, a transient misalignment): the tombstone retry in Tick
        // applies it later without an announce, since the sender slot is not carried on the retry
        // path.
        g_tombstones[p.contentHash] = Clock::now();
    }
}

void OnDisconnect() {
    g_assembler.Clear();
    g_clientDeletes.clear();
    g_parkBytes = 0;
    g_outbox = {};
    g_parts = {};
    g_tombstones.clear();
    g_applied.clear();
    g_shadow.clear();
    g_worldGeneration = 0;
    g_primed = false;  // re-prime on the next session (save state may differ)
    g_primeLastCount = -1;  // re-stabilize before the next session's prime
    g_primeStable = 0;
    g_nextSeq = 1;
    g_nextPoll = {};   // no residual throttle into the next session
    // The park and the seed brackets are session-scoped.
    g_applyPark.clear();
    UpdateParkPause();
    g_refusals.Clear();
    g_seeder.Reset();
}

}  // namespace coop::email_sync
