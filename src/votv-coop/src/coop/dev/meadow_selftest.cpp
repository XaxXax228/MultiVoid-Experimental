// coop/dev/meadow_selftest.cpp -- see coop/dev/meadow_selftest.h.

#include "coop/dev/meadow_selftest.h"

#include "coop/dev/meadow_selftest_rows.h"

#include "coop/config/config.h"
#include "coop/interactables/meadow_db_sync.h"  // SentLines, SetApplyObserver, DebugHoldAppends, DebugAway
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/session/net_pump.h"  // HasAnnouncedWorldReady

#include "ue_wrap/core/log.h"
#include "ue_wrap/desk/meadow_store.h"
#include "ue_wrap/desk/signal_dynamic.h"

#include <chrono>
#include <cstdint>
#include <vector>

namespace coop::dev::meadow_selftest {
namespace {

namespace MS  = ue_wrap::meadow_store;
namespace SD  = ue_wrap::signal_dynamic;
namespace MDB = coop::meadow_db_sync;
using namespace coop::dev::meadow_selftest_rows;
using Clock = std::chrono::steady_clock;

// A step that does not reach its milestone within this ends its leg, said.
constexpr auto kStepBound = std::chrono::seconds(60);

// What each peer's lane must have sent by the end: the host's two adds, one in-place rename,
// the order line of the move, the two removals, and the race's row and its
// removal, and Z and its removal; the client's four rows and their removals. The host's canonical orders,
// sent after it applies a client's line, are counted apart: at least one, the race's.
constexpr uint64_t kHostAppends = 4, kHostDeletes = 4, kHostOrders = 1;
constexpr uint64_t kClientAppends = 4, kClientDeletes = 4, kClientOrders = 0;

enum class HostStep : uint8_t {
    Ready, Add, AddSent, Rename, RenameSent, Move, MoveSent, Remove, RemoveSent, ClientRow, RaceSettle, RaceAdd,
    RaceSent, RaceRow, RaceRemove, RaceRemoveSent, RowWatch, AwayWatch, AwayAdd, AwaySent, AwayRemove,
    AwayRemoveSent, Cleanup, Done
};
enum class ClientStep : uint8_t {
    Ready, Watch, Add, AddSent, RaceHold, Remove, RemoveSent, RaceWaitY, RaceOrder, RaceRemove, RaceRemoveSent,
    RowHold, RowRemove, RowSent, AwayArm, AwayWaitZ, AwayBack, AwayRemove, AwayRemoveSent, Cleanup, Done
};

HostStep   g_host   = HostStep::Ready;
ClientStep g_client = ClientStep::Ready;
bool       g_isHost = false;
Clock::time_point g_stepAt{};
MDB::SentCounts g_sent0{};      // the lane's sent lines as this peer's leg armed
uint64_t   g_ordersBefore = 0;  // host: the lane's order lines before the move
int        g_readyTicks = 0;    // host: ticks since a client's world was first seen ready
int        g_session = 1;       // this process's sessions, counted by their ends
std::vector<uint64_t> g_expect[4];  // client: the host's four states, in turn
int        g_reached = 0;           // client: how many of them the database has passed through
bool       g_clientRowIn = false, g_clientRowOut = false;  // host: the client's row, seen
bool       g_raceRowIn = false, g_raceRowOut = false;      // host: the client's race row, seen
bool       g_heldRowIn = false, g_heldRowOut = false;      // host: the client's held-and-removed row, seen
bool       g_awayRowIn = false, g_awayRowOut = false;      // host: the client's cue row W, seen
uint64_t   g_canonicalsBefore = 0;                         // host: the lane's canonical orders before the race

bool Enabled() {
    static const bool s = coop::config::ResolveFlag(::coop::config_registry::rows::meadow_selftest);
    return s;
}

void Enter(HostStep h) { g_host = h; g_stepAt = Clock::now(); }
void Enter(ClientStep c) { g_client = c; g_stepAt = Clock::now(); }
bool StepExpired() { return Clock::now() - g_stepAt >= kStepBound; }

// After every line this peer's lane applies: the client checks the host's states in turn, the host
// watches for the client's row.
void OnApplied() {
    std::vector<uint64_t> seq;
    if (!ReadSequence(seq)) return;
    if (!g_isHost && g_client == ClientStep::Watch && g_reached < 4 && seq == g_expect[g_reached]) {
        ++g_reached;
        UE_LOGI("[meadow_selftest] client: the database reached the host's state %d of 4 (%zu rows)", g_reached,
                seq.size());
        g_stepAt = Clock::now();
    }
    if (g_isHost && !g_clientRowOut) {
        const bool in = IndexOf(seq, HashOf(kC)) >= 0;
        if (in && !g_clientRowIn) {
            g_clientRowIn = true;
            UE_LOGI("[meadow_selftest] host: the client's row arrived");
        } else if (!in && g_clientRowIn) {
            g_clientRowOut = true;
            UE_LOGI("[meadow_selftest] host: the client's row left");
        }
    }
    if (g_isHost && !g_raceRowOut) {
        const int32_t x = IndexOf(seq, HashOf(kX));
        if (x >= 0 && !g_raceRowIn) {
            g_raceRowIn = true;
            const int32_t y = IndexOf(seq, HashOf(kY));
            UE_LOGI("[meadow_selftest] host: the client's held row X arrived (row %d, the host's Y at %d)", x, y);
        } else if (x < 0 && g_raceRowIn) {
            g_raceRowOut = true;
            UE_LOGI("[meadow_selftest] host: the client's row X left");
        }
    }
    if (g_isHost && !g_heldRowOut) {
        const bool in = IndexOf(seq, HashOf(kX2)) >= 0;
        if (in && !g_heldRowIn) {
            g_heldRowIn = true;
            UE_LOGI("[meadow_selftest] host: the client's row X2 arrived");
        } else if (!in && g_heldRowIn) {
            g_heldRowOut = true;
            UE_LOGI("[meadow_selftest] host: the client's row X2 left");
        }
    }
    if (g_isHost && !g_awayRowOut) {
        const bool in = IndexOf(seq, HashOf(kW)) >= 0;
        if (in && !g_awayRowIn) {
            g_awayRowIn = true;
            UE_LOGI("[meadow_selftest] host: the client's row W arrived");
        } else if (!in && g_awayRowIn) {
            g_awayRowOut = true;
            UE_LOGI("[meadow_selftest] host: the client's row W left");
        }
    }
}

MDB::SentCounts SentSinceArm() {
    const MDB::SentCounts s = MDB::SentLines();
    return {s.appends - g_sent0.appends, s.deletes - g_sent0.deletes, s.orders - g_sent0.orders,
            s.canonicals - g_sent0.canonicals, s.renames - g_sent0.renames};
}

void HostTick(coop::net::Session& s) {
    switch (g_host) {
    case HostStep::Ready: {
        bool anyReady = false;
        for (int slot = 1; slot < static_cast<int>(coop::net::kMaxPeers) && !anyReady; ++slot)
            anyReady = s.IsSlotWorldReady(slot);
        if (!anyReady) return;
        if (++g_readyTicks < 2) return;  // a tick after, so the client's world-ready replay went first
        std::vector<uint64_t> seq;
        if (!MS::EnsureResolved() || !ReadSequence(seq)) return;
        for (RowId r : kAllRows) {
            if (IndexOf(seq, HashOf(r)) >= 0) {
                UE_LOGW("[meadow_selftest] ABANDONED in session %d: the database already holds a drill row (%ls), "
                        "a previous run's -- taking the drill's rows out; run again", g_session, Name(r));
                Enter(HostStep::Cleanup);
                return;
            }
        }
        g_sent0 = MDB::SentLines();
        MDB::SetApplyObserver(&OnApplied);
        UE_LOGI("[meadow_selftest] host ARMED in session %d: a client's world is ready; the database holds %zu "
                "row(s), digest %016llx", g_session, seq.size(), static_cast<unsigned long long>(Digest(seq)));
        Enter(HostStep::Add);
        return;
    }
    case HostStep::Add:
        // The laptop widget's device pointer can come late in a world; the adds wait for it.
        if (!MS::EnsureResolved() || !MS::Widget()) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] ABANDONED in session %d: the laptop widget did not come within 60 s",
                        g_session);
                Enter(HostStep::Done);
            }
            return;
        }
        if (!MS::ApplyAddSignal(MakeRow(kA)) || !MS::ApplyAddSignal(MakeRow(kB))) {
            UE_LOGW("[meadow_selftest] ABANDONED in session %d: the laptop refused addSignal", g_session);
            Enter(HostStep::Cleanup);
            return;
        }
        UE_LOGI("[meadow_selftest] host added rows A and B");
        Enter(HostStep::AddSent);
        return;
    case HostStep::AddSent:
        if (SentSinceArm().appends >= 2) {
            UE_LOGI("[meadow_selftest] host: the lane sent both rows");
            Enter(HostStep::Rename);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: the lane did not send the host's two rows within 60 s",
                    g_session);
            Enter(HostStep::Cleanup);
        }
        return;
    case HostStep::Rename: {
        const int32_t idx = IndexOf(kA);
        if (idx < 0 || !MS::RenameRow(coop::players::Registry::Get().Local(), idx, Name(kA2))) {
            UE_LOGW("[meadow_selftest] ABANDONED in session %d: the rename window could not be driven on row A "
                    "(row %d)", g_session, idx);
            Enter(HostStep::Cleanup);
            return;
        }
        if (IndexOf(kA2) != idx) {
            SD::Row r;
            const bool read = MS::ReadRow(idx, r);
            UE_LOGW("[meadow_selftest] ABANDONED in session %d: after the rename, row %d reads '%ls', not the drill's "
                    "row A2", g_session, idx, read ? r.name.c_str() : L"(unreadable)");
            Enter(HostStep::Cleanup);
            return;
        }
        UE_LOGI("[meadow_selftest] host renamed row A to A2 through the rename window (row %d)", idx);
        Enter(HostStep::RenameSent);
        return;
    }
    case HostStep::RenameSent: {
        const MDB::SentCounts d = SentSinceArm();
        if (d.renames == 1) {
            UE_LOGI("[meadow_selftest] host: the lane sent the rename");
            Enter(HostStep::Move);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: the lane did not send the rename within 60 s", g_session);
            Enter(HostStep::Cleanup);
        }
        return;
    }
    case HostStep::Move: {
        const int32_t a2 = IndexOf(kA2), b = IndexOf(kB);
        g_ordersBefore = MDB::SentLines().orders;
        if (a2 < 0 || b != a2 + 1 || !MS::MoveRow(b, -1) || IndexOf(kB) != a2 || IndexOf(kA2) != a2 + 1) {
            UE_LOGW("[meadow_selftest] ABANDONED in session %d: sortSignal did not move row B above A2 (rows %d, %d)",
                    g_session, a2, b);
            Enter(HostStep::Cleanup);
            return;
        }
        UE_LOGI("[meadow_selftest] host moved row B above A2 through the list's arrows");
        Enter(HostStep::MoveSent);
        return;
    }
    case HostStep::MoveSent:
        if (MDB::SentLines().orders > g_ordersBefore) {
            UE_LOGI("[meadow_selftest] host: the lane sent the move");
            Enter(HostStep::Remove);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: the lane did not send the move within 60 s", g_session);
            Enter(HostStep::Cleanup);
        }
        return;
    case HostStep::Remove:
        if (TakeOut(kB) && TakeOut(kA2)) {
            UE_LOGI("[meadow_selftest] host removed rows B and A2");
            Enter(HostStep::RemoveSent);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: removeSignal did not take the host's rows out within "
                    "60 s -- they may be saved into this game's database", g_session);
            Enter(HostStep::Done);
        }
        return;
    case HostStep::RemoveSent:
        if (SentSinceArm().deletes >= 2) {
            UE_LOGI("[meadow_selftest] host: the lane sent the removals; waiting for the client's row");
            Enter(HostStep::ClientRow);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: the lane did not send the removals within 60 s",
                    g_session);
            Enter(HostStep::Done);
        }
        return;
    case HostStep::ClientRow:
        // The client's row leaving is the race's cue: the client took C out after adding X with its appends
        // held, so its X is in its database before this host's Y can reach it.
        if (!g_clientRowOut) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] FAIL in session %d: the client's row did not %s within 60 s", g_session,
                        g_clientRowIn ? "leave" : "arrive");
                Enter(HostStep::Cleanup);
            }
            return;
        }
        Enter(HostStep::RaceSettle);
        return;
    case HostStep::RaceSettle:
        // The canonical the client's row made owed goes first, so Y reaches the client alone and the race's
        // canonical can only be the one X makes.
        if (MDB::OwesCanonical()) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] FAIL in session %d: the canonical order owed after the client's row did "
                        "not go within 60 s", g_session);
                Enter(HostStep::Cleanup);
            }
            return;
        }
        Enter(HostStep::RaceAdd);
        return;
    case HostStep::RaceAdd:
        g_canonicalsBefore = MDB::SentLines().canonicals;
        if (!MS::ApplyAddSignal(MakeRow(kY))) {
            UE_LOGW("[meadow_selftest] ABANDONED in session %d: the laptop refused the race's addSignal", g_session);
            Enter(HostStep::Cleanup);
            return;
        }
        UE_LOGI("[meadow_selftest] host added row Y for the race");
        Enter(HostStep::RaceSent);
        return;
    case HostStep::RaceSent:
        if (SentSinceArm().appends >= 3) {
            Enter(HostStep::RaceRow);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: the lane did not send row Y within 60 s", g_session);
            Enter(HostStep::Cleanup);
        }
        return;
    case HostStep::RaceRow:
        // The client's X lands after Y here; the lane owes every peer this host's order after it, and the
        // client's copy, which held X before Y, is only right once that order has reached it.
        if (!g_raceRowOut) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] FAIL in session %d: the client's row X did not %s within 60 s", g_session,
                        g_raceRowIn ? "leave" : "arrive");
                Enter(HostStep::Cleanup);
            }
            return;
        }
        Enter(HostStep::RaceRemove);
        return;
    case HostStep::RaceRemove:
        if (TakeOut(kY)) {
            UE_LOGI("[meadow_selftest] host removed row Y");
            Enter(HostStep::RaceRemoveSent);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: removeSignal did not take row Y out within 60 s -- it may "
                    "be saved into this game's database", g_session);
            Enter(HostStep::Done);
        }
        return;
    case HostStep::RaceRemoveSent:
        if (SentSinceArm().deletes >= 3) {
            Enter(HostStep::RowWatch);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: the lane did not send row Y's removal within 60 s",
                    g_session);
            Enter(HostStep::Done);
        }
        return;
    case HostStep::RowWatch: {
        // The client's X2 came and went while its lines were held: they must land in their order, the append
        // first, or the delete finds nothing and the append dies on its tombstone.
        if (!g_heldRowOut) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] FAIL in session %d: the client's row X2 did not %s within 60 s", g_session,
                        g_heldRowIn ? "leave" : "arrive");
                Enter(HostStep::Cleanup);
            }
            return;
        }
        Enter(HostStep::AwayWatch);
        return;
    }
    case HostStep::AwayWatch:
        // The client's W arriving says its database reads as away: Z goes to it now and must wait there.
        if (!g_awayRowIn) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] FAIL in session %d: the client's row W did not arrive within 60 s", g_session);
                Enter(HostStep::Cleanup);
            }
            return;
        }
        Enter(HostStep::AwayAdd);
        return;
    case HostStep::AwayAdd:
        if (!MS::ApplyAddSignal(MakeRow(kZ))) {
            UE_LOGW("[meadow_selftest] ABANDONED in session %d: the laptop refused Z's addSignal", g_session);
            Enter(HostStep::Cleanup);
            return;
        }
        UE_LOGI("[meadow_selftest] host added row Z while the client's database is away");
        Enter(HostStep::AwaySent);
        return;
    case HostStep::AwaySent:
        // The client takes W out once Z has landed there, back from away.
        if (SentSinceArm().appends >= 4 && g_awayRowOut) {
            Enter(HostStep::AwayRemove);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: %s within 60 s", g_session,
                    SentSinceArm().appends < 4 ? "the lane did not send row Z" : "the client's row W did not leave");
            Enter(HostStep::Cleanup);
        }
        return;
    case HostStep::AwayRemove:
        if (TakeOut(kZ)) {
            UE_LOGI("[meadow_selftest] host removed row Z");
            Enter(HostStep::AwayRemoveSent);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: removeSignal did not take row Z out within 60 s -- it may "
                    "be saved into this game's database", g_session);
            Enter(HostStep::Done);
        }
        return;
    case HostStep::AwayRemoveSent: {
        if (SentSinceArm().deletes < 4) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] FAIL in session %d: the lane did not send row Z's removal within 60 s",
                        g_session);
                Enter(HostStep::Done);
            }
            return;
        }
        const MDB::SentCounts d = SentSinceArm();
        const uint64_t canonicals = MDB::SentLines().canonicals - g_canonicalsBefore;
        if (d.appends == kHostAppends && d.deletes == kHostDeletes && d.orders == kHostOrders &&
            d.renames == 1 && canonicals >= 1)
            UE_LOGI("[meadow_selftest] host DONE in session %d: the lane sent its verbs' lines and nothing else "
                    "(%llu appends, %llu deletes, %llu order lines, one rename), its canonical order after the client's lines "
                    "(%llu since the race began), the client's rows, X2's in their order, arrived and left, and Z "
                    "reached the client's away copy -- PASS",
                    g_session, static_cast<unsigned long long>(d.appends),
                    static_cast<unsigned long long>(d.deletes), static_cast<unsigned long long>(d.orders),
                    static_cast<unsigned long long>(canonicals));
        else
            UE_LOGW("[meadow_selftest] FAIL in session %d: the host's lane sent %llu appends, %llu deletes, %llu "
                    "order lines, %llu renames and %llu canonical orders in the race, where its verbs make "
                    "%llu, %llu, %llu and one rename, and the race at least one canonical order", g_session,
                    static_cast<unsigned long long>(d.appends), static_cast<unsigned long long>(d.deletes),
                    static_cast<unsigned long long>(d.orders), static_cast<unsigned long long>(d.renames),
                    static_cast<unsigned long long>(canonicals),
                    static_cast<unsigned long long>(kHostAppends), static_cast<unsigned long long>(kHostDeletes),
                    static_cast<unsigned long long>(kHostOrders));
        Enter(HostStep::Done);
        return;
    }
    case HostStep::Cleanup: {
        // A leg that ended early takes the drill's rows back out of the save's database, retried.
        const bool out = TakeOutAll();
        if (out) {
            UE_LOGI("[meadow_selftest] host took the drill's rows out of the database");
            Enter(HostStep::Done);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] host could not take the drill's rows out within 60 s -- they may be saved "
                    "into this game's database");
            Enter(HostStep::Done);
        }
        return;
    }
    case HostStep::Done:
        return;
    }
}

void ClientTick() {
    switch (g_client) {
    case ClientStep::Ready: {
        std::vector<uint64_t> seq;
        if (!coop::net_pump::HasAnnouncedWorldReady() || !MS::EnsureResolved() || !ReadSequence(seq)) return;
        for (RowId r : kAllRows) {
            if (IndexOf(seq, HashOf(r)) >= 0) {
                UE_LOGW("[meadow_selftest] ABANDONED in session %d: the database already holds a drill row (%ls), a "
                        "previous run's; the host takes it out", g_session, Name(r));
                Enter(ClientStep::Done);
                return;
            }
        }
        g_expect[0] = seq;
        g_expect[0].push_back(HashOf(kA));
        g_expect[0].push_back(HashOf(kB));
        g_expect[1] = seq;
        g_expect[1].push_back(HashOf(kA2));
        g_expect[1].push_back(HashOf(kB));
        g_expect[2] = seq;
        g_expect[2].push_back(HashOf(kB));
        g_expect[2].push_back(HashOf(kA2));
        g_expect[3] = seq;
        g_reached = 0;
        g_sent0 = MDB::SentLines();
        MDB::SetApplyObserver(&OnApplied);
        UE_LOGI("[meadow_selftest] client ARMED in session %d: the database holds %zu row(s), digest %016llx",
                g_session, seq.size(), static_cast<unsigned long long>(Digest(seq)));
        Enter(ClientStep::Watch);
        return;
    }
    case ClientStep::Watch:
        // The observer moves through the host's states; here only the bound, counted from the last one.
        if (g_reached >= 4) {
            UE_LOGI("[meadow_selftest] client: the host's rows came, were renamed and moved in the host's order, "
                    "and left");
            Enter(ClientStep::Add);
        } else if (StepExpired()) {
            std::vector<uint64_t> seq;
            ReadSequence(seq);
            UE_LOGW("[meadow_selftest] FAIL in session %d: the database stopped short of the host's state %d of 4 "
                    "within 60 s; it holds %zu row(s), digest %016llx", g_session, g_reached + 1, seq.size(),
                    static_cast<unsigned long long>(Digest(seq)));
            Enter(ClientStep::Done);
        }
        return;
    case ClientStep::Add:
        if (!MS::EnsureResolved() || !MS::Widget()) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] ABANDONED in session %d: the laptop widget did not come within 60 s",
                        g_session);
                Enter(ClientStep::Done);
            }
            return;
        }
        if (!MS::ApplyAddSignal(MakeRow(kC))) {
            UE_LOGW("[meadow_selftest] ABANDONED in session %d: the laptop refused addSignal", g_session);
            Enter(ClientStep::Cleanup);
            return;
        }
        UE_LOGI("[meadow_selftest] client added row C");
        Enter(ClientStep::AddSent);
        return;
    case ClientStep::AddSent:
        if (SentSinceArm().appends >= 1) {
            Enter(ClientStep::RaceHold);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: the lane did not send the client's row within 60 s",
                    g_session);
            Enter(ClientStep::Cleanup);
        }
        return;
    case ClientStep::RaceHold:
        // The race: X goes into this database with its line held, before C's removal tells the host to add Y.
        MDB::DebugHoldAppends(true);
        if (!MS::ApplyAddSignal(MakeRow(kX))) {
            MDB::DebugHoldAppends(false);
            UE_LOGW("[meadow_selftest] ABANDONED in session %d: the laptop refused the race's addSignal", g_session);
            Enter(ClientStep::Cleanup);
            return;
        }
        UE_LOGI("[meadow_selftest] client added row X with its line held");
        Enter(ClientStep::Remove);
        return;
    case ClientStep::Remove:
        if (TakeOut(kC)) {
            UE_LOGI("[meadow_selftest] client removed row C");
            Enter(ClientStep::RemoveSent);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: removeSignal did not take the client's row out within 60 s",
                    g_session);
            Enter(ClientStep::Cleanup);
        }
        return;
    case ClientStep::RemoveSent:
        if (SentSinceArm().deletes >= 1) {
            Enter(ClientStep::RaceWaitY);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: the lane did not send the client's removal within 60 s",
                    g_session);
            Enter(ClientStep::Cleanup);
        }
        return;
    case ClientStep::RaceWaitY: {
        // The host's Y lands after the held X here, the opposite of the host's order.
        std::vector<uint64_t> seq;
        if (!ReadSequence(seq) || IndexOf(seq, HashOf(kY)) < 0) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] FAIL in session %d: the host's row Y did not arrive within 60 s", g_session);
                Enter(ClientStep::Cleanup);
            }
            return;
        }
        UE_LOGI("[meadow_selftest] client: the host's row Y arrived (row %d, the held X at %d) -- releasing X",
                IndexOf(seq, HashOf(kY)), IndexOf(seq, HashOf(kX)));
        MDB::DebugHoldAppends(false);
        Enter(ClientStep::RaceOrder);
        return;
    }
    case ClientStep::RaceOrder: {
        // Right once this copy is in the host's order, Y before X, which only the host's canonical after X
        // brings: X's own line must have gone first, or an earlier order could put Y ahead of a held X.
        std::vector<uint64_t> seq;
        const bool read = ReadSequence(seq);
        const int32_t x = read ? IndexOf(seq, HashOf(kX)) : -1, y = read ? IndexOf(seq, HashOf(kY)) : -1;
        if (SentSinceArm().appends < 2 || x < 0 || y < 0 || y > x) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] FAIL in session %d: this copy did not reach the host's order within 60 s "
                        "(Y at %d, X at %d; the host holds Y before X)", g_session, y, x);
                Enter(ClientStep::Cleanup);
            }
            return;
        }
        UE_LOGI("[meadow_selftest] client: this copy took the host's order, Y (row %d) before X (row %d)", y, x);
        Enter(ClientStep::RaceRemove);
        return;
    }
    case ClientStep::RaceRemove:
        if (TakeOut(kX)) {
            UE_LOGI("[meadow_selftest] client removed row X");
            Enter(ClientStep::RaceRemoveSent);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: removeSignal did not take row X out within 60 s", g_session);
            Enter(ClientStep::Done);
        }
        return;
    case ClientStep::RaceRemoveSent:
        if (SentSinceArm().deletes >= 2) {
            Enter(ClientStep::RowHold);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: the lane did not send row X's removal within 60 s",
                    g_session);
            Enter(ClientStep::Done);
        }
        return;
    case ClientStep::RowHold:
        // X2 goes in and out with its lines held: its removal must wait behind its own append.
        MDB::DebugHoldAppends(true);
        if (!MS::ApplyAddSignal(MakeRow(kX2))) {
            MDB::DebugHoldAppends(false);
            UE_LOGW("[meadow_selftest] ABANDONED in session %d: the laptop refused X2's addSignal", g_session);
            Enter(ClientStep::Cleanup);
            return;
        }
        UE_LOGI("[meadow_selftest] client added row X2 with its line held");
        Enter(ClientStep::RowRemove);
        return;
    case ClientStep::RowRemove:
        if (TakeOut(kX2)) {
            MDB::DebugHoldAppends(false);
            UE_LOGI("[meadow_selftest] client removed row X2 and released its lines");
            Enter(ClientStep::RowSent);
        } else if (StepExpired()) {
            MDB::DebugHoldAppends(false);
            UE_LOGW("[meadow_selftest] FAIL in session %d: removeSignal did not take row X2 out within 60 s", g_session);
            Enter(ClientStep::Done);
        }
        return;
    case ClientStep::RowSent: {
        const MDB::SentCounts d = SentSinceArm();
        if (d.appends < 3 || d.deletes < 3) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] FAIL in session %d: the lane did not send X2's two lines within 60 s",
                        g_session);
                Enter(ClientStep::Done);
            }
            return;
        }
        Enter(ClientStep::AwayArm);
        return;
    }
    case ClientStep::AwayArm:
        // This database reads as away, as in a travel; W, sent as ever, tells the host to add Z now.
        MDB::DebugAway(true);
        if (!MS::ApplyAddSignal(MakeRow(kW))) {
            MDB::DebugAway(false);
            UE_LOGW("[meadow_selftest] ABANDONED in session %d: the laptop refused W's addSignal", g_session);
            Enter(ClientStep::Cleanup);
            return;
        }
        UE_LOGI("[meadow_selftest] client: its database reads as away; it added row W");
        Enter(ClientStep::AwayWaitZ);
        return;
    case ClientStep::AwayWaitZ:
        if (!MDB::ParkedRow(HashOf(kZ))) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] FAIL in session %d: the host's row Z did not wait for this copy while its "
                        "database was away, within 60 s", g_session);
                Enter(ClientStep::Cleanup);
            }
            return;
        }
        UE_LOGI("[meadow_selftest] client: the host's row Z waits for this database -- back from away");
        MDB::DebugAway(false);
        Enter(ClientStep::AwayBack);
        return;
    case ClientStep::AwayBack:
        if (IndexOf(kZ) < 0) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] FAIL in session %d: the waiting row Z did not land within 60 s", g_session);
                Enter(ClientStep::Cleanup);
            }
            return;
        }
        UE_LOGI("[meadow_selftest] client: the row Z that waited landed");
        Enter(ClientStep::AwayRemove);
        return;
    case ClientStep::AwayRemove:
        if (TakeOut(kW)) {
            Enter(ClientStep::AwayRemoveSent);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] FAIL in session %d: removeSignal did not take row W out within 60 s", g_session);
            Enter(ClientStep::Done);
        }
        return;
    case ClientStep::AwayRemoveSent: {
        const MDB::SentCounts d = SentSinceArm();
        if (d.deletes < 4) {
            if (StepExpired()) {
                UE_LOGW("[meadow_selftest] FAIL in session %d: the lane did not send row W's removal within 60 s",
                        g_session);
                Enter(ClientStep::Done);
            }
            return;
        }
        if (d.appends == kClientAppends && d.deletes == kClientDeletes && d.orders == kClientOrders &&
            d.canonicals == 0)
            UE_LOGI("[meadow_selftest] client DONE in session %d: the host's rows came, were renamed and moved in "
                    "the host's order and left, this copy took the host's order after the race, and this client sent "
                    "its own rows and their removals and nothing else -- PASS", g_session);
        else
            UE_LOGW("[meadow_selftest] FAIL in session %d: the client's lane sent %llu appends, %llu deletes and %llu "
                    "order lines, where its verbs make %llu, %llu and %llu -- a line it applied went back out",
                    g_session, static_cast<unsigned long long>(d.appends),
                    static_cast<unsigned long long>(d.deletes), static_cast<unsigned long long>(d.orders + d.canonicals),
                    static_cast<unsigned long long>(kClientAppends), static_cast<unsigned long long>(kClientDeletes),
                    static_cast<unsigned long long>(kClientOrders));
        Enter(ClientStep::Done);
        return;
    }
    case ClientStep::Cleanup:
        MDB::DebugHoldAppends(false);
        MDB::DebugAway(false);
        if (TakeOut(kC) && TakeOut(kX) && TakeOut(kX2) && TakeOut(kW)) {
            Enter(ClientStep::Done);
        } else if (StepExpired()) {
            UE_LOGW("[meadow_selftest] client could not take its rows out within 60 s");
            Enter(ClientStep::Done);
        }
        return;
    case ClientStep::Done:
        return;
    }
}

}  // namespace

void Tick(coop::net::Session* s) {
    if (!Enabled() || !s || !s->connected()) return;
    g_isHost = s->role() == coop::net::Role::Host;
    if (g_isHost) HostTick(*s);
    else ClientTick();
}

void OnDisconnect() {
    MDB::SetApplyObserver(nullptr);
    g_host = HostStep::Ready;
    g_client = ClientStep::Ready;
    g_readyTicks = 0;
    g_reached = 0;
    g_clientRowIn = g_clientRowOut = false;
    g_raceRowIn = g_raceRowOut = false;
    g_heldRowIn = g_heldRowOut = false;
    g_awayRowIn = g_awayRowOut = false;
    for (auto& e : g_expect) e.clear();
    ++g_session;
}

}  // namespace coop::dev::meadow_selftest
