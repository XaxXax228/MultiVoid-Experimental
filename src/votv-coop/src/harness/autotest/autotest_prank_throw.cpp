#include "harness/autotest.h"
#include "disc_drills.h"
#include "coop/config/config.h"
#include "coop/items/broom_push.h"
#include "coop/element/registry.h"
#include "coop/props/prop_key_index.h"
#include "coop/text/utf8_codec.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/engine/save_capture.h"
#include "coop/session/rig_verdict.h"
#include "coop/world/event_fire_sync.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/world/world_singleton.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/actors/floppy_disc.h"
#include "ue_wrap/actors/food.h"
#include <cmath>
#include <iomanip>
#include <map>
#include <sstream>

namespace harness::autotest {
namespace {
namespace EL = coop::element;
namespace E = ue_wrap::engine;
using V = ue_wrap::FVector;
std::map<unsigned, V> throws;
std::string requested;
float Distance(V a, V b) {
    return std::sqrt((a.X-b.X)*(a.X-b.X)+(a.Y-b.Y)*(a.Y-b.Y)+(a.Z-b.Z)*(a.Z-b.Z));
}
bool PinTestPawn(void* pawn, void* box, V& at) {
    namespace R = ue_wrap::reflection;
    static R::InstanceOffset movement(L"CharacterMovement");
    const int off = movement.Of(pawn);
    if (off < 0 || !E::TryGetComponentLocation(box,at)) return false;
    void* cmc = *reinterpret_cast<void**>(static_cast<uint8_t*>(pawn)+off);
    if (!cmc || !R::IsLive(cmc)) return false;
    // The fresh pawn starts in the woods. The far base cell may still be streaming
    // when the test places it: hold the pawn in the real volume through the delay.
    ue_wrap::ParamFrame stop(R::FindDispatchFunctionCached(R::ClassOf(cmc),L"DisableMovement"));
    if (!stop.valid() || !ue_wrap::Call(cmc,stop)) return false;
    ue_wrap::ParamFrame overlap(R::FindDispatchFunctionCached(R::ClassOf(box),L"IsOverlappingActor"));
    if (!overlap.valid() || !overlap.Set<void*>(L"Other",pawn)) return false;
    if (ue_wrap::Call(box,overlap) && overlap.Get<bool>(L"ReturnValue")) return true;
    E::SetActorLocation(pawn,at);
    return false; // check the engine's actual overlap on the next game tick
}
// Structural digest for arbitrary Unicode disc lines. Boundaries (including
// empty lines) take part; no game payload or private text enters the logs.
uint64_t DiscLines(const std::vector<std::wstring>& lines) {
    uint64_t value=14695981039346656037ull;
    for (const auto& line:lines) {
        for (wchar_t unit:line) value=(value^static_cast<uint16_t>(unit))*1099511628211ull;
        value=(value^0x10000ull)*1099511628211ull;
    }
    return value;
}
std::string ThrowState(void* actor) {
    namespace R=ue_wrap::reflection;
    if (!actor) return "removed";
    auto cls=R::ClassNameOf(actor);
    std::ostringstream out;
    for (wchar_t ch:cls) out<<static_cast<char>(ch); // cooked class identifiers are ASCII
    if (ue_wrap::floppy_disc::IsDiscClass(R::ClassOf(actor))) {
        ue_wrap::floppy_disc::DiscContent content;
        if (!ue_wrap::floppy_disc::ReadDiscContent(actor,content)) return {};
        out<<"/disc/"<<content.readWrites<<'/'<<content.data.size()<<'/'<<DiscLines(content.data);
    }
    if (ue_wrap::food::IsFood(actor)) {
        ue_wrap::food::Condition condition;
        if (!ue_wrap::food::Read(actor,condition)) return {};
        out<<"/food/"<<condition.uses;
        ue_wrap::food::Poison poison;
        if (ue_wrap::food::ReadPoison(actor,poison))
            out<<'/'<<std::lround(poison.delay*1000.f)<<'/'<<std::lround(poison.strength*1000.f);
    }
    return out.str();
}
void ReloadThrows(bool host) {
    namespace PS=peer_signal;
    namespace PK=coop::prop_key_index;
    const char* side=host?"host":"guest";
    PS::Mark(host?"throw_reload_host_ready":"throw_reload_guest_ready");
    std::string input;
    if (!PS::AwaitText("throw_reload_roster",input,160)) return;
    std::istringstream in(input);
    size_t n=0;in>>n;
    std::map<std::wstring,std::string> expected;
    for (size_t i=0;i<n && i<4096;++i) {
        std::string bytes,state;
        std::wstring key;
        if (!(in>>std::quoted(bytes)>>state) || !coop::text::FromUtf8Strict(bytes.data(),bytes.size(),&key)) break;
        expected.emplace(std::move(key),state);
    }
    size_t same=0,duplicates=0,found=0;
    if (n && expected.size()==n) PS::WaitFor("saved event keys, contents and uniqueness",25,[&]{
        disc_drill::OnGameThread([&]{
            found=same=duplicates=0;
            if (!PK::CanAnswer()) return;
            for (const auto& [key,state]:expected) {
                void* actor=nullptr;
                const auto result=PK::Resolve(key,&actor);
                if (state=="absent") {
                    if (result==PK::Read::Miss) ++same;
                    continue;
                }
                if (result!=PK::Read::Hit) continue;
                ++found;
                if (PK::AnotherHolder(key,actor)==PK::Read::Hit) {++duplicates;continue;}
                if (ThrowState(actor)==state) ++same;
            }
        });
        return same==n;
    },false);
    UE_LOGI("throw-reload: %s expected=%zu found=%zu same=%zu duplicateKeys=%zu",side,n,found,same,duplicates);
    if (!host) {PS::Mark("throw_reload_seen",std::to_string(same));return;}
    std::string peer;
    bool matched=PS::AwaitText("throw_reload_seen",peer,40) && n && same==n && peer==std::to_string(n);
    coop::rig_verdict::Say("throw-reload",matched?coop::rig_verdict::Outcome::Pass:coop::rig_verdict::Outcome::Fail,
        "save lifetimes and contents host=%zu/%zu guest=%s/%zu",same,n,peer.c_str(),n);
}
void OnThrow(const char* event, void* actor) {
    if (requested != event) return;
    const auto id = EL::Registry::Get().EidForActor(actor);
    V pos{};
    if (EL::Registry::IsAllowedHostAllocatedEid(id) && E::TryGetActorLocation(actor,pos))
        throws.emplace(id,pos);
}
}
DWORD WINAPI PrankThrowThread(LPVOID) {
    namespace PS = peer_signal;
    namespace RV = coop::rig_verdict;
    constexpr const char* tag = "prank-throw";
    if (!PS::Begin(tag)) return 0;
    const bool host = !IsClientRole();
    if (!(host ? disc_drill::HostWorldUp() : disc_drill::ClientJoined())) return 0;
    if (coop::config::ReadEnv("VOTVCOOP_THROW_RESTORE")=="1") {ReloadThrows(host);return 0;}
    if (!host) {
        PS::Mark("throw_ready");
        std::string msg, evidence;
        if (!PS::AwaitText("throw_rest", msg, 160)) return 0;
        std::istringstream in(msg);
        unsigned id = 0; V target{};
        if (in >> id >> target.X >> target.Y >> target.Z) {
            PS::WaitFor("same thrown prop and final position", 25, [&] {
                disc_drill::OnGameThread([&] {
                    void* actor = EL::LivePropActor(id);
                    V actual{};
                    if (!actor || !E::TryGetActorLocation(actor,actual)) return;
                    float error = Distance(actual,target);
                    if (error <= 12.f) evidence = "eid=" + std::to_string(id) + " error_cm=" + std::to_string(error);
                });
                return !evidence.empty();
            },false);
        }
        PS::Mark("throw_result",evidence.empty() ? "missed" : evidence);
        std::string roster;
        if (!PS::AwaitText("throw_roster",roster,25)) return 0;
        std::istringstream listed(roster);
        size_t n=0;listed>>n;
        std::map<unsigned,std::string> expected;
        for (size_t i=0;i<n && i<4096;++i) {
            std::string state;unsigned key=0;
            if (!(listed>>key>>state)) break;
            expected.emplace(key,state);
        }
        size_t same=0;
        if (n && expected.size()==n) PS::WaitFor("all event prop identities and authored contents",18,[&]{
            disc_drill::OnGameThread([&]{
                same=0;
                for (const auto& entry:expected) if (ThrowState(EL::LivePropActor(entry.first))==entry.second) ++same;
            });
            return same==n;
        },false);
        PS::Mark("throw_roster_seen",std::to_string(same));
        return 0;
    }
    if (!PS::Await("throw_ready", 240)) return 0;
    const std::string row = coop::config::ReadEnv("VOTVCOOP_THROW_ROW");
    const bool proximity = row=="rockThrow" || row=="hillRoller" || row=="alienJump";
    if (!proximity && row!="poisonFood" && row!="expDrive" && row!="food" && row!="drive" && row!="begos") return 0;
    disc_drill::OnGameThread([&] { requested = row; throws.clear(); coop::broom_push::ObservePrankThrow(&OnThrow); });
    const std::wstring eventName(row.begin(),row.end());
    const bool fired = coop::event_fire_sync::HostFire(coop::event_fire_sync::FireKind::SpecialEvent,eventName,L"None");
    bool sawOverlap = false;
    auto holdPawnInZone = [&] {
            const wchar_t* cls = row=="rockThrow" ? L"rockThrower_C" :
                (row=="hillRoller" ? L"hillRollerSpawner_C" : L"alienJump_C");
            void* controller = ue_wrap::world_singleton::Find(cls);
            void* pawn = coop::players::Registry::Get().Local();
            if (!controller || !pawn) return;
            // The paper alien arms in the box, then waits until its "forward"
            // component can trace to the camera without a world obstruction.
            if (row=="alienJump" && sawOverlap) {
                int flag=-1; uint8_t mask=0;
                if (ue_wrap::reflection::FindBoolProperty(ue_wrap::reflection::ClassOf(controller),L"canJump",flag,mask)
                    && flag>=0 && (static_cast<uint8_t*>(controller)[flag]&mask)) {
                    static ue_wrap::reflection::InstanceOffset forward(L"forward");
                    const int pos=forward.Of(controller);
                    void* eye=pos<0 ? nullptr : *reinterpret_cast<void**>(static_cast<uint8_t*>(controller)+pos);
                    V at{};
                    if (eye && E::TryGetComponentLocation(eye,at)) {
                        at.Z-=55.f; at.Y+=40.f;
                        E::SetActorLocation(pawn,at);
                        return;
                    }
                }
            }
            static ue_wrap::reflection::InstanceOffset boxOffset(L"Box");
            const int off = boxOffset.Of(controller);
            if (off < 0) return;
            void* box = *reinterpret_cast<void**>(static_cast<uint8_t*>(controller)+off);
            V at{};
            if (box && PinTestPawn(pawn,box,at) && !sawOverlap) {
                sawOverlap=true;
                UE_LOGI("prank-throw: engine confirmed pawn overlaps %s Box at %.0f %.0f %.0f",row.c_str(),at.X,at.Y,at.Z);
            }
    };
    // A bouncing prop can briefly have zero velocity at the top of its flight.
    // Require sustained rest and a quiet birth interval before sending its coordinates.
    struct RestCandidate { V location{}; uint64_t stableSince{}; };
    std::map<unsigned,RestCandidate> candidates;
    size_t previousCount=0;
    uint64_t lastBirth=GetTickCount64();
    std::string offered;
    if (fired) PS::WaitFor("an event-thrown prop to travel and settle",110,[&] {
        disc_drill::OnGameThread([&] {
            if (proximity && throws.empty()) holdPawnInZone();
            const auto now=GetTickCount64();
            if (throws.size()!=previousCount) {
                previousCount=throws.size();
                lastBirth=now;
            }
            for (auto& [id,before] : throws) {
                void* actor=EL::LivePropActor(id);
                V after{},lin{},ang{};
                if (!actor || !E::TryGetActorLocation(actor,after) || Distance(before,after)<35.f ||
                    before.Z-after.Z>12000.f || !E::GetActorRootPhysicsVelocity(actor,lin,ang) || Distance(lin,{})>8.f) {
                    candidates.erase(id);
                    continue;
                }
                auto& rest=candidates.try_emplace(id,RestCandidate{after,now}).first->second;
                if (Distance(rest.location,after)>1.f) rest={after,now};
                if (now-rest.stableSince<1500 || now-lastBirth<2500) continue;
                std::ostringstream out;
                out<<std::setprecision(9)<<id<<' '<<after.X<<' '<<after.Y<<' '<<after.Z;
                offered=out.str();
                break;
            }
        });
        return !offered.empty();
    },false);
    size_t count=0,live=0;
    bool readable=true;
    std::ostringstream roster;
    disc_drill::OnGameThread([&]{
        coop::broom_push::ObservePrankThrow(nullptr);
        count=throws.size();roster<<count;
        for (const auto& entry:throws) {
            const auto state=ThrowState(EL::LivePropActor(entry.first));
            readable=readable&&!state.empty();
            if (state!="removed" && !state.empty()) ++live;
            roster<<' '<<entry.first<<' '<<(state.empty()?"unreadable":state);
        }
    });
    PS::Mark("throw_rest",offered.empty() ? "none" : offered);
    PS::Mark("throw_roster",roster.str());
    std::string reply,peerCount;
    PS::AwaitText("throw_result",reply,45);
    PS::AwaitText("throw_roster_seen",peerCount,35);
    bool rosterMatch=readable && live && peerCount==std::to_string(count);
    UE_LOGI("prank-throw: %s roster %s host=%zu live=%zu guestMatched=%s",row.c_str(),rosterMatch?"MATCH":"UNCONFIRMED",count,live,peerCount.c_str());
    const auto scratch=coop::config::ReadEnv("VOTVCOOP_THROW_CAPTURE");
    if (rosterMatch && !scratch.empty()) {
        if (scratch.size()!=40 || scratch.rfind("s_MVExp_",0)!=0 ||
            scratch.find_first_not_of("0123456789abcdef",8)!=std::string::npos) {
            RV::Say(tag,RV::Outcome::Invalid,"invalid scratch slot");return 0;
        }
        std::map<std::string,std::string> savedKeys;
        bool saved=false;
        disc_drill::OnGameThread([&]{
            size_t present=0;
            for (const auto& entry:throws) {
                auto* actor=EL::LivePropActor(entry.first);
                if (!actor) continue;
                ++present;
                auto key=ue_wrap::prop::GetInteractableKeyString(actor);
                const auto state=ThrowState(actor);
                if (key.empty() || key==L"None" || state.empty()) continue;
                // The stock rock class deliberately returns false from loadData and its getData
                // does not expose a save row. A new client sees active rocks, a fresh world does not.
                savedKeys.emplace(coop::text::ToUtf8Exact(key),state=="prop_rock_C" ? "absent" : state);
            }
            if (present && savedKeys.size()==present)
                saved=ue_wrap::save_capture::CaptureLiveWorldToScratchSlot(std::wstring(scratch.begin(),scratch.end()));
        });
        if (!saved) {RV::Say(tag,RV::Outcome::Invalid,"event props could not be captured to scratch");return 0;}
        std::ostringstream keys;keys<<savedKeys.size();
        for (const auto& [key,state]:savedKeys) keys<<' '<<std::quoted(key)<<' '<<state;
        PS::Mark("throw_persistent",keys.str());
    }
    const auto result = !count ? RV::Outcome::Invalid :
        (rosterMatch && !offered.empty() && reply.rfind("eid=",0)==0 ? RV::Outcome::Pass : RV::Outcome::Fail);
    RV::Say(tag,result,"%s observed host throws=%zu; sampled one settled prop: %s",row.c_str(),count,reply.c_str());
    return 0;
}
}
