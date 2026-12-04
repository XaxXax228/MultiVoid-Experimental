#include "harness/autotest.h"
#include "disc_drills.h"
#include "coop/config/config.h"
#include "coop/element/registry.h"
#include "coop/session/rig_verdict.h"
#include "coop/text/utf8_codec.h"
#include "coop/world/event_fire_sync.h"
#include "coop/world/treehouse_sync.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/reflection.h"

#include <algorithm>
#include <iomanip>
#include <sstream>

namespace harness::autotest {
namespace {
namespace T = coop::treehouse_sync;
namespace PS = peer_signal;
namespace RV = coop::rig_verdict;
namespace EL = coop::element;
namespace R = ue_wrap::reflection;
constexpr const char* tag = "treehouse";
struct Reading { T::View view{}; unsigned arrows[2]{}; int spawners = -1; };
bool Read(Reading& r) {
    bool ok = false;
    disc_drill::OnGameThread([&] {
        if (!T::Inspect(r.view, &r.spawners)) return;
        ok = T::ArrowIds(r.arrows);
    });
    return ok;
}
std::string Text(const Reading& r) {
    return T::Describe(r.view) + " " + std::to_string(r.arrows[0]) + " " + std::to_string(r.arrows[1]);
}
// Compare the actual actors behind the element IDs, including the save key of each spawned item.
bool ItemIdentity(unsigned id, std::string& name, std::string& key) {
    auto* e = EL::Registry::Get().Get(id);
    if (!e || e->GetType() != EL::ElementType::Prop ||
        !R::IsLiveByIndex(e->GetActor(), e->GetInternalIdx())) return false;
    void* actor = e->GetActor();
    name = coop::text::ToUtf8Exact(R::ToString(R::NameOf(R::ClassOf(actor))));
    key = coop::text::ToUtf8Exact(ue_wrap::prop::GetKeyString(actor));
    return !name.empty() && !key.empty();
}
bool CheckItems(const std::string& message) {
    if (message == "empty") return true;
    bool ok = false;
    disc_drill::OnGameThread([&] {
        std::istringstream in(message);
        unsigned id;
        std::string expectedName, expectedKey, name, key;
        while (in >> id >> std::quoted(expectedName) >> std::quoted(expectedKey)) {
            if (!ItemIdentity(id, name, key) || name != expectedName || key != expectedKey) return;
            in >> std::ws;
            if (in.eof()) { ok = true; return; }
        }
    });
    return ok;
}
}

DWORD WINAPI TreehouseThread(LPVOID) {
    if (!PS::Begin(tag)) return 0;
    const bool host = !IsClientRole();
    const bool rejoin = !host && coop::config::ReadEnv("VOTVCOOP_TREEHOUSE_REJOIN") == "1";
    if (!(host ? disc_drill::HostWorldUp() : disc_drill::ClientJoined())) return 0;
    Reading r{};
    if (rejoin) {
        std::string expect;
        PS::Mark("house_new_client");
        if (!PS::AwaitText("house_last", expect, 30)) return 0;
        const bool match = PS::WaitFor("restored house and two original arrow eids", 90, [&] { return Read(r) && Text(r)==expect; }, false);
        PS::Mark("house_rejoined", match ? expect : Text(r) + " MISMATCH");
        return 0;
    }
    if (!PS::WaitFor("readable fresh treehouse stage",45,[&] { return Read(r) && r.view.stage == 0; },false)) {
        RV::Say(tag, RV::Outcome::Invalid, "fresh stage unavailable: stage=%d visuals=%u collision=%u spawners=%d arrows=%u/%u",
            r.view.stage,r.view.visuals,r.view.collision,r.spawners,r.arrows[0],r.arrows[1]); return 0;
    }
    if (!host) PS::Mark("house_ready");
    else if (!PS::Await("house_ready", 240)) return 0;
    unsigned passed = 0;
    for (int i = 1; i <= 6; ++i) {
        const auto base = "house_" + std::to_string(i);
        std::string target, items;
        if (host) {
            std::wstring row = L"treehouse_" + std::to_wstring(i - 1);
            if (!coop::event_fire_sync::HostFire(coop::event_fire_sync::FireKind::RunEvent, row, L"None")) return 0;
            // The native build can postpone while observed. Wait for the actual mesh group's visibility.
            bool settled = PS::WaitFor("native treehouse transition", 90, [&] {
                return Read(r) && r.view.stage == i && ((r.view.visuals >> 8) & 63u) == (1u << (i-1)) &&
                       EL::Registry::IsAllowedHostAllocatedEid(r.arrows[0]) && EL::Registry::IsAllowedHostAllocatedEid(r.arrows[1]);
            }, false);
            target = Text(r);
            std::vector<uint32_t> ids;
            unsigned missing = 0;
            size_t observed = 0;
            std::string previous;
            // Visuals can settle a tick before FinishSpawningActor assigns the last item's EID.
            // Require two complete readings; a missing actor dropping out cannot reduce the target count.
            const bool bound = PS::WaitFor("all original treehouse props bound on host", 15, [&] {
                bool ready = false;
                items.clear();
                disc_drill::OnGameThread([&] {
                    if (!T::OwnedPropIds(ids, missing)) return;
                    observed = (std::max)(observed, ids.size() + missing);
                    if (missing || ids.size() != observed) return;
                    std::ostringstream out;
                    for (const auto id : ids) {
                        std::string name, key;
                        if (!ItemIdentity(id, name, key)) return;
                        out << id << ' ' << std::quoted(name) << ' ' << std::quoted(key) << ' ';
                    }
                    items = ids.empty() ? "empty" : out.str();
                    ready = items == previous;
                });
                previous = items;
                return ready;
            }, false);
            PS::Mark((base+"_state").c_str(), target);
            PS::Mark((base+"_items").c_str(), items.empty() ? "empty" : items);
            std::string peer;
            if (!PS::AwaitText((base+"_peer").c_str(), peer, 120)) return 0;
            const bool match = settled && bound && missing == 0 && peer == target;
            UE_LOGI("treehouse: stage=%d %s host=%s client=%s spawners=%d boundProps=%zu unboundProps=%u",
                    i, match ? "PASS" : "UNCONFIRMED", target.c_str(), peer.c_str(), r.spawners, ids.size(), missing);
            passed += match;
        } else {
            if (!PS::AwaitText((base+"_state").c_str(), target, 140) || !PS::AwaitText((base+"_items").c_str(), items, 10)) return 0;
            const bool match = PS::WaitFor("treehouse mesh, collision, campfire and props", 45, [&] {
                return Read(r) && Text(r) == target && CheckItems(items);
            }, false);
            PS::Mark((base+"_peer").c_str(), match ? target : Text(r) + " MISMATCH");
        }
    }
    if (!host) { UE_LOGI("treehouse: client finished six stages"); return 0; }
    const std::string last = Text(r);
    if (!PS::Await("house_new_client", 300)) return 0;
    PS::Mark("house_last",last);
    std::string remote;
    if (!PS::AwaitText("house_rejoined", remote, 300)) return 0;
    RV::Say(tag, passed == 6 && remote == last ? RV::Outcome::Pass : RV::Outcome::Fail,
            "%u/6 stages; rejoined=%s expected=%s", passed, remote.c_str(), last.c_str());
    return 0;
}
}
