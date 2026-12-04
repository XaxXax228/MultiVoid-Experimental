// coop/interactables/notebook_sync.cpp -- see coop/interactables/notebook_sync.h.

#include "coop/interactables/notebook_sync.h"

#include "coop/comms/peer_action_feed.h"
#include "coop/element/intent_authority.h"
#include "coop/interactables/device_occupancy.h"
#include "coop/interactables/notebook_append_wire.h"
#include "coop/items/player_inventory_sync.h"
#include "coop/net/session.h"
#include "coop/player/hand_item.h"
#include "coop/player/players_registry.h"
#include "coop/player/roster_ledger.h"
#include "coop/props/disc_record_ceiling.h"
#include "coop/props/prop_key_index.h"
#include "coop/props/prop_record_gates.h"
#include "coop/props/prop_record_wire.h"
#include "coop/props/prop_sound.h"
#include "coop/props/prop_save_data.h"
#include "ue_wrap/actors/notebook.h"
#include "ue_wrap/actors/inventory.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/desk/device_screen.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"

#include <atomic>
#include <chrono>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace coop::notebook_sync {
namespace {

namespace sg = ue_wrap::script_gate;
namespace N  = ue_wrap::notebook;
namespace DS = ue_wrap::device_screen;
namespace Inv = ue_wrap::inventory;
namespace PR = ue_wrap::prop;
namespace Wire = coop::notebook_append_wire;
namespace Net = coop::net;
using Clock = std::chrono::steady_clock;

UE_FACT_FN(kNotebookCommit, "notebook_sync", L"ui_notebook_C", L"BndEvt__MultiLineEditableText_86_K2Node_ComponentBoundEvent_5_OnMultiLineEditableTextCommittedEvent__DelegateSignature", Declared);
UE_FACT_FN(kNotebookInit, "notebook_sync", L"ui_notebook_C", L"init", Declared);
UE_FACT_FN(kNotebookQuit, "notebook_sync", L"ui_notebook_C", L"quit", Declared);
UE_FACT_FN(kNotebookUsedOn, "notebook_sync", L"prop_notebook_C", L"playerUsedOn", Declared);

std::atomic<coop::net::Session*> g_session{nullptr};
bool g_commitWatched = false;
bool g_initWatched = false;
bool g_quitWatched = false;
bool g_usedWatched = false;
bool g_registered = false;

// A live publish is at most one per kPublishEvery; the close is never held by it.
constexpr auto kPublishEvery = std::chrono::seconds(2);
// A client lets go of the notebook's claim only after the host has answered its last publish; if the answer
// does not come in this long it lets go anyway.
constexpr auto kAckBound = std::chrono::seconds(10);
Clock::time_point g_nextPublish{};
// What the editing peer last published or applied, or read when it began: the text a commit compares to.
struct Baseline {
    std::wstring key;
    std::wstring claim;
    std::vector<std::wstring> pages;
};
Baseline g_base;
struct DeferredEdit {
    Baseline before;
    std::vector<std::wstring> edited;
    bool canonicalIncoming = false;
    bool closing = false;
    Clock::time_point deadline{};
};
DeferredEdit g_edit;
// The notebook the editor was open on when quit began; quit clears the widget's `clipboard` in its own
// body, so only a watch before the body can name it.
ue_wrap::CachedObjRef g_closing;

// CLIENT: the publishes the host has not answered yet. The lane republishes every intent it takes to
// every peer, the author included, so a canonical record for the notebook's Key comes back after each
// publish; one that arrives after a publish answers the oldest still unanswered.
struct Flight {
    std::wstring key;
    std::wstring claim;
    int unacked = 0;
    bool closing = false;       // the editor has closed: the release waits for unacked to reach 0
    Clock::time_point deadline{};
};
Flight g_flight;
// The claim this peer has published a notebook under since it took it; cleared when the claim ends.
std::wstring g_pubClaim;
dev::Stats g_stats;

coop::net::Session* Session() {
    auto* s = g_session.load(std::memory_order_acquire);
    return s && s->running() ? s : nullptr;
}

// The notebook's occupancy claim key. Empty, said once, for a notebook with no Key: it has no identity to
// claim or to address a record by, so its edits stay on this peer.
std::wstring ClaimOf(void* notebook) {
    std::wstring claim = DS::ClassifyDeviceActorClaimKey(notebook);
    static bool said = false;
    if (claim.empty() && !said) {
        said = true;
        UE_LOGW("notebook_sync: a notebook with no Key has no claim and no record; its edits stay on this peer");
    }
    return claim;
}

// Publish the notebook's record through the prop record lane: the canonical on the host, an intent on a
// client, which then waits for the host's answer before it lets the claim go.
bool PublishRecord(coop::net::Session* s, void* notebook, const std::wstring& key,
                   const std::wstring& claim) {
    if (!coop::prop_save_data::Publish(s, notebook, key)) return false;
    ++g_stats.published;
    g_pubClaim = claim;
    if (s->role() == coop::net::Role::Host) return true;
    g_flight.key = key;
    g_flight.claim = claim;
    ++g_flight.unacked;
    return true;
}

void MarkClosing(const std::wstring& claim) {
    if (g_flight.unacked > 0 && g_flight.claim == claim) {
        g_flight.closing = true;
        g_flight.deadline = Clock::now() + kAckBound;
    }
}

bool ClaimGranted(const std::wstring& claim) {
    return coop::device_occupancy::LocalNotebookGrantConfirmed(claim.c_str());
}

bool AwaitsAppendFor(const std::wstring& key);

bool AwaitsCanonicalPages(const std::wstring& key) {
    return AwaitsAppendFor(key) || coop::prop_save_data::HasParkedCanonical(key);
}

void TakeBaseline(void* notebook) {
    const std::wstring key = PR::GetKeyString(notebook);
    if (!Wire::KeyOk(key) || g_base.key == key) return;
    const std::wstring claim = ClaimOf(notebook);
    std::vector<std::wstring> pages;
    if (claim.empty() || !N::ReadPages(notebook, pages)) return;
    g_base = {key, claim, std::move(pages)};
}

void OnInitPost(const sg::Call& c) {
    if (Session() && !N::IsReadOnly(c.object))
        if (void* notebook = N::NotebookOf(c.object)) TakeBaseline(notebook);
}

void PublishEditorPages(Net::Session& session, void* notebook, bool closing) {
    const std::wstring key = PR::GetKeyString(notebook);
    if (g_base.key != key || g_base.claim.empty() || !coop::device_occupancy::LocalHolds(g_base.claim.c_str())) return;
    std::vector<std::wstring> pages;
    if (!N::ReadPages(notebook, pages)) return;
    const auto now = Clock::now();
    if (session.role() == Net::Role::Client &&
        (g_edit.before.key == key || !ClaimGranted(g_base.claim) || AwaitsCanonicalPages(key))) {
        if (g_edit.before.key != key) {
            if (pages == g_base.pages) return;
            g_edit = {};
            g_edit.before = g_base;
        }
        if (!g_edit.canonicalIncoming) g_edit.edited = std::move(pages);
        if (closing) {
            g_edit.closing = true;
            g_edit.deadline = now + kAckBound;
        }
        return;
    }
    if (pages != g_base.pages && (closing || now >= g_nextPublish) &&
        PublishRecord(&session, notebook, key, g_base.claim)) {
        g_base.pages = std::move(pages);
        g_nextPublish = now + kPublishEvery;
    }
    if (closing) MarkClosing(g_base.claim);
}

// The editor's own commit (the bound handler of the box's OnTextCommitted: focus leaving the box, or the
// game's commit) writes the box into the open page of `text` and reloads the widget. It is the one event
// in which the live text changes, so the lane reads the notebook's `text` array (strings only) around it and
// no box is read. The PRE takes the first look at a notebook: the text it held before this commit is what
// edits are measured from. The POST publishes when `text` now differs from the last text published or
// applied, at most once per kPublishEvery; a change the gate held back goes with the next commit or the close.
sg::Verdict OnCommitPre(const sg::Call& c) {
    if (!Session()) return sg::Verdict::Run;
    void* notebook = N::NotebookOf(c.object);
    if (!notebook || N::IsReadOnly(c.object)) return sg::Verdict::Run;
    TakeBaseline(notebook);
    return sg::Verdict::Run;
}

void OnCommitPost(const sg::Call& c) {
    auto* s = Session();
    if (!s) return;
    void* notebook = N::NotebookOf(c.object);
    if (!notebook || N::IsReadOnly(c.object)) return;
    PublishEditorPages(*s, notebook, false);
}

sg::Verdict OnQuitPre(const sg::Call& c) {
    void* notebook = N::NotebookOf(c.object);
    g_closing.Set(notebook);
    if (notebook && Session() && !N::IsReadOnly(c.object)) {
        TakeBaseline(notebook);
        if (!g_base.claim.empty() && !coop::device_occupancy::LocalHolds(g_base.claim.c_str()))
            coop::device_occupancy::Tick();  // The editor may close before the next polling tick.
    }
    return sg::Verdict::Run;
}

void OnQuitPost(const sg::Call& c) {
    void* notebook = g_closing.Get();
    g_closing.Reset();
    auto* s = Session();
    if (notebook && s && !N::IsReadOnly(c.object)) PublishEditorPages(*s, notebook, true);
    // The next open of any notebook takes its first look afresh.
    g_nextPublish = {};
    g_base = Baseline{};
}

// HOST: publish the native local append at its return edge. The guest path never runs this mutation on
// a mirror. Its own exact sheet is consumed after the host commits the requested append.
ue_wrap::CachedObjRef g_used;
size_t g_usedPagesBefore = 0;

// The notice's cooldown, per notebook Key (a handful of notebooks at most; cleared with the session).
std::unordered_map<std::wstring, Clock::time_point> g_noticeAt;
constexpr auto kAppendWait = std::chrono::seconds(12);
constexpr auto kChunkTtl = std::chrono::seconds(5);
constexpr float kAppendReachUU = 200.f;
constexpr wchar_t kSheetClass[] = L"prop_notebook_paper_C";

struct PendingAppend {
    uint32_t id = 0;
    std::wstring notebook, sheet, cls, item;
    Clock::time_point deadline{};
};
PendingAppend g_append;
bool AwaitsAppendFor(const std::wstring& key) { return g_append.id && g_append.notebook == key; }
uint32_t g_nextAppend = 0;
coop::blob_chunks::Assembler g_appendChunks;
Clock::time_point g_nextSweep{};

struct HostAppend {
    Net::NotebookAppendAnswerPayload answer{};
    bool owes = false;
};
coop::roster_ledger::PerSlotState<HostAppend> g_appendHosts;
std::unordered_map<std::wstring, std::wstring> g_spentSheets;  // exact sheet key -> destination key
uint32_t g_receiptWorld = 0;
void* g_receiptSave = nullptr;

void SyncReceiptScope() {
    const uint32_t world = ue_wrap::world_identity::Generation();
    void* const save = Inv::ResolveSaveSlot();
    if (world == g_receiptWorld && save == g_receiptSave) return;
    g_receiptWorld = world;
    g_receiptSave = save;
    g_spentSheets.clear();
}

// Is the object in the player's hand (the verb's holdObject parameter) a torn sheet?
void* ReadSheet(const sg::Call& c) {
    static ue_wrap::reflection::ParamOffset offset{L"holdObject"};
    const int32_t off = offset.Of(c.function);
    if (off < 0 || !c.locals) return nullptr;
    void* actor = *reinterpret_cast<void* const*>(c.locals + off);
    return N::IsNotebookSheet(actor) ? actor : nullptr;
}

void ShowBusy(const std::wstring& key, uint8_t holder) {
    Clock::time_point& nextNotice = g_noticeAt[key];
    if (Clock::now() < nextNotice) return;
    nextNotice = Clock::now() + std::chrono::seconds(3);
    if (holder < Net::kMaxPeers)
        coop::peer_action_feed::AnnounceDirect(holder, coop::peer_action_feed::Action::UsingDevice, L"the notebook");
    if (void* local = coop::players::Registry::Get().Local()) coop::prop_sound::PlayDenyClick(local);
    UE_LOGI("notebook_sync: a page was not added to notebook '%ls' (holder=%u)", key.c_str(),
            static_cast<unsigned>(holder));
}

void RequestAppend(Net::Session& session, void* sheet, const std::wstring& key) {
    if (g_append.id || !session.connected() || coop::hand_item::LocalHandActor() != sheet) return;
    Wire::Request request;
    request.notebook = key;
    request.sheet = Inv::ReadHeldItemKey();
    if (!N::ReadPages(sheet, request.pages)) return;
    const auto bytes = Wire::Pack(request);
    const std::wstring item = Inv::ReadHeldItemName();
    if (bytes.empty() || item.empty() || item == L"None") {
        ShowBusy(key, Wire::kFree);
        return;
    }
    coop::hand_item::AnnounceHeldNow(session, coop::players::Registry::Get().Local(), sheet);
    if (++g_nextAppend == 0) ++g_nextAppend;
    if (!coop::blob_chunks::SendBlobToSlot(&session, 0, Net::ReliableKind::NotebookAppendIntent,
                                         g_nextAppend, bytes)) return;
    g_append = {g_nextAppend, key, request.sheet, ue_wrap::reflection::ClassNameOf(sheet), item,
                Clock::now() + kAppendWait};
}

sg::Verdict OnUsedPre(const sg::Call& c) {
    g_used.Reset();
    auto* s = Session();
    void* sheet = s ? ReadSheet(c) : nullptr;
    if (!sheet) return sg::Verdict::Run;
    const std::wstring key = PR::GetKeyString(c.object);
    const bool appendAllowed = N::CanAddPages(c.object) && N::CanTransferPages(sheet);
    if (s->role() == Net::Role::Client) {
        if (appendAllowed) RequestAppend(*s, sheet, key);
        return sg::Verdict::Cancel;
    }
    if (!appendAllowed) return sg::Verdict::Run;
    const std::wstring claim = DS::ClassifyDeviceActorClaimKey(c.object);
    const uint8_t holder = claim.empty() ? Wire::kFree : coop::device_occupancy::HolderOf(claim.c_str());
    if (holder != Wire::kFree) {
        ShowBusy(key, holder);
        return sg::Verdict::Cancel;
    }
    std::vector<std::wstring> pages;
    if (!N::ReadPages(c.object, pages)) return sg::Verdict::Run;
    g_used.Set(c.object);
    g_usedPagesBefore = pages.size();
    return sg::Verdict::Run;
}

void OnUsedPost(const sg::Call&) {
    void* notebook = g_used.Get();
    g_used.Reset();
    auto* s = Session();
    std::vector<std::wstring> pages;
    if (!notebook || !s || !N::ReadPages(notebook, pages) || pages.size() <= g_usedPagesBefore) return;
    const std::wstring key = ue_wrap::prop::GetKeyString(notebook);
    if (key.empty() || key == L"None") return;
    coop::prop_save_data::Publish(s, notebook, key);
}

bool AppendFits(void* notebook, const Wire::Request& request) {
    // The native getData stores `text` as one FString array. Each additional page appends its
    // length and UTF-16 units to that record. Leave its identity and other fields exactly as read.
    ue_wrap::save_record::SaveRecord rec;
    if (!ue_wrap::save_record::CaptureRecord(notebook, rec)) return false;
    size_t length = 2 + request.notebook.size() + coop::props::prop_record_wire::RecordBytes(rec);
    for (const auto& page : request.pages) length += 4 + 2 * page.size();
    return length <= coop::disc_record::MaxBodyBytes();
}

bool ApplyAppend(Net::Session& session, uint8_t slot, const Wire::Request& request, uint8_t& holder) {
    SyncReceiptScope();
    const auto spent = g_spentSheets.find(request.sheet);
    if (spent != g_spentSheets.end()) return spent->second == request.notebook;  // answer a retry without appending twice
    void* notebook = coop::prop_key_index::Find(request.notebook);
    if (!N::CanAddPages(notebook)) return false;
    const std::wstring claim = DS::ClassifyDeviceActorClaimKey(notebook);
    if (claim.empty()) return false;
    holder = coop::device_occupancy::HolderOf(claim.c_str());
    if (holder != Wire::kFree || !coop::element::IntentTarget::ForClientIntent(session, slot, kAppendReachUU)
                                       .Authorize(notebook)) return false;
    coop::hand_item::ApplyOwedNow(session, slot);
    if (!coop::hand_item::HeldClassIs(slot, kSheetClass) || coop::prop_key_index::Find(request.sheet)) return false;
    std::vector<std::wstring> current, updated;
    if (!N::ReadPages(notebook, current) || !Wire::MergePages(holder, current, request.pages, updated) ||
        !AppendFits(notebook, request) || !N::WritePages(notebook, updated)) return false;
    // The requester's canonical record must queue ahead of its receipt and any later claim grant.
    if (!coop::prop_save_data::PublishToSlot(&session, slot, notebook, request.notebook)) {
        if (!N::WritePages(notebook, current))
            UE_LOGW("notebook_sync: could not roll back an unsent append for '%ls'", request.notebook.c_str());
        return false;
    }
    g_spentSheets.emplace(request.sheet, request.notebook);
    for (uint8_t peer = 1; peer < Net::kMaxPeers; ++peer)
        if (peer != slot && session.IsSlotWorldReady(peer))
            coop::prop_save_data::PublishToSlot(&session, peer, notebook, request.notebook);
    UE_LOGI("notebook_sync: HOST appended %zu page(s) to notebook '%ls' from sheet '%ls' slot=%u",
            request.pages.size(), request.notebook.c_str(), request.sheet.c_str(), static_cast<unsigned>(slot));
    return true;
}

void SendAppendAnswer(Net::Session& session, uint8_t slot, HostAppend& state) {
    state.owes = !session.SendReliableToSlot(slot, Net::ReliableKind::NotebookAppendAnswer,
                                             &state.answer, sizeof(state.answer));
}

// device_occupancy asks this each tick the local claim's release is due. The state of the claim is not
// reset here: ClaimEnded is told when the claim is over, by whatever route.
bool DeferredCloseNeedsSend(const wchar_t* key) {
    if (!g_edit.closing || g_edit.before.claim != key) return false;
    if (Clock::now() < g_edit.deadline) return true;
    UE_LOGW("notebook_sync: deferred close for '%ls' expired before publishing", g_edit.before.key.c_str());
    return false;
}

bool ReleaseHold(const wchar_t* key) {
    if (DeferredCloseNeedsSend(key)) return true;
    if (!g_flight.closing || g_flight.claim != key) return false;
    if (g_flight.unacked > 0 && Clock::now() < g_flight.deadline) {
        ++g_stats.releaseWaits;
        return true;
    }
    if (g_flight.unacked > 0) {
        ++g_stats.releasedByBound;
        UE_LOGW("notebook_sync: the host did not answer the close of '%ls' in %lld s -- releasing its claim anyway",
                key, static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(kAckBound).count()));
    }
    return false;
}

// device_occupancy tells this when the local claim `key` is over: released, lost, the world gone, the
// session ended. Everything kept for that claim goes, so the next claim of the notebook starts fresh.
void ClaimEnded(const wchar_t* key) {
    if (g_edit.before.claim == key) g_edit = {};
    if (g_pubClaim == key) g_pubClaim.clear();
    if (g_flight.claim == key) g_flight = Flight{};
    if (g_base.claim == key) {
        g_base = Baseline{};
        g_nextPublish = {};
    }
}

// The editor shows a page loaded when it opened. A record applied to the notebook under it leaves the box
// stale, and the box would write that page back at the next commit or quit, so the widget's own page load
// (init) runs again once the apply is done, and the lane measures later edits from what was applied. It runs
// only before this peer's first publish of the claim, so nothing this peer typed has left it yet; what the
// box holds uncommitted at that instant is dropped, and the window is the round trip after the grant.
void ReloadAfterApply(const std::wstring& key) {
    ue_wrap::game_thread::Post([key] {
        void* notebook = coop::prop_key_index::Find(key);
        void* local = coop::players::Registry::Get().Local();
        void* widget = local ? DS::ReadActiveInterface(local) : nullptr;
        if (!notebook || N::NotebookOf(widget) != notebook) return;
        const std::wstring claim = DS::ClassifyDeviceActorClaimKey(notebook);
        if (claim.empty() || g_pubClaim == claim) return;   // its own publish stands, not the applied page
        if (!N::ReloadEditor(widget)) {
            // The record is on `text` and the box still shows the old page: the next commit would write it
            // back. Said once so a run shows it.
            static bool said = false;
            if (!said) {
                said = true;
                UE_LOGW("notebook_sync: the editor's box could not be reloaded after a record for '%ls' applied "
                        "(said once)", key.c_str());
            }
            return;
        }
        if (g_base.key == key && g_edit.before.key != key) N::ReadPages(notebook, g_base.pages);
    });
}

// The apply gate: a peer that holds the notebook's claim and has published it in this claim applies no
// record for it. Its own edit is the newer state; a record that comes back is the host's answer to one
// of its publishes, or older. Before its first publish it has nothing newer to protect, and a record
// the host sent before the grant (the previous editor's close, overtaken by the grant) applies, with
// the editor's box reloaded from it. Asked more than once for a record that fails to apply, it is safe: the
// count moves only on the branch that drops the record, and a repeated reload is a repeated page load.
bool ApplyGate(void* actor) {
    const std::wstring claim = DS::ClassifyDeviceActorClaimKey(actor);
    if (claim.empty() || !coop::device_occupancy::LocalHolds(claim.c_str())) return true;
    if (g_pubClaim != claim) {
        const std::wstring key = PR::GetKeyString(actor);
        if (g_edit.before.key == key) g_edit.canonicalIncoming = true;
        ReloadAfterApply(key);
        return true;
    }
    if (g_flight.unacked > 0 && g_flight.key == ue_wrap::prop::GetKeyString(actor)) --g_flight.unacked;
    return false;
}

void PublishDeferredEdit(Net::Session& session, Clock::time_point now) {
    if (g_edit.before.key.empty() || !ClaimGranted(g_edit.before.claim) || AwaitsCanonicalPages(g_edit.before.key)) return;
    const auto& before = g_edit.before;
    void* notebook = coop::prop_key_index::Find(before.key);
    if (!notebook) return;
    std::vector<std::wstring> current, rebased;
    if (!N::ReadPages(notebook, current)) return;
    if (g_edit.canonicalIncoming) {
        if (!Wire::RebaseEditorPages(before.pages, g_edit.edited, current, rebased)) {
            UE_LOGW("notebook_sync: could not rebase deferred edit for '%ls' on newer pages", before.key.c_str());
            g_edit = {};
            return;
        }
    } else {
        rebased = g_edit.edited;
    }
    const bool changed = g_edit.canonicalIncoming ? rebased != current : rebased != before.pages;
    if (changed) {
        if ((rebased != current && !N::WritePages(notebook, rebased)) ||
            !PublishRecord(&session, notebook, before.key, before.claim)) return;
        if (!g_edit.closing) {
            void* local = coop::players::Registry::Get().Local();
            void* widget = local ? DS::ReadActiveInterface(local) : nullptr;
            if (N::NotebookOf(widget) == notebook) N::ReloadEditor(widget);
        }
        g_nextPublish = now + kPublishEvery;
    }
    if (g_base.key == before.key) g_base.pages = std::move(rebased);
    if (g_edit.closing) MarkClosing(before.claim);
    g_edit = {};
}

}  // namespace

void Install(coop::net::Session* session) {
    g_session.store(session, std::memory_order_release);
    if (!g_commitWatched) g_commitWatched = sg::WatchName(kNotebookCommit, 0, &OnCommitPre, &OnCommitPost);
    if (!g_initWatched) g_initWatched = sg::WatchName(kNotebookInit, 0, nullptr, &OnInitPost);
    if (!g_quitWatched) g_quitWatched = sg::WatchName(kNotebookQuit, 0, &OnQuitPre, &OnQuitPost);
    if (!g_usedWatched) g_usedWatched = sg::WatchName(kNotebookUsedOn, 1, &OnUsedPre, &OnUsedPost);
    if (!g_registered) {
        g_registered = true;
        coop::prop_record_gates::RegisterIntentGate(L"prop_notebook_C", &AcceptsClientRecord);
        coop::prop_record_gates::RegisterApplyGate(L"prop_notebook_C", &ApplyGate);
        coop::device_occupancy::RegisterReleaseHold(&ReleaseHold, &DeferredCloseNeedsSend);
        coop::device_occupancy::RegisterClaimEnded(&ClaimEnded);
        coop::roster_ledger::SubscribeSlotReplaced([](int slot, const auto&, const auto&) {
            if (slot > 0 && slot < Net::kMaxPeers) g_appendChunks.ClearSlot(static_cast<uint8_t>(slot));
        });
    }
}

bool AcceptsClientRecord(void* actor, uint8_t senderSlot) {
    const std::wstring claim = DS::ClassifyDeviceActorClaimKey(actor);
    if (claim.empty()) return true;   // no identity to hold: nothing for the claim to say
    const uint8_t holder = coop::device_occupancy::HolderOf(claim.c_str());
    if (holder == senderSlot) { ++g_stats.acceptedHeld; return true; }
    const std::wstring key = PR::GetKeyString(actor);
    if (coop::prop_save_data::AwaitsRecordFrom(key, senderSlot) ||
        (holder == Wire::kFree && N::IsNotebookSheet(actor))) {
        ++g_stats.acceptedFree;
        return true;
    }
    ++g_stats.refused;
    UE_LOGW("notebook_sync: record for notebook '%ls' from slot %u refused (holder=%u)",
            key.c_str(), static_cast<unsigned>(senderSlot),
            static_cast<unsigned>(holder));
    return false;
}

void OnAppendChunk(Net::Session& session, const Net::BlobChunkPayload& chunk, uint8_t slot) {
    if (session.role() != Net::Role::Host || slot == 0 || slot >= Net::kMaxPeers ||
        !session.IsSlotWorldReady(slot) || chunk.blobSeq == 0) return;
    auto& state = g_appendHosts[slot];
    if (chunk.blobSeq < state.answer.requestId) return;
    if (chunk.blobSeq == state.answer.requestId) {
        if (chunk.chunkIdx == 0) SendAppendAnswer(session, slot, state);
        return;
    }
    std::vector<uint8_t> bytes;
    if (!g_appendChunks.OnChunk(chunk, slot, bytes)) return;
    Wire::Request request;
    uint8_t holder = Wire::kFree;
    const bool accepted = Wire::Parse(bytes, request) && ApplyAppend(session, slot, request, holder);
    if (!accepted)
        UE_LOGI("notebook_sync: HOST refused append to notebook '%ls' slot=%u (holder=%u)",
                request.notebook.c_str(), static_cast<unsigned>(slot), static_cast<unsigned>(holder));
    state.answer = {chunk.blobSeq, static_cast<uint8_t>(accepted), holder, {}};
    SendAppendAnswer(session, slot, state);
}

void OnAppendAnswer(Net::Session& session, const Net::NotebookAppendAnswerPayload& answer) {
    if (session.role() != Net::Role::Client || !g_append.id || answer.requestId != g_append.id ||
        answer.accepted > 1 || (answer.holder != Wire::kFree && answer.holder >= Net::kMaxPeers)) return;
    PendingAppend pending = std::move(g_append);
    g_append = {};
    if (!answer.accepted) {
        ShowBusy(pending.notebook, answer.holder);
        return;
    }
    void* held = coop::hand_item::LocalHandActor();
    const bool exactHand = N::IsNotebookSheet(held) && ue_wrap::reflection::ClassNameOf(held) == pending.cls &&
                           Inv::ReadHeldItemKey() == pending.sheet && Inv::ReadHeldItemName() == pending.item;
    const bool consumed = exactHand ? ue_wrap::engine::DestroyActor(held)
                                   : Inv::ConsumeStoredProp(pending.sheet, pending.cls, pending.item);
    if (!consumed) {
        UE_LOGW("notebook_sync: accepted sheet '%ls' is absent from the hand and personal inventory",
                pending.sheet.c_str());
        return;
    }
    N::PlayAppendSound(coop::players::Registry::Get().Local());
    coop::player_inventory_sync::SendProfileNow(&session);
    UE_LOGI("notebook_sync: CLIENT consumed accepted sheet '%ls'", pending.sheet.c_str());
}

void Tick() {
    auto* s = Session();
    if (!s) return;
    const auto now = Clock::now();
    if (s->role() == Net::Role::Host) {
        for (uint8_t slot = 1; slot < Net::kMaxPeers; ++slot) {
            auto& state = g_appendHosts[slot];
            if (state.owes && s->IsSlotWorldReady(slot)) SendAppendAnswer(*s, slot, state);
        }
        if (now >= g_nextSweep && !g_appendChunks.Idle()) {
            g_nextSweep = now + std::chrono::seconds(1);
            g_appendChunks.Sweep(now, kChunkTtl);
        }
    } else {
        if (g_append.id && now >= g_append.deadline) {
            UE_LOGW("notebook_sync: timed out waiting for the host's append decision; kept sheet '%ls'",
                    g_append.sheet.c_str());
            g_append = {};
        }
        PublishDeferredEdit(*s, now);
    }
}

namespace dev {

bool BaselineTaken(void* notebook) {
    const std::wstring key = ue_wrap::prop::GetKeyString(notebook);
    return !key.empty() && g_base.key == key;
}

Stats StatsNow() { return g_stats; }

}  // namespace dev

void OnDisconnect(bool hostWorldContinues) {
    g_session.store(nullptr, std::memory_order_release);
    g_nextPublish = {};
    g_base = Baseline{};
    g_edit = {};
    g_flight = Flight{};
    g_pubClaim.clear();
    g_closing.Reset();
    g_used.Reset();
    g_noticeAt.clear();
    g_append = {};
    g_nextAppend = 0;
    g_appendChunks.Clear();
    g_nextSweep = {};
    for (int slot = 0; slot < g_appendHosts.size(); ++slot) g_appendHosts[slot] = {};
    if (!hostWorldContinues) {
        g_spentSheets.clear();
        g_receiptWorld = 0;
        g_receiptSave = nullptr;
    }
    g_stats = dev::Stats{};
}

}  // namespace coop::notebook_sync
