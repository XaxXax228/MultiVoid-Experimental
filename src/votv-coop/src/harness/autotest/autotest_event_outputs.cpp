#include "coop/world/weather_lightning.h"
#include "coop/world/explosion_sync.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/trace.h"
#include "ue_wrap/desk/dish.h"
#include "ue_wrap/devices/serverbox.h"
#include "coop/world/world_sound_sync.h"
#include "harness/autotest.h"
#include "disc_drills.h"
#include "coop/config/config.h"
#include "coop/element/registry.h"
#include "coop/props/trash_sweep.h"
#include "coop/session/rig_verdict.h"
#include "coop/world/event_fire_sync.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/world_singleton.h"
#include "ue_wrap/world/keyed_objects.h"
#include "ue_wrap/devices/door.h"
#include "ue_wrap/devices/lightswitch.h"
#include "ue_wrap/devices/passwordlock.h"
#include "ue_wrap/desk/sat_console.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/engine/save_capture.h"
#include "ue_wrap/core/call.h"
#include <cmath>
#include <map>
#include <set>
#include <sstream>

namespace harness::autotest {
void RunSleepEvents(bool host);
void RunRandomTraps(bool host, bool vehicle);
namespace {
namespace EL = coop::element;
namespace R = ue_wrap::reflection;
namespace PS = peer_signal;
namespace RV = coop::rig_verdict;
using Rows = std::map<unsigned,std::wstring>;
struct Case { const char* key; const wchar_t* cls; };
std::set<unsigned> eventClumps;
void OnEventClump(unsigned id) { eventClumps.insert(id); }
void EnterVolume(const wchar_t* className) {
    void* event=ue_wrap::world_singleton::Find(className);
    void* pawn=coop::players::Registry::Get().Local();
    if (!event || !pawn) return;
    static R::InstanceOffset boxField(L"Box");
    const int off=boxField.Of(event);
    if (off<0) return;
    void* box=*reinterpret_cast<void**>(static_cast<uint8_t*>(event)+off);
    ue_wrap::FVector inside{}, now{};
    if (!box || !R::IsLive(box) || !ue_wrap::engine::TryGetComponentLocation(box,inside) ||
        !ue_wrap::engine::TryGetActorLocation(pawn,now)) return;
    if (std::abs(now.X-inside.X)>5 || std::abs(now.Y-inside.Y)>5 || std::abs(now.Z-inside.Z)>5)
        ue_wrap::engine::SetActorLocation(pawn,inside);
}
Rows Existing(const Case& c) {
    Rows rows;
    disc_drill::OnGameThread([&] {
        std::vector<EL::Registry::ActorIdPair> props;
        EL::Registry::Get().SnapshotActorsByType(EL::ElementType::Prop,props);
        for (const auto& p : props) {
            if (!EL::Registry::IsAllowedHostAllocatedEid(p.id) || !R::IsLiveByIndex(p.actor,p.internalIdx) ||
                ue_wrap::world_identity::WorldOf(p.actor)!=ue_wrap::world_identity::CurrentWorld()) continue;
            const auto& cls = R::NameOf(R::ClassOf(p.actor));
            if (R::NameEquals(cls,c.cls)) rows.emplace(p.id,c.cls);
        }
    });
    return rows;
}
bool Fire(const Case& c) {
    const std::string key(c.key);
    if (key=="seasonalGifts") {
        bool issued=false;
        disc_drill::OnGameThread([&] {
            auto* cls=ue_wrap::asset_load::LoadObjectByPath(L"/Game/objects/prop_xmastree.prop_xmastree_C");
            void* tree=cls ? ue_wrap::engine::SpawnActor(cls,{-320.f,996.f,6600.f}) : nullptr;
            if (!tree) return;
            ue_wrap::ParamFrame gifts(R::FindDispatchFunctionCached(R::ClassOf(tree),L"spawnGifts"));
            issued=gifts.valid() && ue_wrap::Call(tree,gifts);
        });
        return issued;
    }
    if (key!="fleshRain") {
        const std::wstring w(key.begin(),key.end());
        return coop::event_fire_sync::HostFire(coop::event_fire_sync::FireKind::SpecialEvent,w,L"None");
    }
    bool spawned=false;
    disc_drill::OnGameThread([&] {
        void* cls=ue_wrap::asset_load::LoadObjectByPath(L"/Game/objects/event_fleshRain.event_fleshRain_C");
        void* pawn=coop::players::Registry::Get().Local();
        ue_wrap::FVector at{};
        if (!cls || !pawn || !ue_wrap::engine::TryGetActorLocation(pawn,at)) return;
        void* actor=ue_wrap::engine::SpawnActor(cls,at);
        if (!actor) return;
        static R::InstanceOffset count(L"i");
        const int off=count.Of(actor);
        if (off<0) return;
        // Four drops from the real 400-drop graph. Keep both native delays and the 120s lifespan.
        *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(actor)+off)=4;
        spawned=true;
    });
    return spawned;
}
unsigned LiveGifts() {
    unsigned count=0;
    disc_drill::OnGameThread([&] {
        void* world=ue_wrap::world_identity::CurrentWorld();
        for (void* actor:R::FindObjectsByClass(L"prop_xmasgift_C"))
            if (world && R::IsLive(actor) && ue_wrap::world_identity::WorldOf(actor)==world) ++count;
    });
    return count;
}
bool Check(const Case& c, bool host) {
    const auto before=Existing(c);
    const std::string key(c.key);
    const unsigned giftsBefore=key=="seasonalGifts" ? LiveGifts() : 0;
    if (!host) {
        PS::Mark((key+"_ready").c_str());
        std::string ids;
        if (!PS::AwaitText((key+"_ids").c_str(),ids,90)) return false;
        bool matched=false;
        if (ids!="none") matched=PS::WaitFor("host-created prop IDs on client",22,[&] {
            const bool clumps=key=="fleshRain" || key=="trashPiles";
            const auto actual=clumps ? Rows{} : Existing(c);
            std::istringstream in(ids); unsigned id;
            bool found=false;
            while (in>>id) {
                if (clumps) {
                    bool materialized=false;
                    disc_drill::OnGameThread([&] {
                        void* actor=EL::LivePropActor(id);
                        if (!actor) return;
                        const auto cls=R::ClassNameOf(actor);
                        materialized=cls==L"prop_garbageClump_C" || cls==L"actorChipPile_C";
                    });
                    if (!materialized) return false;
                } else if (before.count(id) || !actual.count(id)) return false;
                found=true;
            }
            return found && (key!="seasonalGifts" || LiveGifts()==giftsBefore+4);
        },false);
        PS::Mark((key+"_result").c_str(),matched?"ok":"missed");
        return matched;
    }
    if (!PS::Await((key+"_ready").c_str(),240)) return false;
    std::string ids;
    const bool clumps=key=="fleshRain" || key=="trashPiles";
    if (clumps) disc_drill::OnGameThread([] {
        eventClumps.clear();
        coop::trash_sweep::ObserveEventBirth(&OnEventClump);
    });
    if (Fire(c)) PS::WaitFor("actual new event output",45,[&] {
        const wchar_t* volume=key=="gascans" ? L"event_funnyGascans_C" :
            key=="vaccine" ? L"event_vaccine_C" : key=="trashPiles" ? L"event_trashPiles_C" : nullptr;
        if (volume) disc_drill::OnGameThread([&] { EnterVolume(volume); });
        std::ostringstream out;
        unsigned count=0;
        if (clumps) {
            disc_drill::OnGameThread([&] {for (unsigned id:eventClumps) {out<<id<<' ';++count;}});
        } else {
            for (const auto& row:Existing(c)) if (!before.count(row.first)) {out<<row.first<<' ';++count;}
        }
        if (key=="seasonalGifts" && (count!=4 || LiveGifts()!=giftsBefore+4)) return false;
        if (count < (key=="fleshRain" ? 3u : 1u)) return false;
        ids=out.str(); return true;
    },false);
    if (clumps) disc_drill::OnGameThread([] {coop::trash_sweep::ObserveEventBirth(nullptr);});
    PS::Mark((key+"_ids").c_str(),ids.empty()?"none":ids);
    std::string result;
    if (!PS::AwaitText((key+"_result").c_str(),result,45)) return false;
    UE_LOGI("event-outputs: %s %s host new %ls IDs [%s] client=%s",c.key,
        result=="ok"?"MATCH":"UNCONFIRMED",c.cls,ids.c_str(),result.c_str());
    return !ids.empty() && result=="ok";
}

void TestConsole(bool host) {
    constexpr const char* tag = "event-console";
    const wchar_t* phrases[] = {L">EXECUTE", L">CONNECT STATION", L">CONNECT SYSTEM CORE",
        L">CONNECT CORE", L">SYSTEM CORE ACCESS", L">SYSTEM REACTOR CONNECT", L">REACTOR DISABLE",
        L">CORE DEACTIVATE", L">TEMPERATURE FALSE", L">REMOVE KERNEL", L">MM NS 88 IIW 11 22 AA B"};
    auto read = [](std::wstring& log) {
        bool ok = false;
        disc_drill::OnGameThread([&] {
            void* gm = ue_wrap::world_singleton::Gamemode();
            static R::InstanceOffset console(L"console");
            const int off = gm ? console.Of(gm) : -1;
            if (off < 0) return;
            void* widget = *reinterpret_cast<void**>(static_cast<uint8_t*>(gm)+off);
            ok = widget && R::IsLive(widget) && ue_wrap::sat_console::ReadLog(widget,log);
        });
        return ok;
    };
    std::wstring initial;
    if (!read(initial) || initial.find(phrases[0]) != std::wstring::npos) {
        RV::Say(tag,RV::Outcome::Invalid,"expected a clean readable game terminal"); return;
    }
    if (!host) PS::Mark("console_prank_ready");
    if (host && (!PS::Await("console_prank_ready",180) || !Fire({"console",nullptr}))) {
        RV::Say(tag,RV::Outcome::Invalid,"could not run the console event"); return;
    }
    unsigned seen = 0;
    const bool complete = PS::WaitFor("ordered prank messages in the actual terminal",170,[&] {
        std::wstring log;
        if (!read(log)) return false;
        size_t cursor = 0;
        while (seen < std::size(phrases)) {
            auto at = log.find(phrases[seen],cursor);
            if (at == std::wstring::npos) break;
            cursor = at+wcslen(phrases[seen]);
            ++seen;
        }
        return seen == std::size(phrases);
    },false);
    UE_LOGI("event-console: observed %u/11 scripted lines in the native terminal",seen);
    if (!host) { PS::Mark("console_prank_read",complete ? "ok" : "missed"); return; }
    std::string peer;
    PS::AwaitText("console_prank_read",peer,45);
    RV::Say(tag,!complete ? RV::Outcome::Invalid : peer=="ok" ? RV::Outcome::Pass : RV::Outcome::Fail,
        "native host lines %u/11; client ordered lines=%s",seen,peer.c_str());
}

void TestDevice(bool host, bool light) {
    namespace K = ue_wrap::keyed_objects;
    namespace LS = ue_wrap::lightswitch;
    namespace PL = ue_wrap::passwordlock;
    const char* tag = light ? "event-light" : "event-keypad";
    const wchar_t* controller = light ? L"event_lightsTurnoffer_C" : L"event_passwordGuesser_C";
    auto state = [&](int& value) {
        bool ok = false;
        disc_drill::OnGameThread([&] {
            if (light) {
                void* sw = K::Resolve(L"lightswitch_baseCorridor");
                bool lever=false, lamps=false;
                ok = sw && LS::TryReadSwitchA(sw,lever) && LS::TryReadActive(LS::SwitchRoot(sw),lamps);
                if (ok) value = int(lever) | (int(lamps)<<1);
            } else {
                void* lock = K::Resolve(L"passlockIn_garage");
                PL::State keypad{};
                bool open=false;
                ok = lock && PL::ReadState(lock,keypad) && ue_wrap::door::TryReadOpenIntent(PL::GatedDoor(lock),open);
                if (ok) value = int(keypad.active) | (int(open)<<1);
            }
        });
        return ok;
    };
    int baseline=-1;
    if (!state(baseline)) { RV::Say(tag,RV::Outcome::Invalid,"target device unavailable"); return; }
    if (!host) {
        PS::Mark("device_prank_ready",std::to_string(baseline));
        std::string expected;
        if (!PS::AwaitText("device_prank_changed",expected,140)) return;
        const bool found=PS::WaitFor("changed native device state on client",18,[&] {
            int now=-1; return state(now) && expected==std::to_string(now);
        },false);
        PS::Mark("device_prank_read",found?"ok":"missed");
        return;
    }
    std::string initial;
    if (!PS::AwaitText("device_prank_ready",initial,180) || initial!=std::to_string(baseline)) {
        RV::Say(tag,RV::Outcome::Invalid,"device states initially different"); return;
    }
    // Both native controllers wait for their two doors to stop swinging before
    // running their scripted sequence. Only the disposable host world is prepared.
    disc_drill::OnGameThread([&] {
        for (const wchar_t* key : {light ? L"interBaseDoor" : L"basedoor_signalroom",
                                    light ? L"garageEntrDoor" : L"basedoor_garage"})
            if (void* door=K::Resolve(key)) ue_wrap::door::ForceClose(door);
    });
    int actual=-1;
    bool fired=Fire({light ? "lightswitch" : "keypadGuess",nullptr});
    const bool changed=fired && PS::WaitFor("native event changes its target",95,[&] {
        disc_drill::OnGameThread([&] {EnterVolume(controller);});
        return state(actual) && actual!=baseline;
    },false);
    if (!changed) { RV::Say(tag,RV::Outcome::Invalid,"host target stayed at %d",baseline); return; }
    PS::Mark("device_prank_changed",std::to_string(actual));
    std::string peer;
    PS::AwaitText("device_prank_read",peer,36);
    RV::Say(tag,peer=="ok" ? RV::Outcome::Pass : RV::Outcome::Fail,
        "target state %d -> %d, client=%s",baseline,actual,peer.c_str());
}

void TestGuestEntry(bool host,bool paper) {
    namespace E=ue_wrap::engine;
    const char* tag=paper ? "event-paper" : "event-mannequin";
    const wchar_t* key=paper ? L"eA2ki8OGauna6Izl_Ifijg" : L"W2WXwPpbfvLwGKmNCkXqqQ";
    auto place=[&](bool inside) {
        bool ok=false;
        disc_drill::OnGameThread([&] {
            void* trigger=ue_wrap::keyed_objects::Resolve(key);
            void* pawn=coop::players::Registry::Get().Local();
            if (!trigger || !pawn) return;
            static R::InstanceOffset box(L"Box"), movement(L"CharacterMovement");
            const int b=box.Of(trigger), m=movement.Of(pawn);
            if (b<0 || m<0) return;
            void* component=*reinterpret_cast<void**>(static_cast<uint8_t*>(trigger)+b);
            void* cmc=*reinterpret_cast<void**>(static_cast<uint8_t*>(pawn)+m);
            ue_wrap::FVector at{};
            if (!cmc || !component || !E::TryGetComponentLocation(component,at)) return;
            ue_wrap::ParamFrame stop(R::FindDispatchFunctionCached(R::ClassOf(cmc),L"DisableMovement"));
            if (!stop.valid() || !ue_wrap::Call(cmc,stop)) return;
            if (!inside) at.X+=9000;
            ok=E::SetActorLocation(pawn,at);
        });
        return ok;
    };
    auto changes=[&](const std::set<unsigned>& before) {
        Rows rows;
        disc_drill::OnGameThread([&] {
            std::vector<EL::Registry::ActorIdPair> props;
            EL::Registry::Get().SnapshotActorsByType(EL::ElementType::Prop,props);
            for (const auto& p:props) {
                if (before.count(p.id) || !EL::Registry::IsAllowedHostAllocatedEid(p.id) ||
                    !R::IsLiveByIndex(p.actor,p.internalIdx)) continue;
                auto row=ue_wrap::prop::GetPropNameString(p.actor);
                if (paper ? row.find(L"paperalien")==0 || row.find(L"painbucket_")==0 : row==L"cup" || row==L"mann1")
                    rows.emplace(p.id,std::move(row));
            }
        });
        return rows;
    };
    std::set<unsigned> before;
    disc_drill::OnGameThread([&] {
        std::vector<EL::Registry::ActorIdPair> all;
        EL::Registry::Get().SnapshotActorsByType(EL::ElementType::Prop,all);
        for (const auto& p:all) before.insert(p.id);
    });
    if (!place(false)) {RV::Say(tag,RV::Outcome::Invalid,"could not place player outside the native box");return;}
    if (!host) {
        PS::Mark("placed_outside");
        if (!PS::Await("placed_armed",150) || !place(true)) {RV::Say(tag,RV::Outcome::Invalid,"guest could not enter");return;}
        std::string expected;
        if (!PS::AwaitText("placed_ids",expected,85)) return;
        const bool matched=PS::WaitFor("same IDs and prop types on the guest",20,[&] {
            const auto actual=changes(before);
            std::istringstream input(expected);
            unsigned id=0,count=0;
            std::string name;
            while (input>>id>>name) {
                auto it=actual.find(id);
                if (it==actual.end() || it->second!=std::wstring(name.begin(),name.end())) return false;
                ++count;
            }
            return count && count==actual.size();
        },false);
        PS::Mark("placed_read",matched?"ok":"missed");
        return;
    }
    if (!PS::Await("placed_outside",200) || !Fire({paper?"paperGray":"mann",nullptr})) {
        RV::Say(tag,RV::Outcome::Invalid,"native row could not be armed");return;
    }
    PS::Mark("placed_armed");
    std::string ids;
    size_t count=0;
    const unsigned expectedCount=paper ? 17 : 7;
    const bool created=PS::WaitFor("the host's placed prop output after guest-only entry",62,[&] {
        auto rows=changes(before);
        count=rows.size();
        if (count!=expectedCount) return false;
        std::ostringstream list;
        for (const auto& [id,name]:rows) list<<id<<' '<<std::string(name.begin(),name.end())<<' ';
        ids=list.str();
        return true;
    },false);
    PS::Mark("placed_ids",created?ids:"none");
    std::string peer;
    PS::AwaitText("placed_read",peer,35);
    RV::Say(tag,!created?RV::Outcome::Invalid:peer=="ok"?RV::Outcome::Pass:RV::Outcome::Fail,
        "guest-only entry, host created %zu/%u expected keyed props, client IDs and types=%s",count,expectedCount,peer.c_str());
}
void TestPhysicalStrike(bool host) {
    namespace D=ue_wrap::dish;
    namespace E=ue_wrap::engine;
    namespace X=coop::explosion_sync;
    namespace S=ue_wrap::serverbox;
    X::Counters before{};
    disc_drill::OnGameThread([&]{before=X::GetCounters();});
    int index=-1;
    ue_wrap::FVector aim{};
    if (!host) {
        PS::Mark("strike_ready");
        std::string target;
        if (!PS::AwaitText("strike_target",target,60)) return;
        std::istringstream(target)>>index;
    } else {
        if (!PS::Await("strike_ready",200)) return;
        disc_drill::OnGameThread([&]{
            D::DishCalibration rows[128];
            const int count=D::ReadCalibrations(rows,128);
            for (int i=0;i<count && index<0;++i) {
                auto* dish=D::DishByIndex(rows[i].index);
                ue_wrap::FVector center{},extent{};
                if (!dish || rows[i].value<=0.2f || !E::GetActorBounds(dish,true,center,extent)) continue;
                for (float rel:{0.f,0.3f,-0.3f,0.6f,-0.6f}) {
                    auto top=center,bottom=center;
                    top.X+=rel*extent.X;bottom.X=top.X;
                    top.Z+=extent.Z+300.f;bottom.Z-=extent.Z+100.f;
                    ue_wrap::trace::Hit hit;
                    if (!ue_wrap::trace::LineHitStatDyn(ue_wrap::world_singleton::Gamemode(),top,bottom,&hit) || hit.actor!=dish) continue;
                    index=rows[i].index;aim=hit.point;aim.Z+=120.f;break;
                }
            }
        });
        PS::Mark("strike_target",std::to_string(index));
    }
    if (index<0) {if (host) RV::Say("strike",RV::Outcome::Invalid,"no dish surface found for a physical trace");return;}
    if (host) disc_drill::OnGameThread([&]{
        auto* cls=ue_wrap::object_index::ClassByName(L"lightningStrike_C");
        if (cls) E::SpawnActor(cls,aim);
    });
    bool bolt=false,broken=false;
    float calibration=-1.f;
    unsigned blasts=0,localBlasts=0;
    ue_wrap::FVector at{};
    PS::WaitFor("real bolt, dish damage and authoritative explosion",16,[&]{
        disc_drill::OnGameThread([&]{
            if (auto* strike=ue_wrap::world_singleton::Find(L"lightningStrike_C"))
                bolt=E::TryGetActorLocation(strike,at)||bolt;
            auto* dish=D::DishByIndex(index);
            int off=dish?R::FindPropertyOffset(R::ClassOf(dish),L"server"):-1;
            auto* box=off>=0?*reinterpret_cast<void**>(static_cast<char*>(dish)+off):nullptr;
            broken=box && R::IsLive(box) && S::ReadIsBroken(box);
            D::DishCalibration rows[128];
            const int count=D::ReadCalibrations(rows,128);
            for (int i=0;i<count;++i) if (rows[i].index==index) calibration=rows[i].value;
            auto c=X::GetCounters();
            blasts=host?c.captured-before.captured:c.applied[0]-before.applied[0];
            localBlasts=c.dissolved-before.dissolved;
        });
        return bolt && blasts && broken && calibration>=0.f && calibration<=0.1001f;
    },false);
    UE_LOGI("strike-pair: %s dish=%d bolt=%d at %.1f %.1f %.1f blasts=%u localBlasts=%u broken=%d calibration=%.6f",
        host?"host":"guest",index,bolt,at.X,at.Y,at.Z,blasts,localBlasts,broken,calibration);
    if (!host) {
        std::ostringstream out;out.precision(9);
        out<<bolt<<' '<<at.X<<' '<<at.Y<<' '<<at.Z<<' '<<blasts<<' '<<localBlasts<<' '<<broken<<' '<<calibration;
        PS::Mark("strike_seen",out.str());return;
    }
    std::string body;
    bool peerBolt=false,peerBroken=false;
    float peerCal=-1;unsigned peerBlasts=0,peerLocal=0;ue_wrap::FVector peer{};
    const bool got=PS::AwaitText("strike_seen",body,35) &&
        static_cast<bool>(std::istringstream(body)>>peerBolt>>peer.X>>peer.Y>>peer.Z>>peerBlasts>>peerLocal>>peerBroken>>peerCal);
    const float dx=peer.X-at.X,dy=peer.Y-at.Y,dz=peer.Z-at.Z;
    const bool sameBolt=got && bolt && peerBolt && dx*dx+dy*dy+dz*dz<100.f;
    const bool sameDamage=broken && peerBroken && calibration>=0.f && calibration<=0.1001f && std::abs(calibration-peerCal)<0.001f;
    RV::Say("strike",sameBolt && blasts==1 && peerBlasts==1 && !peerLocal && sameDamage?RV::Outcome::Pass:RV::Outcome::Fail,
        "native bolt at both=%d host/guest blasts=%u/%u extra guest births=%u dish/server matched=%d",
        sameBolt,blasts,peerBlasts,peerLocal,sameDamage);
}

}
DWORD WINAPI EventOutputsThread(LPVOID) {
    constexpr const char* tag="event-outputs";
    if (!PS::Begin(tag)) return 0;
    const bool host=!IsClientRole();
    if (!(host?disc_drill::HostWorldUp():disc_drill::ClientJoined())) return 0;
    const auto group=coop::config::ReadEnv("VOTVCOOP_EVENT_OUTPUT_GROUP");
    if (group=="scratch_capture") {
        if (!host) return 0;
        const auto slot=coop::config::ReadEnv("VOTVCOOP_EVENT_CAPTURE");
        const bool scratch=slot.size()==40 && slot.starts_with("s_MVExp_") &&
                           slot.find_first_not_of("0123456789abcdef",8)==std::string::npos;
        if (!scratch || !PS::Await("capture_world",480)) return 0;
        bool saved=false;
        disc_drill::OnGameThread([&] {
            saved=ue_wrap::save_capture::CaptureLiveWorldToScratchSlot(std::wstring(slot.begin(),slot.end()));
        });
        RV::Say("event-capture",saved?RV::Outcome::Pass:RV::Outcome::Fail,"scratch slot %s",slot.c_str());
        return 0;
    }
    if (group=="strike") {TestPhysicalStrike(host);return 0;}
    if (group=="storm") {
        coop::weather_lightning::FlashCounts baseline{};
        unsigned sounds=0;
        disc_drill::OnGameThread([&]{
            baseline=coop::weather_lightning::ObservedFlash();
            sounds=coop::world_sound_sync::ThunderCount(host);
        });
        if (!host) peer_signal::Mark("storm_guest_ready");
        else if (peer_signal::Await("storm_guest_ready",180)) disc_drill::OnGameThread([] {
            void* cycle=ue_wrap::world_singleton::Find(L"daynightCycle_C");
            if (!cycle) return;
            auto* cls=R::ClassOf(cycle);
            int off=R::FindPropertyOffset(cls,L"rain");
            ue_wrap::ParamFrame f(R::FindDispatchFunctionCached(cls,L"ligh"));
            if (off<0 || !f.valid()) return;
            auto& rain=*reinterpret_cast<float*>(static_cast<char*>(cycle)+off);
            const float previous=rain;
            rain=1.f;ue_wrap::Call(cycle,f);rain=previous;
        });
        unsigned starts=0,ends=0,thunder=0;
        bool observed=peer_signal::WaitFor("native storm light and thunder",22,[&]{
            disc_drill::OnGameThread([&]{
                const auto v=coop::weather_lightning::ObservedFlash();
                starts=v.starts-baseline.starts;ends=v.ends-baseline.ends;
                thunder=coop::world_sound_sync::ThunderCount(host)-sounds;
            });
            return starts && ends && thunder;
        },false);
        UE_LOGI("storm: pair %s starts=%u ends=%u thunder=%u",host?"host":"client",starts,ends,thunder);
        const std::string observation=std::to_string(starts)+" "+std::to_string(ends)+" "+std::to_string(thunder);
        if (!host) peer_signal::Mark("storm_result",observation);
        else {
            std::string result;
            bool match=peer_signal::AwaitText("storm_result",result,32) && result==observation;
            RV::Say("storm",observed && match?RV::Outcome::Pass:RV::Outcome::Fail,
                "host starts/ends/thunder %s, guest %s",observation.c_str(),result.c_str());
        }
        return 0;
    }
    if (group=="sleep") { RunSleepEvents(host); return 0; }
    if (group=="traps" || group=="atv") { RunRandomTraps(host,group=="atv"); return 0; }
    if (group=="console") { TestConsole(host); return 0; }
    if (group=="light" || group=="keypad") { TestDevice(host,group=="light"); return 0; }
    if (group=="paper" || group=="mann") { TestGuestEntry(host,group=="paper"); return 0; }
    std::vector<Case> cases;
    if (group=="gifts") cases={{"seasonalGifts",L"prop_xmasgift_C"}};
    else if (group=="flesh") cases={{"fleshRain",L"prop_garbageClump_C"}};
    else if (group=="piles") cases={{"trashPiles",L"prop_garbageClump_C"}};
    else cases={{"bombBox",L"prop_bombbox_C"},{"cookiebox",L"prop_cookiebox_C"},
                {"gascans",L"prop_gascan_funny_C"},{"vaccine",L"prop_vaccine_C"}};
    unsigned matches=0;
    for (const auto& c:cases) matches+=Check(c,host);
    if (host) RV::Say(tag,matches==cases.size()?RV::Outcome::Pass:RV::Outcome::Fail,
        "%s matched real new IDs in %u/%zu cases",group.c_str(),matches,cases.size());
    return 0;
}
}
