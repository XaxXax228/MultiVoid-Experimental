#include "harness/autotest.h"
#include "disc_drills.h"
#include "coop/session/rig_verdict.h"
#include "coop/world/event_fire_sync.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/field_io.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/desk/dish.h"
#include "ue_wrap/devices/serverbox.h"
#include "ue_wrap/engine/world_identity.h"

#include <array>

namespace harness::autotest {
namespace {
namespace SB = ue_wrap::serverbox;
namespace R = ue_wrap::reflection;
namespace W = ue_wrap::world_identity;
namespace PS = peer_signal;
namespace RV = coop::rig_verdict;
namespace SG = ue_wrap::script_gate;
UE_FACT_FN(kRowStoryBreak, "story_servers_drill", L"serverBox_C", L"breakServer", Declared);
constexpr char kTag[] = "story-servers";
// trigger_breakDish reads gamemode.dishs[configured index - 1].server.
constexpr std::array<int,3> kIndices{16,17,20};
struct State { unsigned broken = 0; std::string row; };
bool g_trace = false;
SG::Verdict BreakPre(const SG::Call& call) {
    if (!g_trace) return SG::Verdict::Run;
    int32_t upgrades=-1;
    SB::ReadUpgrades(call.object,upgrades);
    static R::InstanceOffset floppyData(L"floppydata");
    const auto off=floppyData.Of(call.object);
    int shields=-1;
    if (off>=0) {
        shields=0;
        for (const auto& line : ue_wrap::field_io::ReadFStringArrayField(call.object,off))
            if (line.find(L"$srv")!=std::wstring::npos) ++shields;
    }
    UE_LOGI("story-servers: native breakServer entered server=%d name='%ls' upgrades=%d srvEntries=%d caller='%ls'",
        SB::IndexOf(call.object),SB::ReadName(call.object).c_str(),upgrades,shields,
        call.callerObject ? R::ToString(R::NameOf(call.callerObject)).c_str() : L"-");
    return SG::Verdict::Run;
}

bool Probe(State& state, bool fixBroken = false, bool prepare = false) {
    bool ok = false;
    state = {};
    disc_drill::OnGameThread([&] {
        if (!SB::EnsureBreakResolved() || !SB::EnsureRepairResolved()) return;
        static R::InstanceOffset server(L"server");
        for (size_t i = 0; i < kIndices.size(); ++i) {
            void* dish = ue_wrap::dish::DishByIndex(kIndices[i]);
            const int off = dish ? server.Of(dish) : -1;
            if (off < 0) return;
            void* box = *reinterpret_cast<void**>(static_cast<uint8_t*>(dish)+off);
            if (!box || !R::IsLive(box) || W::WorldOf(box) != W::CurrentWorld()) return;
            const int slot = SB::IndexOf(box);
            if (slot < 0 || slot >= 64) {
                UE_LOGW("story-servers: dish=%d box outside ServerState slot=%d",kIndices[i],slot);
                return;
            }
            if (prepare) {
                int32_t level=-1;
                if (!SB::ReadUpgrades(box,level)) return;
                // The native canBreak weight at level zero is exactly one (live Blueprint).
                // This only sets up the disposable test world and never edits the native outcome.
                if (level && !SB::WriteUpgrades(box,0)) return;
                UE_LOGI("story-servers: disposable target dish=%d slot=%d label='%ls' upgrades=%d->0",
                    kIndices[i],slot,SB::ReadName(box).c_str(),level);
            }
            if (fixBroken && SB::ReadIsBroken(box) && !SB::CallFix(box)) return;
            SB::RepairState repair{};
            if (!SB::ReadRepairState(box,repair)) return;
            const bool broken = SB::ReadIsBroken(box);
            state.broken |= unsigned(broken) << i;
            state.row += std::to_string(kIndices[i]) + "/" + std::to_string(slot) + "/" +
                         std::to_string(broken) + "/" + std::to_string(repair.damaged) + "/" +
                         std::to_string(repair.minigame) + " ";
        }
        ok = true;
    });
    return ok;
}
bool Compare(bool host,const char* name,unsigned mask) {
    State state{}; std::string target, peer;
    const auto base = std::string("servers_") + name;
    if (host) {
        const bool ready = PS::WaitFor("host dish states",15,[&] { return Probe(state) && state.broken==mask; },false);
        PS::Mark((base+"_host").c_str(),state.row.empty() ? "unresolved" : state.row);
        if (!PS::AwaitText((base+"_peer").c_str(),peer,50)) return false;
        const bool match = ready && state.row == peer;
        UE_LOGI("story-servers: %s %s host='%s' client='%s'",name,match ? "PASS" : "FAIL",state.row.c_str(),peer.c_str());
        return match;
    }
    if (!PS::AwaitText((base+"_host").c_str(),target,60)) return false;
    const bool match = PS::WaitFor("two-peer broken, damaged and minigame",25,[&] {
        return Probe(state) && state.broken==mask && state.row==target;
    },false);
    PS::Mark((base+"_peer").c_str(),match ? target : "MISMATCH "+state.row);
    return match;
}
}
DWORD WINAPI StoryServersThread(LPVOID) {
    if (!PS::Begin(kTag)) return 0;
    const bool host = !IsClientRole();
    if (!(host ? disc_drill::HostWorldUp() : disc_drill::ClientJoined())) return 0;
    State initial{};
    if (!PS::WaitFor("the three placed dish servers",25,[&] { return Probe(initial); })) return 0;
    if (host) {
        if (!PS::Await("story_servers_ready",200)) return 0;
        bool watched=false;
        disc_drill::OnGameThread([&] {
            watched=SG::WatchName(kRowStoryBreak,0x53525342,&BreakPre,nullptr);
            SG::ResolvePendingNames();
            watched=watched && SG::NameWatchLive(kRowStoryBreak,0x53525342);
            g_trace=watched;
        });
        if (!watched || !Probe(initial,true,true)) { RV::Say(kTag,RV::Outcome::Invalid,"fixture or native observer unavailable"); return 0; }
    } else PS::Mark("story_servers_ready");
    if (!Compare(host,"initial",0)) {
        RV::Say(kTag,RV::Outcome::Invalid,"three healthy target servers did not agree"); return 0;
    }
    struct Scenario { const wchar_t* row; const char* name; const char* after; unsigned mask; };
    constexpr Scenario rows[] = {{L"break_RomeoSierra","romeo_sierra","repaired_romeo_sierra",3},
        {L"break_Victor","victor","repaired_victor",4}, {L"break_Victor2","victor2","repaired_victor2",4}};
    unsigned passed = 0;
    for (const auto& r : rows) {
        const bool dispatch = !host || coop::event_fire_sync::HostFire(coop::event_fire_sync::FireKind::RunEvent,r.row,L"None");
        const bool broke = Compare(host,r.name,r.mask);
        const bool fixed = !host || Probe(initial,true);
        const bool converged = Compare(host,r.after,0);
        if (dispatch && broke && fixed && converged) ++passed;
    }
    if (host) RV::Say(kTag,passed==3 ? RV::Outcome::Pass : RV::Outcome::Fail,"%u/3 native rows and CallFix",passed);
    return 0;
}
}
