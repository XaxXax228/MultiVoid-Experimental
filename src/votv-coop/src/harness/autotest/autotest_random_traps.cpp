// Each row runs in two actual worlds. Signal files coordinate the fixture only.
#include "disc_drills.h"
#include "coop/config/config.h"
#include "coop/player/hand_item.h"
#include "ue_wrap/engine/engine_mainplayer.h"
#include "coop/element/registry.h"
#include "coop/interactables/keypad_sync.h"
#include "coop/session/rig_verdict.h"
#include "coop/session/teleport_client.h"
#include "coop/world/event_fire_sync.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/actors/sleep.h"
#include "ue_wrap/actors/vitals.h"
#include "coop/player/sleep_sync.h"
#include "coop/player/remote_player.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/desk/dish.h"
#include "ue_wrap/devices/atv.h"
#include "ue_wrap/devices/serverbox.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/engine/engine_nav.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/keyed_objects.h"
#include "ue_wrap/world/world_singleton.h"
#include <algorithm>
#include <cmath>
#include <set>
#include <sstream>
#include <windows.h>

namespace harness::autotest {
namespace {
namespace P = peer_signal;
namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
namespace W = ue_wrap::world_identity;
namespace EL = coop::element;
namespace ATV = ue_wrap::atv;
using disc_drill::OnGameThread;
enum class Effect { Keypad, Figures, Crystals, Egg, Follower, Vent, Dish, Teleport, Fuel, Repair };
struct Row {
    const char* name;
    Effect effect;
    const wchar_t* box;
};
const Row traps[] = {
    {"falseEnter", Effect::Keypad,L"qLzaH2CdVorCz_svWcBLGg"},
    {"crys", Effect::Crystals,L"Oof1XAC3HfwbtXRDpEd6Qw"},
    {"arirEgg", Effect::Egg,L"MLwSz1DSragDOyZcyI-KVw"},
    {"susArir", Effect::Follower,L"kMxjLNqm7YMxx09NRHq5yA"},
    {"arirFollower", Effect::Follower,nullptr},
    {"vent", Effect::Vent,L"U9Y96DWXBqngB5l-8Gr_4Q"},
    {"fakeGrays", Effect::Dish,L"Q2xDdqXx9tw1OHuD5nn6fg"},
    {"fakeGraysStage2", Effect::Figures,L"EdWLFGnN6HE46ywMb29mSw"},
};
const Row cars[] = {
    {"atvFuel", Effect::Fuel,nullptr},
    {"atvFix", Effect::Repair,nullptr},
    {"vehtp", Effect::Teleport,nullptr},
};
void* Member(void* obj,const wchar_t* field) {
    if (!obj) return nullptr;
    const int off=R::FindPropertyOffset(R::ClassOf(obj),field);
    if (off<0) return nullptr;
    void* value=*reinterpret_cast<void**>(static_cast<char*>(obj)+off);
    return value && R::IsLive(value) ? value : nullptr;
}
void* Car() { return Member(ue_wrap::world_singleton::Gamemode(),L"car"); }
void* TargetDishBox() { return Member(ue_wrap::dish::DishByIndex(19),L"server"); }
bool Place(const wchar_t* key,bool inside) {
    if (!key) return true;
    bool placed=false;
    OnGameThread([&] {
        void* trigger=ue_wrap::keyed_objects::Resolve(key);
        void* pawn=coop::players::Registry::Get().Local();
        void* move=Member(pawn,L"CharacterMovement");
        void* box=Member(trigger,L"Box");
        ue_wrap::FVector loc{};
        if (!move || !box || !E::TryGetComponentLocation(box,loc)) return;
        ue_wrap::ParamFrame stop(R::FindDispatchFunctionCached(R::ClassOf(move),L"DisableMovement"));
        if (!stop.valid() || !ue_wrap::Call(move,stop)) return;
        if (!inside) {
            ue_wrap::ParamFrame bounds(R::FindDispatchFunctionCached(R::ClassOf(box),L"GetScaledBoxExtent"));
            ue_wrap::ParamFrame axis(R::FindDispatchFunctionCached(R::ClassOf(box),L"GetForwardVector"));
            if (!bounds.valid() || !axis.valid() || !ue_wrap::Call(box,bounds) || !ue_wrap::Call(box,axis)) return;
            const auto forward=axis.Get<ue_wrap::FVector>(L"ReturnValue");
            const float beyond=bounds.Get<ue_wrap::FVector>(L"ReturnValue").X+650.f;
            loc.X+=forward.X*beyond; loc.Y+=forward.Y*beyond; loc.Z+=forward.Z*beyond;
        }
        placed=E::SetActorLocation(pawn,loc);
    });
    return placed;
}
struct State {
    std::set<unsigned> ids;
    int value=-1;
    ue_wrap::FVector position{};
    bool readable=false;
};
bool Vehicle(Effect effect) {
    return effect==Effect::Teleport || effect==Effect::Fuel || effect==Effect::Repair;
}
State Sample(const Row& row) {
    State state;
    OnGameThread([&] {
        if (Vehicle(row.effect)) {
            void* car=Car();
            if (!car || !E::TryGetActorLocation(car,state.position)) return;
            state.value=static_cast<int>(std::round(row.effect==Effect::Repair ? ATV::GetHealth(car) : ATV::GetFuel(car)));
        } else if (row.effect==Effect::Keypad) {
            if (!ue_wrap::keyed_objects::Resolve(L"passlockIn_garage")) return;
            state.value=static_cast<int>(coop::keypad_sync::GarageFalseEntries());
        } else if (row.effect==Effect::Vent) {
            void* grille=ue_wrap::keyed_objects::Resolve(L"VyInG6hxuiGV77At6czNAQ");
            int off=-1; uint8_t mask=0;
            if (!grille || !R::FindBoolProperty(R::ClassOf(grille),L"static",off,mask) ||
                !E::TryGetActorLocation(grille,state.position)) return;
            state.value=((*reinterpret_cast<uint8_t*>(static_cast<char*>(grille)+off)&mask)!=0);
        } else if (row.effect==Effect::Dish) {
            void* box=TargetDishBox();
            if (!box || !ue_wrap::serverbox::EnsureBreakResolved()) return;
            state.value=ue_wrap::serverbox::ReadIsBroken(box);
        } else {
            auto type=row.effect==Effect::Follower ? EL::ElementType::Npc : EL::ElementType::Prop;
            std::vector<EL::Registry::ActorIdPair> actors;
            EL::Registry::Get().SnapshotActorsByType(type,actors);
            for (auto& a:actors) {
                if (!EL::Registry::IsAllowedHostAllocatedEid(a.id) || !R::IsLiveByIndex(a.actor,a.internalIdx) ||
                    W::WorldOf(a.actor)!=W::CurrentWorld()) continue;
                bool matches=row.effect==Effect::Figures ? ue_wrap::prop::GetPropNameString(a.actor)==L"fakeGray" :
                    row.effect==Effect::Crystals ? ue_wrap::prop::GetPropNameString(a.actor)==L"crys" :
                    R::NameEquals(R::NameOf(R::ClassOf(a.actor)),row.effect==Effect::Egg ? L"prop_arirEgg_C" : L"npc_arirFollower_C");
                if (matches) state.ids.insert(a.id);
            }
        }
        state.readable=true;
    });
    return state;
}

float Distance(ue_wrap::FVector a,ue_wrap::FVector b) {
    const float x=a.X-b.X,y=a.Y-b.Y,z=a.Z-b.Z;
    return std::sqrt(x*x+y*y+z*z);
}

bool Observe(const Row& row,const State& before,State& now) {
    now=Sample(row);
    if (!before.readable || !now.readable) return false;
    for (unsigned id:before.ids) now.ids.erase(id);
    switch(row.effect) {
        case Effect::Figures: return now.ids.size()==2;
        case Effect::Crystals: return now.ids.size()==5;
        case Effect::Egg: case Effect::Follower: return now.ids.size()==1;
        case Effect::Keypad: return now.value==before.value+1;
        case Effect::Vent: return before.value==1 && now.value==0 && Distance(before.position,now.position)>0.5f;
        case Effect::Dish: return before.value==0 && now.value==1;
        case Effect::Teleport: return Distance(before.position,now.position)>250.f && now.value==314;
        case Effect::Fuel: case Effect::Repair: return before.value!=200 && now.value==200;
    }
    return false;
}

std::string Evidence(const State& state) {
    std::ostringstream out;
    out<<state.value<<' '<<state.position.X<<' '<<state.position.Y<<' '<<state.position.Z;
    for (auto id:state.ids) out<<' '<<id;
    return out.str();
}
bool Equal(const Row& row,const State& guest,const std::string& text) {
    std::istringstream in(text);
    State expected;
    if (!(in>>expected.value>>expected.position.X>>expected.position.Y>>expected.position.Z)) return false;
    unsigned id;
    while (in>>id) expected.ids.insert(id);
    return guest.value==expected.value && guest.ids==expected.ids &&
        (row.effect!=Effect::Teleport || Distance(expected.position,guest.position)<100.f) &&
        (row.effect!=Effect::Vent || Distance(expected.position,guest.position)<10.f);
}

void PrepareVehicle(const Row& row) {
    if (row.effect!=Effect::Fuel && row.effect!=Effect::Repair) return;
    const wchar_t* cls=row.effect==Effect::Fuel ? L"event_arirFuelsAtv_C" : L"event_arirFuelsAtv_toolbox_C";
    OnGameThread([&] {
        // The event checks for a parked ATV in its Box while unseen. Move the test car there once.
        void* controller=ue_wrap::world_singleton::Find(cls);
        void* box=Member(controller,L"Box");
        void* car=Car();
        ue_wrap::FVector center{};
        if (!car || !box || !E::TryGetComponentLocation(box,center)) return;
        E::SetActorLocation(car,center);
        ATV::SetBrake(car,true);
        UE_LOGI("random-pair: %s parked scratch ATV in native box at %.0f %.0f %.0f",row.name,center.X,center.Y,center.Z);
    });
}

bool Run(const Row& row,bool host, unsigned* bornId=nullptr) {
    std::string name(row.name);
    auto key=[&](const char* stage){return name+"_"+stage;};
    bool placed=Place(row.box,false);
    if (host && row.effect==Effect::Teleport) {
        OnGameThread([] {
            auto* pawn=coop::players::Registry::Get().Local();
            E::TeleportTo(pawn,{32000.f,-4100.f,12250.f},{});
        });
        Sleep(2200);
    }
    if (!host) P::Mark(key("outside").c_str());
    else if (!P::Await(key("outside").c_str(),180)) return false;
    if (host) {
        OnGameThread([&] {
            if (row.effect==Effect::Dish) {
                if (void* box=TargetDishBox()) ue_wrap::serverbox::WriteUpgrades(box,0);
            } else if (row.effect==Effect::Fuel || row.effect==Effect::Repair) {
                if (void* car=Car()) {
                    if (row.effect==Effect::Fuel) ATV::SetFuel(car,42.f);
                    else { ATV::SetHealth(car,42.f); ATV::CallUpdHealth(car); }
                }
            }
        });
        P::Mark(key("prepare").c_str());
    } else if (!P::Await(key("prepare").c_str(),60)) return false;
    Sleep(1800); // Allow the input pose and staged host vitals to arrive before the fire.
    State before=Sample(row);
    if (host) {
        if (!P::Await(key("ready").c_str(),45)) return false;
        std::wstring w(name.begin(),name.end());
        if (row.effect!=Effect::Figures) coop::event_fire_sync::HostFire(coop::event_fire_sync::FireKind::SpecialEvent,w,L"None");
        Sleep(450);
        PrepareVehicle(row);
        if (row.box) OnGameThread([&] {
            void* zone=ue_wrap::keyed_objects::Resolve(row.box);
            int n=zone ? R::FindPropertyOffset(R::ClassOf(zone),L"N") : -1;
            int a=-1; uint8_t mask=0;
            if (n>=0 && R::FindBoolProperty(R::ClassOf(zone),L"IsActive",a,mask))
                UE_LOGI("random-pair: %s armed box=%ls active=%u N=%d",row.name,R::ToString(R::NameOf(zone)).c_str(),
                    (static_cast<uint8_t*>(zone)[a]&mask)!=0,*reinterpret_cast<int*>(static_cast<char*>(zone)+n));
        });
        P::Mark(key("fired").c_str());
    } else {
        P::Mark(key("ready").c_str());
        if (!P::Await(key("fired").c_str(),50)) return false;
        placed=Place(row.box,true) && placed;
    }
    State after;
    bool crystalSettled=false;
    if (row.effect==Effect::Crystals) {
        if (host) {
            // Native crystals can shatter immediately at their randomized spawn points.
            bool born=P::WaitFor("crystals appearing in the host world",20,[&]{return Sample(row).ids!=before.ids;},false);
            Sleep(3400);
            after=Sample(row);
            for (auto id:before.ids) after.ids.erase(id);
            P::Mark(key("settled").c_str(),born?Evidence(after):"missing");
            crystalSettled=born;
        } else {
            std::string settled;
            if (P::AwaitText(key("settled").c_str(),settled,35) && settled!="missing")
                crystalSettled=P::WaitFor("surviving crystal IDs",12,[&] {
                    after=Sample(row);
                    for (auto id:before.ids) after.ids.erase(id);
                    return after.readable && Equal(row,after,settled);
                },false);
        }
    }
    if (host && row.effect==Effect::Dish) {
        // The dish breaks at dispatch; the second volume is armed only after the
        // remote pawn enters the first. Keep the guest there until the host sees it.
        P::WaitFor("fakeGrays second native volume armed",12,[] {
            bool armed=false;
            OnGameThread([&]{
                void* zone=ue_wrap::keyed_objects::Resolve(L"EdWLFGnN6HE46ywMb29mSw");
                int off=-1; uint8_t mask=0;
                if (zone && R::FindBoolProperty(R::ClassOf(zone),L"IsActive",off,mask))
                    armed=(*reinterpret_cast<uint8_t*>(static_cast<char*>(zone)+off)&mask)!=0;
            });
            return armed;
        },false);
        P::Mark(key("armed_checked").c_str());
    } else if (!host && row.effect==Effect::Dish) P::Await(key("armed_checked").c_str(),18);
    const bool observed=row.effect==Effect::Crystals ? placed && crystalSettled : placed && P::WaitFor("native shared event outcome",27,[&] {return Observe(row,before,after);},false);
    if (observed && bornId) {
        std::vector<unsigned> born;
        for (auto id : after.ids) if (!before.ids.count(id)) born.push_back(id);
        if (born.size() == 1) *bornId = born.front();
    }
    const auto observedAt=GetTickCount64();
    UE_LOGI("random-pair: %s %s observed=%d uptime=%llu before=[%s] after=[%s]",row.name,host?"host":"client",
        observed,observedAt,Evidence(before).c_str(),Evidence(after).c_str());
    if (!host) {
        P::Mark(key("read").c_str(),observed ? Evidence(after) : "missing");
        return observed;
    }
    std::string peer;
    P::AwaitText(key("read").c_str(),peer,36); // both processes sampled independently
    const bool ok=observed && Equal(row,after,peer);
    UE_LOGI("random-pair: RESULT %s %s host=[%s] client=[%s]",row.name,ok?"MATCH":"UNCONFIRMED",Evidence(after).c_str(),peer.c_str());
    return ok;
}
}
void RunSleepEvents(bool host) {
    unsigned matches=0,expected=0;
    const std::string only=coop::config::ReadEnv("VOTVCOOP_WAKE_CASE");
    for (bool tree:{true,false}) {
        if ((only=="bed" && tree) || (only=="tree" && !tree)) continue;
        ++expected;
        const std::string name=tree ? "treehouseSleep" : "bedEvent";
        auto k=[&](const char* phase){return name+"_"+phase;};
        ue_wrap::FVector initial{}, goal{};
        ue_wrap::CachedObjRef usedBed;
        bool prepared=false;
        OnGameThread([&] {
            auto* pawn=coop::players::Registry::Get().Local();
            if (!pawn || !E::TryGetActorLocation(pawn,initial)) return;
            if (host) {prepared=true; return;}
            auto* bed=ue_wrap::keyed_objects::Resolve(L"3R-I8y-1YtCR4SrUuBLl-Q");
            ue_wrap::FVector at{};
            if (!bed || !E::TryGetActorLocation(bed,at)) return;
            usedBed.Set(bed);
            // The +X side of the placed bunk intersects a wall. Landing there invokes
            // the native personal backrooms visit. Approach on real walkable ground.
            const auto bedLocation=at;
            const float half=E::GetActorCharacterHalfHeight(pawn);
            if (!(half>0.f && half<170.f)) return;
            bool walkable=false;
            const ue_wrap::FVector offsets[]={{-220.f,0.f,0.f},{0.f,220.f,0.f},{0.f,-220.f,0.f},{240.f,0.f,0.f}};
            for (const auto& delta:offsets) {
                ue_wrap::FVector target{bedLocation.X+delta.X,bedLocation.Y+delta.Y,bedLocation.Z},floor{};
                if (!E::ProjectToNav(pawn,target,{85.f,85.f,410.f},&floor)) continue;
                floor.Z+=half+4.f;
                if (Distance(floor,bedLocation)>=380.f) continue;
                at=floor; walkable=true;break;
            }
            if (!walkable) {
                UE_LOGW("sleep-pair: no walkable approach beside the keyed bunk");
                return;
            }
            auto* movement=Member(pawn,L"CharacterMovement");
            ue_wrap::ParamFrame hold(movement?R::FindDispatchFunctionCached(R::ClassOf(movement),L"DisableMovement"):nullptr);
            if (!hold.valid() || !ue_wrap::Call(movement,hold)) return;
            if (!coop::teleport_client::ApplyLocally({at.X,at.Y,at.Z,0.f,0.f,0.f})) return;
            ue_wrap::FVector actual{};
            if (!E::TryGetActorLocation(pawn,actual)) return;
            UE_LOGI("sleep-pair: guest at %.0f %.0f %.0f beside bed at %.0f %.0f %.0f",
                actual.X,actual.Y,actual.Z,bedLocation.X,bedLocation.Y,bedLocation.Z);
            if (Distance(actual,at)>100.f) return;
            ue_wrap::vitals::Write(ue_wrap::vitals::Field::Sleep,70.f);
            ue_wrap::vitals::Write(ue_wrap::vitals::Field::Food,75.f);
            prepared=true;
        });
        if (host) {
            if (!P::Await(k("near_bed").c_str(),180)) return;
            ue_wrap::FVector remoteAt{},bedAt{};
            bool close=P::WaitFor("remote body next to the same placed bed",25,[&] {
                bool ok=false; OnGameThread([&] {
                    auto* remote=coop::players::Registry::Get().Puppet(1);
                    auto* bed=ue_wrap::keyed_objects::Resolve(L"3R-I8y-1YtCR4SrUuBLl-Q");
                    ok=remote && bed && E::TryGetActorLocation(remote->GetActor(),remoteAt) &&
                        E::TryGetActorLocation(bed,bedAt) && Distance(remoteAt,bedAt)<400.f;
                });return ok;
            },false);
            UE_LOGI("sleep-pair: host read guest at %.0f %.0f %.0f bed at %.0f %.0f %.0f",
                remoteAt.X,remoteAt.Y,remoteAt.Z,bedAt.X,bedAt.Y,bedAt.Z);
            P::Mark(k("can_rest").c_str(),close?"near":"far");
        }
        if (!host) {
            P::Mark(k("near_bed").c_str());
            std::string placement;
            if (!P::AwaitText(k("can_rest").c_str(),placement,40)) return;
            prepared=prepared && placement=="near";
            bool sleeping=false;
            OnGameThread([&] {
                if (prepared && usedBed.Get()) sleeping=ue_wrap::sleep::CallSleep(usedBed.Get()) && ue_wrap::sleep::IsSleeping();
            });
            P::Mark(k("rest").c_str(),sleeping?"ok":"refused");
            std::string dest;
            if (!P::AwaitText(k("armed").c_str(),dest,95)) return;
            std::istringstream coords(dest);
            bool armed=static_cast<bool>(coords>>goal.X>>goal.Y>>goal.Z);
            Sleep(900);
            OnGameThread([&] {
                auto* gm=ue_wrap::world_singleton::Gamemode();
                if (!gm || !ue_wrap::sleep::IsSleeping()) return;
                ue_wrap::ParamFrame wake(R::FindDispatchFunctionCached(R::ClassOf(gm),L"wakeup"));
                if (wake.valid()) ue_wrap::Call(gm,wake);
            });
            ue_wrap::FVector actual{},bedAt{};
            const bool arrived=armed && sleeping && P::WaitFor("waking guest at the native destination",15,[&] {
                bool ok=false;
                OnGameThread([&] {
                    void* pawn=coop::players::Registry::Get().Local();
                    ok=pawn && E::TryGetActorLocation(pawn,actual) && Distance(actual,goal)<165.f;
                    if (!tree && ok) ok=usedBed.Get() && E::TryGetActorLocation(usedBed.Get(),bedAt)
                        && Distance(bedAt,{goal.X,goal.Y+100.f,goal.Z-80.f})<150.f;
                });
                return ok;
            },false);
            UE_LOGI("sleep-pair: %s sleeping=%d target=[%s] guest=(%.0f %.0f %.0f) bed=(%.0f %.0f %.0f)",
                name.c_str(),sleeping,dest.c_str(),actual.X,actual.Y,actual.Z,bedAt.X,bedAt.Y,bedAt.Z);
            P::Mark(k("result").c_str(),arrived?"ok":"missing");
            continue;
        }
        std::string rest;
        if (!P::AwaitText(k("rest").c_str(),rest,210)) return;
        const bool resting=rest=="ok" && P::WaitFor("host received the guest's bed rest",18,[&] {
            bool ok=false; OnGameThread([&]{ok=coop::sleep_sync::PeerState(1)==coop::net::SleepPeerState::Resting;}); return ok;
        },false);
        std::wstring w(name.begin(),name.end());
        if (resting) coop::event_fire_sync::HostFire(coop::event_fire_sync::FireKind::SpecialEvent,w,L"None");
        const bool armed=resting && P::WaitFor("host native sleep controller and target",10,[&] {
            bool ok=false;
            OnGameThread([&] {
                void* controller=ue_wrap::world_singleton::Find(tree?L"event_arirTreehouseSleep_C":L"bedEvent_C");
                if (!controller) return;
                if (tree) {
                    auto* pillow=Member(ue_wrap::keyed_objects::Resolve(L"treehouse"),L"spawnPillow4_5");
                    if (pillow && E::TryGetComponentLocation(pillow,goal)) {goal.Z+=100.f;ok=true;}
                } else if (E::TryGetActorLocation(controller,goal)) {goal.Y-=100.f;goal.Z+=80.f;ok=true;}
            });return ok;
        },false);
        std::ostringstream out;
        if (armed) out<<goal.X<<' '<<goal.Y<<' '<<goal.Z;
        P::Mark(k("armed").c_str(),armed?out.str():"unavailable");
        std::string guest;
        if (!P::AwaitText(k("result").c_str(),guest,38)) return;
        ue_wrap::FVector witness{};
        bool stayed=false;
        OnGameThread([&] {
            auto* pawn=coop::players::Registry::Get().Local();
            stayed=pawn && E::TryGetActorLocation(pawn,witness) && Distance(initial,witness)<200.f;
        });
        bool ok=armed && stayed && guest=="ok";
        UE_LOGI("sleep-pair: RESULT %s %s rest=%s armed=%d witnessStayed=%d guest=%s",
            name.c_str(),ok?"MATCH":"UNCONFIRMED",rest.c_str(),armed,stayed,guest.c_str());
        matches+=ok;
    }
    if (host) coop::rig_verdict::Say("sleep-events",matches==expected ? coop::rig_verdict::Outcome::Pass : coop::rig_verdict::Outcome::Fail,
        "%u/%u guest wake events with awake witness",matches,expected);
}

bool CheckTrapSnapshot(bool host,const Row* rows,size_t count) {
    if (host) {
        if (!P::Await("traps_new_process",240)) return false;
    } else P::Mark("traps_new_process");
    bool all=true;
    for (size_t i=0;i<count;++i) {
        const auto& row=rows[i];
        if (row.effect==Effect::Follower) continue; // AI can end independently during a process restart.
        std::string key=std::string("rejoin_")+row.name, peer;
        bool ok=false;
        if (host) {
            const State now=Sample(row);
            State desired=now;
            if (row.effect==Effect::Keypad) desired.value=0; // a fresh client must hear no past false-entry sound
            P::Mark((key+"_host").c_str(),Evidence(desired));
            ok=now.readable && P::AwaitText((key+"_client").c_str(),peer,40) && peer=="ok";
            if (row.effect==Effect::Egg) ok=ok && now.ids.size()==1;
            if (row.effect==Effect::Figures) ok=ok && now.ids.size()==2;
            if (row.effect==Effect::Dish) ok=ok && now.value==1;
            if (row.effect==Effect::Vent) ok=ok && now.value==0;
            UE_LOGI("random-rejoin: %s %s host=[%s]",row.name,ok?"MATCH":"UNCONFIRMED",Evidence(now).c_str());
        } else {
            if (!P::AwaitText((key+"_host").c_str(),peer,70)) return false;
            State actual;
            ok=P::WaitFor("current host outcomes in a new process",24,[&] {
                actual=Sample(row); return actual.readable&&Equal(row,actual,peer);
            },false);
            UE_LOGI("random-rejoin: %s read=[%s]",row.name,Evidence(actual).c_str());
            P::Mark((key+"_client").c_str(),ok?"ok":"missing");
        }
        all=all&&ok;
    }
    return all;
}
// Exercise the real pickup and drop paths of the egg created by the keyed volume.
static void RunEggPickup(bool host) {
    const auto* egg = std::find_if(std::begin(traps),std::end(traps),[](const Row& row) { return row.effect==Effect::Egg; });
    if (egg==std::end(traps)) return;
    unsigned born = 0;
    bool live = Run(*egg,host,&born) && born != 0;
    const auto eggClass = [](void* actor) {
        return actor && R::IsLive(actor) && R::NameEquals(R::NameOf(R::ClassOf(actor)),L"prop_arirEgg_C");
    };
    const auto hand = [&] {
        bool held = false;
        OnGameThread([&] {
            void* actor = host ? coop::hand_item::MirrorActorForSlot(1) : coop::hand_item::LocalHandActor();
            held = eggClass(actor);
        });
        return held;
    };
    if (!host && live) {
        const auto moveToEgg = [&] {
            bool moved = false;
            OnGameThread([&] {
                auto* element = EL::Registry::Get().Get(static_cast<EL::ElementId>(born));
                auto* actor = element ? element->GetActor() : nullptr;
                ue_wrap::FVector at{};
                if (eggClass(actor) && E::TryGetActorLocation(actor,at))
                    moved = coop::teleport_client::ApplyLocally({at.X,at.Y,at.Z+100.f,0.f,0.f,0.f});
            });
            return moved;
        };
        live = moveToEgg();
        Sleep(1000);
        OnGameThread([&] {
            auto* element = EL::Registry::Get().Get(static_cast<EL::ElementId>(born));
            void* actor = element ? element->GetActor() : nullptr;
            auto* player = coop::players::Registry::Get().Local();
            bool collected = false;
            if (live && eggClass(actor) && player) E::CallMainPlayerHoldObject(player,actor,collected);
        });
    }
    bool held = live && P::WaitFor("event egg in the guest's hand",12,hand,false);
    if (host) P::Mark("egg_witness",held?"held":"missing");
    else {
        std::string witness;
        P::AwaitText("egg_witness",witness,20);
        std::wstring dropped;
        if (held) OnGameThread([&] {
            auto* player = coop::players::Registry::Get().Local();
            if (!player) return;
            ue_wrap::ParamFrame f(R::FindDispatchFunctionCached(R::ClassOf(player),L"simulateDrop"));
            if (!f.valid() || !f.Set<bool>(L"dontWakeup",false) || !f.Set<bool>(L"place",true) ||
                !f.Set<bool>(L"dontCollect",true) || !ue_wrap::Call(player,f)) return;
            void* actor=E::ReadMainPlayerDroppedItem(player);
            if (eggClass(actor)) dropped=ue_wrap::prop::GetInteractableKeyString(actor);
        });
        P::Mark("egg_dropped",dropped.empty()?"missing":std::string(dropped.begin(),dropped.end()));
    }
    std::string dropKey;
    bool dropKnown=P::AwaitText("egg_dropped",dropKey,30) && !dropKey.empty() && dropKey!="missing";
    const std::wstring key(dropKey.begin(),dropKey.end());
    unsigned finalId=0;
    bool settled=dropKnown && P::WaitFor("one keyed dropped egg outside the hand",14,[&] {
        if (hand()) return false;
        size_t matches=0;
        OnGameThread([&] {
            std::vector<EL::Registry::ActorIdPair> actors;
            EL::Registry::Get().SnapshotActorsByType(EL::ElementType::Prop,actors);
            for (const auto& a : actors)
                if (EL::Registry::IsAllowedHostAllocatedEid(a.id) && R::IsLiveByIndex(a.actor,a.internalIdx) &&
                    W::WorldOf(a.actor)==W::CurrentWorld() && eggClass(a.actor) &&
                    ue_wrap::prop::GetInteractableKeyString(a.actor)==key) { ++matches; finalId=a.id; }
        });
        return matches==1;
    },false);
    const auto result=std::to_string(born)+"/"+std::to_string(finalId);
    if (!host) P::Mark("egg_finished",held && settled ? result : "missing");
    else {
        std::string peer;
        bool agreed=P::AwaitText("egg_finished",peer,25) && peer==result;
        coop::rig_verdict::Say("egg-pickup",live && held && settled && agreed ? coop::rig_verdict::Outcome::Pass : coop::rig_verdict::Outcome::Fail,
            "guest hand observed=%d settled=%d key=%s birth/drop=%s client=%s",held,settled,dropKey.c_str(),result.c_str(),peer.c_str());
    }
}

void RunRandomTraps(bool host,bool vehicle) {
    if (!vehicle && coop::config::ReadEnv("VOTVCOOP_EGG_PICKUP")=="1") { RunEggPickup(host); return; }
    const Row* rows=vehicle ? cars : traps;
    const size_t count=vehicle ? std::size(cars) : std::size(traps);
    const bool cold=coop::config::ReadEnv("VOTVCOOP_TRAPS_COLD")=="1";
    if (!host && cold && coop::config::ReadEnv("VOTVCOOP_TRAPS_RETURN")=="1") {
        CheckTrapSnapshot(false,rows,count);
        return;
    }
    unsigned passed=0;
    for (size_t i=0;i<count;++i) passed+=Run(rows[i],host);
    if (!host && cold) {UE_LOGI("random-pair: client ready for cold rejoin");return;}
    const bool restored=!cold || CheckTrapSnapshot(true,rows,count);
    if (host) coop::rig_verdict::Say(vehicle?"random-atv":"random-traps",
        passed==count && restored?coop::rig_verdict::Outcome::Pass:coop::rig_verdict::Outcome::Fail,
        "%u/%zu native outcomes matched across both worlds; rejoin=%s",passed,count,cold?(restored?"pass":"fail"):"skipped");
}
}
