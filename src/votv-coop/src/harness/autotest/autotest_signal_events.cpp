// Two-peer readback of the actual saveSlot.forceObjects array after each story row.
#include "harness/autotest.h"
#include "disc_drills.h"
#include "coop/session/rig_verdict.h"
#include "coop/dev/signal_window_drill.h"
#include "coop/world/event_active_sync.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/fname_utils.h"
#include "coop/config/config.h"
#include "ue_wrap/engine/save_capture.h"
#include "coop/world/event_fire_sync.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/desk/saved_signals.h"
#include "ue_wrap/world/world_singleton.h"

#include <algorithm>
#include <string>
#include <vector>

namespace harness::autotest {
namespace {
namespace R = ue_wrap::reflection;
namespace PS = peer_signal;
namespace EF = coop::event_fire_sync;
namespace RV = coop::rig_verdict;

struct Names { R::FName* data; int32_t num, max; };
constexpr const char* kTag = "forced-signals";
struct Row { const char* event; const char* expected; };
constexpr Row kRows[] = {
    {"looker_0-1", "looker_sky"}, {"looker_1-1", "looker_window"}, {"looker_2-1", "looker_vent"},
    {"looker_3-1", "looker_locker"}, {"looker_4-1", "looker_behind"},
    {"arirSignal", "wh"}, {"arirSpk", "arirstalk"}, {"picSignal", "cringComp"}, {"peace", "peace"},
    {"arirSat_0", "arirSat_0"}, {"arirSat_1", "arirSat_1"}, {"arirSat_2", "arirSat_2"}, {"piramid_sig", "piramid"}
};

bool ReadNow(std::vector<std::string>& result, const wchar_t* property = L"forceObjects") {
    void* gm = ue_wrap::world_singleton::Gamemode();
    if (!gm) return false;
    const int ss = R::FindPropertyOffset(R::ClassOf(gm), L"saveSlot");
    if (ss < 0) return false;
    void* slot = *reinterpret_cast<void**>(static_cast<uint8_t*>(gm) + ss);
    if (!slot || !R::IsLive(slot)) return false;
    const int field = R::FindPropertyOffset(R::ClassOf(slot), property);
    if (field < 0) return false;
    const auto& a = *reinterpret_cast<const Names*>(static_cast<uint8_t*>(slot) + field);
    if (a.num < 0 || a.num > 1024 || a.num > a.max || (a.num && !a.data)) return false;
    result.clear();
    for (int i = 0; i < a.num; ++i) {
        const auto name = R::ToString(a.data[i]);
        result.emplace_back(name.begin(), name.end());
    }
    return true;
}

bool Read(std::vector<std::string>& result) {
    bool ok = false;
    disc_drill::OnGameThread([&] { ok = ReadNow(result); });
    return ok;
}

unsigned g_windowEdges = 0;  // game thread
bool g_windowConsumed = false;
constexpr const char* kWindowTag = "signal-window";

void FireWindowEdge(bool before) {
    if (coop::config::ReadEnv("VOTVCOOP_RUN_SIGNAL_WINDOW") != "1") return;
    std::vector<std::string> old, now;
    void* gm = ue_wrap::world_singleton::Gamemode();
    if (!gm || !ReadNow(old)) return;
    const int off = R::FindPropertyOffset(R::ClassOf(gm), L"eventer");
    if (off < 0) return;
    void* actor = *reinterpret_cast<void**>(static_cast<uint8_t*>(gm) + off);
    void* fn = actor && R::IsLive(actor) ? R::FindFunction(R::ClassOf(actor), L"runEvent") : nullptr;
    if (!fn) return;
    ue_wrap::ParamFrame frame(fn);
    const uint64_t occurrence = coop::event_active_sync::NextOccurrence();
    if (!frame.Set<R::FName>(L"event", ue_wrap::fname_utils::StringToFName(L"looker_0-1")) ||
        !frame.Set<R::FName>(L"special", R::FName{}) || !ue_wrap::Call(actor, frame)) return;
    if (coop::event_active_sync::NextOccurrence() != occurrence + 1 || !ReadNow(now) ||
        now.size() != old.size() + 1 || !std::equal(old.begin(), old.end(), now.begin()) ||
        now.back() != "looker_sky") return;
    ++g_windowEdges;
    UE_LOGI("signal-window: %s capture, native occurrence %llu, queue %zu -> %zu",
            before ? "before" : "after", static_cast<unsigned long long>(occurrence), old.size(), now.size());
    if (before) return;

    // A third append, save and delete all happen after the blob capture but before any saved-row
    // observer tick. Its checkpoint must reflect the native consumption and unique-signal flag.
    namespace SS = ue_wrap::saved_signals;
    if (!SS::EnsureResolved()) return;
    const int32_t savedCount = SS::Count();
    std::vector<std::string> forced, specials;
    if (savedCount < 0 ||
        !frame.Set<R::FName>(L"event", ue_wrap::fname_utils::StringToFName(L"arirSat_0")) ||
        !ue_wrap::Call(actor, frame) || !ReadNow(forced) || forced.size() != now.size() + 1 ||
        forced.back() != "arirSat_0") return;
    ue_wrap::signal_dynamic::Row signal{};
    signal.name = L"Story join window fixture";
    signal.signal = L"arirSat_0";
    signal.size = signal.decoded = 1.f;
    if (SS::ApplySaveSignal(signal).result != ue_wrap::RowApplyResult::Applied ||
        SS::Count() != savedCount + 1 || !SS::DeleteSignal(savedCount) || SS::Count() != savedCount ||
        !ReadNow(forced) || forced != now || !ReadNow(specials, L"specials") ||
        std::find(specials.begin(), specials.end(), "arirSat_0") == specials.end()) return;
    g_windowConsumed = true;
    UE_LOGI("signal-window: arirSat_0 appended, consumed and deleted after capture; specials retained it");
}

std::string Text(const std::vector<std::string>& names) {
    std::string text = "forceObjects";
    for (const auto& name : names) text += "|" + name;
    return text;
}

bool ReadWindow(std::string& text) {
    bool ok = false;
    disc_drill::OnGameThread([&] {
        std::vector<std::string> forced, specials;
        if (!ReadNow(forced) || !ReadNow(specials, L"specials")) return;
        text = Text(forced) + " / specials";
        for (const auto& name : specials) text += "|" + name;
        ok = true;
    });
    return ok;
}
}

DWORD WINAPI SignalEventsThread(LPVOID) {
    const bool window = (coop::config::ReadEnv("VOTVCOOP_RUN_SIGNAL_WINDOW") == "1");
    if (!PS::Begin(window ? kWindowTag : kTag)) return 0;
    const bool host = !IsClientRole();
    if (!(host ? disc_drill::HostWorldUp() : disc_drill::ClientJoined())) return 0;
    std::vector<std::string> before;
    if (!Read(before)) { RV::Say(kTag, RV::Outcome::Invalid, "save array unreadable"); return 0; }
    if (window) {
        std::string expected, actual;
        if (host) {
            unsigned edges = 0;
            bool consumed = false;
            if (!PS::WaitFor("live capture around two native fires", 240, [&] {
                disc_drill::OnGameThread([&] { edges = g_windowEdges; consumed = g_windowConsumed; });
                return edges >= 2;
            })) return 0;
            if (!consumed || !ReadWindow(expected)) {
                RV::Say(kWindowTag, RV::Outcome::Invalid, "host could not stage the native append/save/delete window");
                return 0;
            }
            PS::Mark("window_expected", expected);
            if (!PS::AwaitText("window_actual", actual, 240)) return 0;
            RV::Say(kWindowTag, edges == 2 && actual == expected ? RV::Outcome::Pass : RV::Outcome::Fail,
                    "one append on each side of capture plus a net-zero saved-row change: host=%s client=%s",
                    expected.c_str(), actual.c_str());
        } else {
            if (!PS::AwaitText("window_expected", expected, 240)) return 0;
            PS::WaitFor("post-capture signal state", 10, [&] { return ReadWindow(actual) && actual == expected; }, false);
            Sleep(1500);  // allow the paced replay queue to drain before the final readback
            PS::Mark("window_actual", ReadWindow(actual) ? actual : "unreadable");
        }
        return 0;
    }
    const std::string restored = coop::config::ReadEnv("VOTVCOOP_SIGNAL_RESTORE");
    if (!restored.empty()) {
        const std::string local = Text(before);
        if (!host) PS::Mark("restored_queue", local);
        else {
            std::string remote;
            if (!PS::AwaitText("restored_queue", remote, 240)) return 0;
            RV::Say("signal-reload", local == restored && remote == restored ? RV::Outcome::Pass : RV::Outcome::Fail,
                    "after cold save load: host=%s client=%s expected=%s", local.c_str(), remote.c_str(), restored.c_str());
        }
        return 0;
    }
    if (!host) PS::Mark("signal_ready", Text(before));
    else {
        std::string initial;
        if (!PS::AwaitText("signal_ready", initial, 240)) return 0;
        if (initial != Text(before)) { RV::Say(kTag, RV::Outcome::Fail, "initial arrays differ"); return 0; }
    }
    unsigned passed = 0;
    for (const auto& row : kRows) {
        const std::string step(row.event), result = step + "_result";
        if (host) {
            if (!EF::HostFire(EF::FireKind::RunEvent, std::wstring(step.begin(), step.end()), L"None")) {
                RV::Say(kTag, RV::Outcome::Invalid, "could not submit %s", row.event); return 0;
            }
            PS::Mark(step.c_str());
        } else if (!PS::Await(step.c_str(), 60)) return 0;
        std::vector<std::string> after;
        const bool grew = PS::WaitFor("save array append", 5, [&] { return Read(after) && after.size() > before.size(); }, false);
        if (!host) PS::Mark(result.c_str(), Text(after));
        else {
            std::string remote;
            if (!PS::AwaitText(result.c_str(), remote, 20)) return 0;
            const bool exact = grew && after.size() == before.size() + 1 &&
                std::equal(before.begin(), before.end(), after.begin()) && remote == Text(after) &&
                after.back() == row.expected;
            UE_LOGI("forced-signals: row=%s %s host=%s client=%s", row.event, exact ? "PASS" : "UNCONFIRMED",
                    Text(after).c_str(), remote.c_str());
            if (exact) ++passed;
        }
        before = std::move(after);
    }
    const std::string scratch = coop::config::ReadEnv("VOTVCOOP_SIGNAL_CAPTURE");
    if (host && scratch.size() == 40 && scratch.rfind("s_MVExp_", 0) == 0 &&
        scratch.find_first_not_of("0123456789abcdef", 8) == std::string::npos) {
        bool saved = false;
        disc_drill::OnGameThread([&] {
            saved = ue_wrap::save_capture::CaptureLiveWorldToScratchSlot(std::wstring(scratch.begin(), scratch.end()));
        });
        if (!saved) { RV::Say(kTag, RV::Outcome::Invalid, "could not save scratch slot"); return 0; }
        PS::Mark("captured_queue", Text(before));
    }
    if (host) RV::Say(kTag, passed == std::size(kRows) ? RV::Outcome::Pass : RV::Outcome::Fail,
                      "%u/%zu rows appended one identical entry on both peers; see each row", passed, std::size(kRows));
    return 0;
}
}  // namespace harness::autotest

void coop::dev::signal_window_drill::FireAtCapture(bool before) {
    harness::autotest::FireWindowEdge(before);
}
