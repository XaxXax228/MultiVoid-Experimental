// coop/interactables/floppy_slot_sync.cpp -- see coop/interactables/floppy_slot_sync.h.

#include "coop/interactables/floppy_slot_sync.h"
#include "coop/interactables/floppy_slot_actions.h"

#include "coop/interactables/laptop_buffer_sync.h"  // the quad's shadow primes after a laptop apply
#include "coop/net/blob_chunks.h"
#include "coop/interactables/laptop_media_wire.h"
#include "coop/net/session.h"
#include "coop/props/disc_record_ceiling.h"
#include "coop/text/utf8_codec.h"

#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/actors/floppy_disc.h"
#include "ue_wrap/devices/floppy_slot.h"
#include "ue_wrap/devices/laptop.h"
#include "ue_wrap/devices/serverbox.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <array>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace coop::floppy_slot_sync {
namespace {

namespace FS = ue_wrap::floppy_slot;
namespace SB = ue_wrap::serverbox;
namespace R  = ue_wrap::reflection;
namespace GT = ue_wrap::game_thread;

std::atomic<coop::net::Session*> g_session{nullptr};

constexpr uint64_t kSweepMs = 1000;   // the server lane's own cadence

// The identity is the device's index in its kind's own list, and the list is the gamemode's
// servers[]: the level places the boxes, so both peers build the same order. The cap is
// serverbox_sync's, for the same reason -- one lane must not address a box the other cannot.
constexpr size_t kMaxDevices = 64;

// A full laptop ZIP includes both the native eject JSON and the editable report rows.
// The single laptop entry may use the bounded compressed envelope. Server boxes use raw entries.

// A client's claim is unbounded input. The window is generous next to the 1 Hz poll that
// produces one, so a peer playing normally never reaches it.
constexpr uint64_t kRateWindowMs = 2000;
constexpr int      kMaxClaimsPerWindow = 12;

uint64_t NowMs() { return static_cast<uint64_t>(::GetTickCount64()); }

// ---- wire ----
// head [u8 op][u8 deviceKind]; op 0=claim{[u8 index][slot]}, 1=canonical{[u32 generation][u16 n]{[u8 index][slot]}}
// The generation counts the host's changes of the laptop's occupancy (a separate revision for each box): the laptop's file quad carries
// it too, so the two lanes agree which disc an edit belongs to.
// slot [i32 type][i32 rw][u8 zip][u32 nametypeLen][utf8][u32 jsonLen][utf8][u16 rows]{[u32 len][utf8]}
// nametype is empty for every class but the laptop's, and it is on the wire because the format
// claims to leave room for that device: a member the digest raises an edge on and the wire drops
// is a field the receiver would blank on every change.

constexpr uint8_t kOpClaim     = 0;
constexpr uint8_t kOpCanonical = 1;

using laptop_media_wire::PutU16;
using laptop_media_wire::PutU32;
using laptop_media_wire::Reader;
using laptop_media_wire::Slot;
using laptop_media_wire::ReadEntry;
using laptop_media_wire::PackOne;

// ---- devices ----

// The live device list for a kind: the gamemode's server boxes, or the one laptop.
constexpr FS::DeviceKind kKinds[] = {FS::DeviceKind::ServerBox, FS::DeviceKind::Laptop};

size_t ReadDevices(FS::DeviceKind kind, std::vector<void*>& out) {
    out.clear();
    if (kind == FS::DeviceKind::Laptop) {
        void* laptop = ue_wrap::laptop::EnsureResolved() ? ue_wrap::laptop::Instance() : nullptr;
        if (laptop) out.push_back(laptop);
        return out.size();
    }
    SB::ReadServers(out);
    if (out.size() > kMaxDevices) out.resize(kMaxDevices);
    return out.size();
}

// The laptop's file rows and read-writes are the quad's (coop/interactables/laptop_buffer_sync) between two changes of
// its occupancy, so its digest is the occupancy alone and a file edit raises no claim here.
FS::DigestScope ScopeOf(FS::DeviceKind kind) {
    return kind == FS::DeviceKind::Laptop ? FS::DigestScope::Occupancy : FS::DigestScope::Whole;
}

bool ReadSlotOf(FS::DeviceKind kind, void* device, Slot& out) {
    return FS::ReadScalars(kind, device, out.st) && FS::ReadContent(kind, device, out.c);
}

// ---- state ----

// Per (kind, index): the digest of the slot as this peer last published or applied it. The poll
// compares against it, so a wire apply can never be read back as a local edit.
std::map<uint32_t, uint64_t> g_shadow;
std::set<uint32_t> g_retry;          // sends the transport refused
std::set<uint32_t> g_unsendable;     // slots this peer cannot put on the wire at all
std::set<uint32_t> g_refusedOversize;  // slots whose over-ceiling claim was already logged, one line each

// CLIENT: until the host's canonical has landed, this peer's slots are its own save's, not the
// session's. Its boxes come up at class defaults, the save's loadData fills them a tick or two
// later, and a sweep that read THAT as a local edge would claim the joiner's stale world over the
// host's live one -- publishing, as canonical, the disappearance of a disc the host inserted after
// its last save. Prime and stay mute until the host has spoken -- per kind, because each kind's
// connect set is its own blob and a refused one is retried alone: the boxes' set landing first says
// nothing about the laptop.
bool g_haveCanonical[FS::kDeviceKindCount] = {};

// CLIENT: a claim the host drops -- for its rate, its size, a bad index or a malformed body --
// gets no answer of any kind, and this peer primed its shadow when the claim was SENT. Without
// this the divergence is permanent. Re-claim on a deadline, a bounded number of times.
struct Awaiting { uint64_t deadline = 0; int tries = 0; };
std::map<uint32_t, Awaiting> g_awaiting;
constexpr uint64_t kAnswerMs = 4000;
constexpr int      kMaxClaimTries = 3;

// HOST: a joiner whose connect set the transport refused has a permanently stale world -- the 1 Hz
// sweep covers edges, not a set nobody asked for. Re-send it.
std::map<int, int> g_connectRetry;   // peer slot -> tries left

// Host and mirrors hold one occupancy revision per address. The laptop quad uses the same revision.
struct Revision {
    uint32_t number = 0;
    uint64_t digest = 0;
    bool known = false;
};
std::array<Revision, kMaxDevices> g_serverRevisions{};
Revision g_laptopRevision;

Revision& RevisionOf(FS::DeviceKind kind, size_t index) {
    return kind == FS::DeviceKind::Laptop ? g_laptopRevision : g_serverRevisions[index];
}

void NoteOccupancy(FS::DeviceKind kind, size_t index, void* device) {
    auto& revision = RevisionOf(kind, index);
    uint64_t current = 0;
    if (!FS::ReadDigest(kind, device, current, FS::DigestScope::Occupancy)) return;
    if (revision.known && revision.digest != current) ++revision.number;
    revision.known = true;
    revision.digest = current;
}
constexpr int kMaxConnectTries = 5;
uint64_t g_nextSweep = 0;
coop::blob_chunks::Assembler g_asm;
uint32_t g_nextSeq = 1;

struct Rate { uint64_t windowStart = 0; int count = 0; bool warned = false; };
std::map<uint8_t, Rate> g_rate;      // per sender slot

uint32_t ShadowKey(FS::DeviceKind kind, size_t index) {
    return (static_cast<uint32_t>(kind) << 16) | static_cast<uint32_t>(index);
}

bool IsHost() {
    auto* s = g_session.load(std::memory_order_acquire);
    return s && s->role() == coop::net::Role::Host;
}

bool AnyClientReady(coop::net::Session* s) {
    for (int slot = 1; slot < static_cast<int>(coop::net::kMaxPeers); ++slot)
        if (s->IsSlotWorldReady(slot)) return true;
    return false;
}

void PrimeShadow(FS::DeviceKind kind, size_t index, void* device) {
    uint64_t d = 0;
    if (FS::ReadDigest(kind, device, d, ScopeOf(kind))) g_shadow[ShadowKey(kind, index)] = d;
}

// A slot this peer cannot put on the wire -- past the size ceiling, or with rows the reader will
// not read. Prime the shadow so the sweep stops, drop the retry, and warn ONCE for this device.
// Leaving the shadow stale instead is a permanent 1 Hz re-read of the very field that is too big
// to read, with a log line every second; the slot is retried when it next changes, which is the
// only event that could make it sendable.
void ParkUnsendable(FS::DeviceKind kind, size_t index, void* device, const char* why,
                    size_t bytes) {
    const uint32_t key = ShadowKey(kind, index);
    if (g_unsendable.insert(key).second)
        UE_LOGW("floppy_slot_sync: device %zu's slot cannot travel (%s, %zu B) -- this peer keeps "
                "its own copy and the divergence is real; retried when the slot next changes",
                index, why, bytes);
    PrimeShadow(kind, index, device);
    g_retry.erase(key);
}

// Pack a set of devices into canonical blobs, split at the slot cap so one huge slot cannot take
// the whole set down with it. Returns the blobs to send, in order.
std::vector<std::vector<uint8_t>> PackCanonicalSet(
    FS::DeviceKind kind, const std::vector<std::pair<uint8_t, Slot>>& entries,
    std::vector<uint8_t>* droppedOut = nullptr) {
    std::vector<std::vector<uint8_t>> blobs;
    size_t i = 0;
    while (i < entries.size()) {
        std::vector<uint8_t> body;
        uint16_t count = 0;
        const uint32_t revision = RevisionOf(kind, entries[i].first).number;
        while (i < entries.size() && RevisionOf(kind, entries[i].first).number == revision) {
            std::vector<uint8_t> one;
            if (!PackOne(entries[i].first, entries[i].second, one)) {
                if (droppedOut) droppedOut->push_back(entries[i].first);
                ++i;
                continue;
            }
            // Keep a whole entry together, and the blob within what one blob carries once its head is on.
            if (count > 0 && body.size() + one.size() + coop::disc_record::kSlotSetHeadBytes >
                                 coop::blob_chunks::MaxBlobBytes())
                break;
            body.insert(body.end(), one.begin(), one.end());
            ++count;
            ++i;
        }
        if (count == 0) continue;
        std::vector<uint8_t> blob;
        blob.push_back(kOpCanonical);
        blob.push_back(static_cast<uint8_t>(kind));
        PutU32(blob, revision);
        PutU16(blob, count);
        blob.insert(blob.end(), body.begin(), body.end());
        blobs.push_back(std::move(blob));
    }
    return blobs;
}

bool SlotEquals(FS::DeviceKind kind, const Slot& a, const Slot& b) {
    // Two empty slots are the same slot. What each still holds in floppyReadwrites and
    // floppyObjectData is residue its own eject left for a deferred spawn to read, not state, and
    // comparing it would make every peer rewrite an empty box it already agrees about.
    if (a.st.floppyType < 0 || b.st.floppyType < 0)
        return a.st.floppyType < 0 && b.st.floppyType < 0;
    const bool sameDisc = a.st.floppyType == b.st.floppyType && a.st.zip == b.st.zip &&
                          a.c.nametype == b.c.nametype && a.c.objectData == b.c.objectData;
    // The laptop holding the disc the canonical names is the canonical: its rows and read-writes are its quad's
    // until the disc changes, and a peer's own edits since its claim are in them.
    if (ScopeOf(kind) == FS::DigestScope::Occupancy) return sameDisc;
    return sameDisc && a.st.readWrites == b.st.readWrites && a.c.data == b.c.data;
}

// Every change of the laptop's occupancy this lane takes -- a claim sent, a publish, a canonical written -- moves the
// disc's rows with it, so the quad's shadow takes them there: an edit made after it is the quad's to send, and one made
// before it rode the slot.
void PrimeQuadIfLaptop(FS::DeviceKind kind) {
    if (kind == FS::DeviceKind::Laptop) coop::laptop_buffer_sync::PrimeQuadBaseline();
}

// Apply one slot to a live device and prime the shadow to what was written, so the next poll
// reads no edge. A slot that already reads the incoming value is left alone: at a join most of a
// base's boxes are empty on both peers, and writing each anyway would mint every string and swap
// every mesh in the frame that closes the connect set. Returns true when it wrote.
bool ApplySlot(FS::DeviceKind kind, size_t index, void* device, const Slot& s) {
    // Two empty slots agree before either one's content is read, and at a join most of a base's
    // boxes are that case -- reading the rows and the JSON first would mint a stale disc's record
    // per box for a comparison that never looks at it.
    FS::Scalars curSt{};
    if (s.st.floppyType < 0 && !IsHost() && FS::HasEjectRecord(kind, device)) {
        // Only the host runs the eject timeline and reads its record to spawn the loose actor.
        // On the mirror its release is otherwise never executed, even after an already-empty replay.
        FS::ClearMirrorEjectRecord(kind, device);
    }
    if (FS::ReadScalars(kind, device, curSt) && curSt.floppyType < 0 && s.st.floppyType < 0) {
        PrimeShadow(kind, index, device);
        return false;
    }
    Slot cur;
    const bool read = ReadSlotOf(kind, device, cur);
    if (read && SlotEquals(kind, cur, s)) {
        PrimeShadow(kind, index, device);
        return false;
    }
    if (s.st.floppyType < 0) FS::ClearSlot(kind, device);
    else                     FS::WriteSlot(kind, device, s.st, s.c);
    PrimeShadow(kind, index, device);
    PrimeQuadIfLaptop(kind);
    return true;
}

// ---- host ----

void HostBroadcastOne(coop::net::Session* s, FS::DeviceKind kind, size_t index, void* device) {
    NoteOccupancy(kind, index, device);
    Slot cur;
    if (!ReadSlotOf(kind, device, cur)) {
        ParkUnsendable(kind, index, device, "its rows did not read", 0);
        return;
    }
    // No READY client -> prime silently. Publishing into the host's own world load only produces
    // refused chunks, and the joiner's ready edge sends the whole set anyway.
    if (!AnyClientReady(s)) {
        PrimeShadow(kind, index, device);
        PrimeQuadIfLaptop(kind);
        g_retry.erase(ShadowKey(kind, index));
        return;
    }
    std::vector<uint8_t> body;
    if (!PackOne(static_cast<uint8_t>(index), cur, body)) {
        ParkUnsendable(kind, index, device, "past the size ceiling", body.size());
        return;
    }
    std::vector<uint8_t> blob;
    blob.push_back(kOpCanonical);
    blob.push_back(static_cast<uint8_t>(kind));
    PutU32(blob, RevisionOf(kind, index).number);
    PutU16(blob, 1);
    blob.insert(blob.end(), body.begin(), body.end());
    if (coop::blob_chunks::SendBlob(s, coop::net::ReliableKind::FloppySlotState, g_nextSeq++,
                                    blob)) {
        PrimeShadow(kind, index, device);
        PrimeQuadIfLaptop(kind);
        g_retry.erase(ShadowKey(kind, index));
        g_unsendable.erase(ShadowKey(kind, index));
    } else {
        if (!g_retry.count(ShadowKey(kind, index)))
            UE_LOGW("floppy_slot_sync: canonical for device %zu send refused -- retry armed "
                    "(1 Hz sweep)", index);
        g_retry.insert(ShadowKey(kind, index));
    }
}

// ---- client ----

void ClientClaim(coop::net::Session* s, FS::DeviceKind kind, size_t index, void* device) {
    Slot cur;
    if (!ReadSlotOf(kind, device, cur)) {
        ParkUnsendable(kind, index, device, "its rows did not read", 0);
        return;
    }
    std::vector<uint8_t> body;
    if (!PackOne(static_cast<uint8_t>(index), cur, body)) {
        ParkUnsendable(kind, index, device, "past the size ceiling", body.size());
        return;
    }
    std::vector<uint8_t> blob;
    blob.push_back(kOpClaim);
    blob.push_back(static_cast<uint8_t>(kind));
    blob.insert(blob.end(), body.begin(), body.end());
    if (coop::blob_chunks::SendBlob(s, coop::net::ReliableKind::FloppySlotState, g_nextSeq++,
                                    blob)) {
        // The claim is a report, not the truth: prime on the SENT state so the poll stops
        // re-claiming, and let the host's canonical correct it if the host said otherwise.
        PrimeShadow(kind, index, device);
        PrimeQuadIfLaptop(kind);
        const uint32_t key = ShadowKey(kind, index);
        g_retry.erase(key);
        g_unsendable.erase(key);
        auto& aw = g_awaiting[key];
        if (aw.deadline == 0) aw.tries = 0;
        aw.deadline = NowMs() + kAnswerMs;
        UE_LOGI("floppy_slot_sync: CLIENT claim sent (device=%zu type=%d rw=%d rows=%zu json=%zu entry=%zu B "
                "key '%ls')", index, cur.st.floppyType, cur.st.readWrites, cur.c.data.size(),
                cur.c.objectData.size(), body.size(), FS::ObjectDataKey(cur.c.objectData).c_str());
    } else {
        if (!g_retry.count(ShadowKey(kind, index)))
            UE_LOGW("floppy_slot_sync: claim for device %zu send refused -- retry armed", index);
        g_retry.insert(ShadowKey(kind, index));
    }
}

// Every device's slot to one joiner. True when every blob was accepted; a refused one leaves the
// retry armed, because the 1 Hz sweep covers EDGES and a set nobody asked for is not an edge.
bool SendConnectSetOf(coop::net::Session* s, int peerSlot, FS::DeviceKind kind) {
    if (!FS::EnsureResolved(kind)) return false;
    std::vector<void*> devices;
    const size_t n = ReadDevices(kind, devices);
    std::vector<std::pair<uint8_t, Slot>> entries;
    for (size_t i = 0; i < n; ++i) {
        void* d = devices[i];
        if (!d || !R::IsLive(d)) continue;
        Slot cur;
        if (!ReadSlotOf(kind, d, cur)) continue;
        NoteOccupancy(kind, i, d);
        // No prime here: the shadow tracks what the host last BROADCAST, and this set goes to one
        // joiner. Priming it would swallow a change the already-connected peers have not had yet.
        entries.emplace_back(static_cast<uint8_t>(i), std::move(cur));
    }
    // Nothing to send is not the same as nothing to do: before the host's own world is up
    // ReadDevices answers zero, and treating that as a delivered set would leave the joiner
    // muted for the session -- it stays silent until a canonical lands.
    if (entries.empty()) return false;
    std::vector<uint8_t> dropped;
    auto blobs = PackCanonicalSet(kind, entries, &dropped);
    for (uint8_t idx : dropped)
        if (idx < n && devices[idx])
            ParkUnsendable(kind, idx, devices[idx], "past the size ceiling in the connect set", 0);
    int sent = 0;
    for (auto& b : blobs)
        if (coop::blob_chunks::SendBlobToSlot(s, peerSlot, coop::net::ReliableKind::FloppySlotState,
                                              g_nextSeq++, b))
            ++sent;
    const bool whole = sent == static_cast<int>(blobs.size());
    UE_LOGI("floppy_slot_sync: connect set -> slot %d (kind %u: %zu device(s) in %d of %zu blob(s))",
            peerSlot, static_cast<unsigned>(kind), entries.size(), sent, blobs.size());
    // The laptop's file quad follows its slot on the same lane and under the same generation, so a joiner takes the
    // disc before its files, and a set the transport refused brings its quad with its retry.
    if (whole && kind == FS::DeviceKind::Laptop) coop::laptop_buffer_sync::QueueConnectBroadcastForSlot(peerSlot);
    return whole;
}

// The boxes', then the laptop's: a kind that did not go out keeps the retry armed.
bool SendConnectSet(coop::net::Session* s, int peerSlot) {
    bool whole = true;
    for (FS::DeviceKind kind : kKinds) whole = SendConnectSetOf(s, peerSlot, kind) && whole;
    if (whole) g_connectRetry.erase(peerSlot);
    return whole;
}

// A joiner whose set the transport refused would otherwise keep a world it has never been told
// about: it primes its own slots and stays mute until one of them changes, which may be never.
void DrainConnectRetries(coop::net::Session* s) {
    if (g_connectRetry.empty()) return;
    std::vector<int> slots;
    for (const auto& kv : g_connectRetry) slots.push_back(kv.first);
    for (int slot : slots) {
        auto it = g_connectRetry.find(slot);
        if (it == g_connectRetry.end()) continue;
        if (!s->IsSlotWorldReady(slot)) { g_connectRetry.erase(it); continue; }
        if (--it->second <= 0) {
            UE_LOGW("floppy_slot_sync: connect set to slot %d refused %d times -- giving up; that "
                    "peer's device slots stay stale until one of them changes", slot,
                    kMaxConnectTries);
            g_connectRetry.erase(it);
            continue;
        }
        SendConnectSet(s, slot);
    }
}

// CLIENT: has the host answered the claim we sent for this slot? An answer is a canonical, and
// the host drops a claim silently for four different reasons, so a claim with no answer is
// re-sent a bounded number of times and then parked -- never left as a permanent divergence.
bool AnswerOverdue(uint32_t key, void* device, size_t index, FS::DeviceKind kind) {
    auto it = g_awaiting.find(key);
    if (it == g_awaiting.end()) return false;
    if (NowMs() < it->second.deadline) return false;
    if (it->second.tries >= kMaxClaimTries) {
        g_awaiting.erase(it);
        ParkUnsendable(kind, index, device, "the host never answered the claim", 0);
        return false;
    }
    ++it->second.tries;
    it->second.deadline = NowMs() + kAnswerMs;
    return true;
}

bool RateAllows(uint8_t senderSlot, bool& warnNow) {
    const uint64_t now = NowMs();
    Rate& r = g_rate[senderSlot];
    if (now - r.windowStart >= kRateWindowMs) { r.windowStart = now; r.count = 0; r.warned = false; }
    if (r.count >= kMaxClaimsPerWindow) {
        warnNow = !r.warned;
        r.warned = true;
        return false;
    }
    ++r.count;
    return true;
}

// One kind's sweep: a device whose digest left the shadow is published (host) or claimed (client).
void SweepKind(coop::net::Session* s, FS::DeviceKind kind, bool host) {
    if (!FS::EnsureResolved(kind)) return;
    static std::vector<void*> devices;  // reused: the sweep must not allocate a list per second
    const size_t n = ReadDevices(kind, devices);
    for (size_t i = 0; i < n; ++i) {
        void* d = devices[i];
        if (!d || !R::IsLive(d)) continue;
        uint64_t digest = 0;
        if (!FS::ReadDigest(kind, d, digest, ScopeOf(kind))) continue;
        const uint32_t key = ShadowKey(kind, i);
        auto it = g_shadow.find(key);
        if (it == g_shadow.end()) {
            // First sight primes silently: a prime is not an edge, and the joiner's own connect
            // set is what makes the two peers agree at the start.
            g_shadow[key] = digest;
            if (host) NoteOccupancy(kind, i, d);
            continue;
        }
        if (!host && !g_haveCanonical[static_cast<uint8_t>(kind)]) {
            // Pre-canonical, every local difference is this peer's own save loading. Prime it
            // away rather than claiming it.
            g_shadow[key] = digest;
            continue;
        }
        const bool overdue = !host && AnswerOverdue(key, d, i, kind);
        if (it->second == digest && !g_retry.count(key) && !overdue) continue;
        if (host) HostBroadcastOne(s, kind, i, d);
        else      ClientClaim(s, kind, i, d);
    }
}

}  // namespace

bool AddressOf(void* device, ActionDevice& kind, uint8_t& index) {
    std::vector<void*> devices;
    for (auto k : kKinds) {
        ReadDevices(k, devices);
        for (size_t i = 0; i < devices.size(); ++i) {
            if (devices[i] == device) { kind = k; index = static_cast<uint8_t>(i); return true; }
        }
    }
    return false;
}

void* FindDevice(ActionDevice kind, uint8_t index) {
    if (!FS::EnsureResolved(kind)) return nullptr;
    std::vector<void*> devices;
    return index < ReadDevices(kind, devices) && devices[index] && R::IsLive(devices[index]) ? devices[index] : nullptr;
}

bool HaveCanonical(ActionDevice kind) { return g_haveCanonical[static_cast<uint8_t>(kind)]; }

bool SendAction(net::Session& s, uint8_t to, const std::vector<uint8_t>& b) {
    const auto kind = net::ReliableKind::FloppySlotState;
    if (s.role() == net::Role::Client) return blob_chunks::SendBlob(&s, kind, g_nextSeq++, b);
    return blob_chunks::SendBlobToSlot(&s, to, kind, g_nextSeq++, b);
}

void PublishDevice(net::Session& s, ActionDevice kind, uint8_t index, void* device) {
    HostBroadcastOne(&s, kind, index, device);
}

void Install(coop::net::Session* session) {
    g_session.store(session, std::memory_order_release);
}

void Tick() {
    if (!GT::IsGameThread()) return;
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->connected()) return;
    floppy_slot_actions::Tick(*s);
    const uint64_t now = NowMs();
    if (now < g_nextSweep) return;
    g_nextSweep = now + kSweepMs;

    g_asm.Sweep(std::chrono::steady_clock::now(), std::chrono::seconds(10));

    const bool host = IsHost();
    if (host) DrainConnectRetries(s);

    for (FS::DeviceKind kind : kKinds) SweepKind(s, kind, host);
}

void OnChunk(const coop::net::BlobChunkPayload& p, uint8_t senderSlot) {
    if (!GT::IsGameThread()) {
        UE_LOGW("floppy_slot_sync: OnChunk off-game-thread -- dropping");
        return;
    }
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s) return;
    std::vector<uint8_t> blob;
    if (!g_asm.OnChunk(p, senderSlot, blob)) return;
    if (blob.size() < 2) return;
    if (blob[0] >= static_cast<uint8_t>(floppy_slot_actions::Op::InsertWorld)) {
        const auto op = static_cast<floppy_slot_actions::Op>(blob[0]);
        bool warn = false;
        if (IsHost() && (op == floppy_slot_actions::Op::InsertWorld || op == floppy_slot_actions::Op::Eject ||
                         op == floppy_slot_actions::Op::ReserveHand) && !RateAllows(senderSlot, warn)) return;
        floppy_slot_actions::Receive(*s, senderSlot, blob);
        return;
    }

    Reader r{blob.data(), blob.size()};
    const uint8_t op   = r.U8();
    const uint8_t kindB = r.U8();
    if (kindB >= ue_wrap::floppy_slot::kDeviceKindCount) {
        UE_LOGW("floppy_slot_sync: unknown device kind %u from slot %u -- dropped",
                static_cast<unsigned>(kindB), static_cast<unsigned>(senderSlot));
        return;
    }
    const auto kind = static_cast<FS::DeviceKind>(kindB);
    if (!FS::EnsureResolved(kind)) {
        UE_LOGW("floppy_slot_sync: chunk arrived before %u resolved -- dropped (the 1 Hz sweep "
                "and the connect set re-deliver)", static_cast<unsigned>(kindB));
        return;
    }
    std::vector<void*> devices;
    const size_t n = ReadDevices(kind, devices);
    const bool host = IsHost();

    if (op == kOpClaim) {
        if (!host) return;  // a client never takes another peer's claim; only the host's canonical
        bool warnNow = false;
        if (!RateAllows(senderSlot, warnNow)) {
            if (warnNow)
                UE_LOGW("floppy_slot_sync: slot %u past %d claims per %llu ms -- dropping until "
                        "the window turns", static_cast<unsigned>(senderSlot),
                        kMaxClaimsPerWindow, static_cast<unsigned long long>(kRateWindowMs));
            return;
        }
        uint8_t index = 0;
        // The entry is what the host re-publishes, so the ceiling is the sender's own: an entry the host could apply
        // and then not pass on would leave it holding a disc no peer can be given.
        const size_t entryBytes = blob.size() - r.off;
        if (entryBytes > coop::disc_record::MaxBodyBytes()) {
            const unsigned deviceIndex = kind == FS::DeviceKind::Laptop ? 0 : r.p[r.off];
            if (g_refusedOversize.insert(ShadowKey(kind, deviceIndex)).second)
                UE_LOGW("floppy_slot_sync: claim for device %u from slot %u is %zu B, past the %zu B ceiling -- "
                        "refused (said once per device)",
                        deviceIndex, static_cast<unsigned>(senderSlot), entryBytes,
                        coop::disc_record::MaxBodyBytes());
            return;
        }
        Slot in;
        if (!ReadEntry(r, kind, index, in) || r.off != r.n) {
            UE_LOGW("floppy_slot_sync: malformed claim from slot %u -- dropped",
                    static_cast<unsigned>(senderSlot));
            return;
        }
        if (index >= n || !devices[index] || !R::IsLive(devices[index])) {
            UE_LOGW("floppy_slot_sync: claim from slot %u names device %u of %zu -- dropped",
                    static_cast<unsigned>(senderSlot), static_cast<unsigned>(index), n);
            return;
        }
        // The type is the index the game's own eject spawns a disc class from, so a value its
        // list cannot answer for would have the box spawn from a null class and lose its
        // contents unrecoverably.
        if (!FS::IsSlotType(in.st.floppyType)) {
            UE_LOGW("floppy_slot_sync: claim from slot %u carries slot type %d, which no disc "
                    "class answers -- dropped", static_cast<unsigned>(senderSlot),
                    in.st.floppyType);
            return;
        }
        // [#39's report] What the claim replaces: an occupied slot overwritten by a claim naming another
        // disc is a second author of this slot, which is how a live run lost a disc's content.
        Slot prev;
        const bool held = ReadSlotOf(kind, devices[index], prev) && prev.st.floppyType >= 0;
        const std::wstring prevKey = held ? FS::ObjectDataKey(prev.c.objectData) : std::wstring();
        const std::wstring inKey = FS::ObjectDataKey(in.c.objectData);
        // Ordinary edits to an inserted server disk may still publish its rows. Only the
        // native host action is allowed to change which disk occupies the slot.
        const bool sameOccupant = held && in.st.floppyType == prev.st.floppyType &&
                                  !prevKey.empty() && prevKey == inKey;
        if (!sameOccupant) {
            HostBroadcastOne(s,kind,index,devices[index]);
            return;
        }
        ApplySlot(kind, index, devices[index], in);
        UE_LOGI("floppy_slot_sync: HOST took slot claim (device=%u type=%d rw=%d rows=%zu key "
                "'%ls') from slot %u -- answering with the canonical; the host's slot held type %d "
                "key '%ls' rows %zu%s", static_cast<unsigned>(index), in.st.floppyType,
                in.st.readWrites, in.c.data.size(), inKey.c_str(),
                static_cast<unsigned>(senderSlot), prev.st.floppyType, prevKey.c_str(),
                prev.c.data.size(),
                !held || in.st.floppyType < 0 ? ""
                : prevKey == inKey ? " -- OVERWROTE AN OCCUPIED SLOT (same key)"
                                   : " -- OVERWROTE AN OCCUPIED SLOT HOLDING ANOTHER DISC");
        // The re-publish IS the acknowledgement, and it goes to the author too: if the host's own
        // copy differs from what the claim said, the author is the peer that most needs correcting.
        HostBroadcastOne(s, kind, index, devices[index]);
        return;
    }

    if (op != kOpCanonical) return;
    if (host) {
        UE_LOGW("floppy_slot_sync: canonical received on the HOST from slot %u -- dropped",
                static_cast<unsigned>(senderSlot));
        return;
    }
    if (senderSlot != 0) {
        UE_LOGW("floppy_slot_sync: canonical from non-host slot %u -- dropped",
                static_cast<unsigned>(senderSlot));
        return;
    }
    const uint32_t gen = r.U32();
    const uint16_t count = r.U16();
    if (count > kMaxDevices || (kind == FS::DeviceKind::Laptop && count != 1)) {
        UE_LOGW("floppy_slot_sync: canonical names %u devices, past the %zu that can exist -- "
                "dropped", static_cast<unsigned>(count), kMaxDevices);
        return;
    }
    // Read the whole message before applying any of it: a device that does not parse refuses the canonical.
    // MTA's server does the same with a packet whose Read fails
    // (reference/mtasa-blue/Server/mods/deathmatch/logic/CPacketTranslator.cpp).
    std::vector<std::pair<uint8_t, Slot>> entries;
    entries.reserve(count);
    for (uint16_t k = 0; k < count && r.ok; ++k) {
        uint8_t index = 0;
        Slot in;
        if (!ReadEntry(r, kind, index, in)) break;
        entries.emplace_back(index, std::move(in));
    }
    if (!r.ok || entries.size() != count || r.off != r.n) {
        UE_LOGW("floppy_slot_sync: canonical did not read at device %zu of %u -- dropped whole",
                entries.size(), static_cast<unsigned>(count));
        return;
    }
    int applied = 0, skipped = 0, unchanged = 0;
    for (const auto& entry : entries) {
        const uint8_t index = entry.first;
        const Slot& in = entry.second;
        if (index >= n || !devices[index] || !R::IsLive(devices[index])) { ++skipped; continue; }
        if (!FS::IsSlotType(in.st.floppyType)) { ++skipped; continue; }
        RevisionOf(kind, index).number = gen;
        g_awaiting.erase(ShadowKey(kind, index));
        // [#39's report] What this write replaces. A live run applied two inserts of one disc within a
        // second, the second from a peer that had only watched, and the host kept the later one.
        // The rows and the JSON are read only behind an occupied slot, as ApplySlot reads them.
        FS::Scalars prevSt{};
        Slot prev;
        const bool held = FS::ReadScalars(kind, devices[index], prevSt) && prevSt.floppyType >= 0 &&
                          ReadSlotOf(kind, devices[index], prev);
        if (!ApplySlot(kind, index, devices[index], in)) { ++unchanged; continue; }
        ++applied;
        if (!held || in.st.floppyType < 0) continue;
        const std::wstring prevKey = FS::ObjectDataKey(prev.c.objectData);
        const std::wstring inKey = FS::ObjectDataKey(in.c.objectData);
        UE_LOGI("floppy_slot_sync: CLIENT canonical wrote device=%u type=%d key '%ls' rows %zu over "
                "an occupied slot: type %d key '%ls' rows %zu -- %s",
                static_cast<unsigned>(index), in.st.floppyType, inKey.c_str(), in.c.data.size(),
                prev.st.floppyType, prevKey.c_str(), prev.c.data.size(),
                prevKey == inKey ? "OVERWROTE AN OCCUPIED SLOT (same key)"
                                 : "OVERWROTE AN OCCUPIED SLOT HOLDING ANOTHER DISC");
    }
    g_haveCanonical[kindB] = true;
    if (applied || skipped)
        UE_LOGI("floppy_slot_sync: CLIENT applied canonical -- %d device(s) written, %d already "
                "matched, %d skipped (of %zu local)", applied, unchanged, skipped, n);
}

void QueueConnectBroadcastForSlot(int peerSlot) {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || s->role() != coop::net::Role::Host) return;
    g_connectRetry[peerSlot] = kMaxConnectTries;
    SendConnectSet(s, peerSlot);
}

uint32_t LaptopGeneration() { return g_laptopRevision.number; }

uint32_t Generation(ActionDevice kind, uint8_t index) {
    return index < kMaxDevices ? RevisionOf(kind, index).number : 0;
}

bool LaptopOccupancySettled() {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->connected()) return true;  // no session: nobody to agree with
    constexpr auto kLaptop = FS::DeviceKind::Laptop;
    void* laptop = ue_wrap::laptop::EnsureResolved() ? ue_wrap::laptop::Instance() : nullptr;
    uint64_t d = 0;
    if (!laptop || !FS::EnsureResolved(kLaptop) || !FS::ReadDigest(kLaptop, laptop, d, FS::DigestScope::Occupancy))
        return false;
    const uint32_t key = ShadowKey(kLaptop, 0);
    auto it = g_shadow.find(key);
    if (it == g_shadow.end() || it->second != d) return false;  // an edge this lane has not taken yet
    if (IsHost()) return !g_retry.count(key);                     // published
    return g_haveCanonical[static_cast<uint8_t>(kLaptop)] && !g_awaiting.count(key);  // the host answered its claim
}

void DevClaimLaptopNow() {
    auto* s = g_session.load(std::memory_order_acquire);
    if (!s || !s->connected() || IsHost()) return;
    SweepKind(s, FS::DeviceKind::Laptop, false);
}

void OnPeerGone(uint8_t senderSlot) {
    floppy_slot_actions::OnPeerGone(senderSlot);
    g_asm.ClearSlot(senderSlot);
    g_rate.erase(senderSlot);
}

void OnDisconnect() {
    floppy_slot_actions::Reset();
    g_shadow.clear();
    g_retry.clear();
    g_unsendable.clear();
    g_refusedOversize.clear();
    g_awaiting.clear();
    g_connectRetry.clear();
    for (bool& have : g_haveCanonical) have = false;
    g_laptopRevision = {};
    g_serverRevisions = {};
    FS::ResetCache();
    ue_wrap::floppy_disc::ResetCache();  // the disc's class and offsets are world-scoped too
    g_rate.clear();
    g_asm.Clear();
    g_nextSweep = 0;
    g_session.store(nullptr, std::memory_order_release);
}

}  // namespace coop::floppy_slot_sync
