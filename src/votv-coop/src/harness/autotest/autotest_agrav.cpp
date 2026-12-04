#include "harness/autotest.h"
#include "disc_drills.h"
#include "coop/config/config.h"
#include "coop/session/rig_verdict.h"
#include "coop/world/agrav_sync.h"
#include "coop/world/event_fire_sync.h"
#include "coop/props/prop_lifecycle.h"
#include "coop/element/registry.h"
#include "ue_wrap/actors/prop.h"
#include "coop/net/wire_key_util.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/world/world_singleton.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/actors/sleep.h"
#include <cmath>
#include <algorithm>
#include <limits>
#include <sstream>
#include <iomanip>

namespace harness::autotest {
namespace {
UE_FACT_FN(kGather,"agrav_drill",L"trigger_agrav_C",L"gaher",Declared);
bool fixtureArmed=false;
ue_wrap::CachedObjRef testRock;
ue_wrap::script_gate::Verdict PutFixture(const ue_wrap::script_gate::Call& call) {
    if (!fixtureArmed) return ue_wrap::script_gate::Verdict::Run;
    fixtureArmed=false;
    namespace E=ue_wrap::engine;
    void* camera=ue_wrap::world_singleton::Find(L"PlayerCameraManager");
    void* pawn=coop::players::Registry::Get().Local();
    void* cls=ue_wrap::asset_load::LoadObjectByPath(L"/Game/objects/prop_rock.prop_rock_C");
    static ue_wrap::reflection::InstanceOffset bounds(L"bounds");
    const int off=bounds.Of(call.object);
    void* box=off>=0 ? *reinterpret_cast<void**>(static_cast<uint8_t*>(call.object)+off) : nullptr;
    ue_wrap::FVector at{}, center{};
    if (cls && camera && pawn && box && E::TryGetComponentLocation(box,center) &&
        E::SetActorLocation(pawn,center) && E::SetActorLocation(camera,center) &&
        E::TryGetActorLocation(camera,at) && std::abs(at.Z-center.Z)<5) {
        at.X+=150;at.Z+=25;
        if (void* stone=E::SpawnActor(cls,at)) {
            testRock.Set(stone);
            coop::prop_lifecycle::ExpressSpawnedProp(stone);
            UE_LOGI("agrav: placed the test rock before the real overlap at %.0f %.0f %.0f eid=%u",
                at.X,at.Y,at.Z,unsigned(coop::element::Registry::Get().EidForActor(stone)));
        }
    }
    return ue_wrap::script_gate::Verdict::Run;
}
// Read real world actors after the encounter; receiving a position packet alone
// does not prove the game left the prop at that position.
void CaptureRestingProps(bool host) {
    if (coop::config::ReadEnv("VOTVCOOP_AGRAV_POSITION_AUDIT")!="1") return;
    if (host) {
        if (!peer_signal::Await("agrav_measure_ready",35)) return;
        ::Sleep(12000);
        peer_signal::Mark("agrav_measure_now");
    } else {
        peer_signal::Mark("agrav_measure_ready");
        if (!peer_signal::Await("agrav_measure_now",55)) return;
    }
    std::ostringstream data;
    data<<std::fixed<<std::setprecision(2);
    disc_drill::OnGameThread([&] {
        std::vector<coop::element::Registry::ActorIdPair> actors;
        coop::element::Registry::Get().SnapshotActorsByType(coop::element::ElementType::Prop,actors);
        for (const auto& row:actors) {
            if (!coop::element::Registry::IsAllowedHostAllocatedEid(row.id) ||
                !ue_wrap::reflection::IsLiveByIndex(row.actor,row.internalIdx)) continue;
            ue_wrap::FVector at{};
            if (!ue_wrap::engine::TryGetActorLocation(row.actor,at)) continue;
            const auto velocity=ue_wrap::engine::GetActorVelocity(row.actor);
            data<<row.id<<'/'<<at.X<<'/'<<at.Y<<'/'<<at.Z<<'/'
                <<std::hypot(velocity.X,velocity.Y,velocity.Z)<<'/'
                <<coop::net::FnvKey(ue_wrap::prop::GetInteractableKeyString(row.actor))<<';';
        }
    });
    peer_signal::Mark(host?"agrav_positions_host":"agrav_positions_client",data.str());
}
}
DWORD WINAPI AgravThread(LPVOID) {
    namespace PS = peer_signal;
    namespace RV = coop::rig_verdict;
    namespace A = coop::agrav_sync;
    namespace E = ue_wrap::engine;
    constexpr const char* tag = "agrav";
    if (!PS::Begin(tag)) return 0;
    const bool host = !IsClientRole();
    const bool rejoin = !host && coop::config::ReadEnv("VOTVCOOP_AGRAV_REJOIN") == "1";
    if (!(host ? disc_drill::HostWorldUp() : disc_drill::ClientJoined())) return 0;
    A::View view{};
    auto phase = [&](bool on, int seconds) {
        return PS::WaitFor(on ? "ship visible, camera light and hover active" : "ship, camera light and hover cleared",
            seconds, [&] {
                bool match = false;
                disc_drill::OnGameThread([&] {
                    match = A::Inspect(view) && (on ? view.cloak >= 0.95f : view.cloak <= 0.01f)
                        && view.light == on && view.hover == on;
                    if (match && on) {
                        float outer = 0.f, inner = 0.f;
                        const bool measured = A::InspectHull(outer, inner);
                        const float amplitude = inner * 1.25f;
                        match = measured && inner > 0.01f && inner <= 0.801f &&
                                std::abs(outer - amplitude * amplitude * amplitude) <= 0.015f;
                        if (match) UE_LOGI("agrav: native hull materials outer=%.4f inner=%.4f", outer, inner);
                    }
                });
                return match;
            }, false);
    };
    if (!rejoin && !phase(false, 60)) {
        RV::Say(tag, RV::Outcome::Invalid, "initial scene unreadable or already active"); return 0;
    }
    if (!host && !rejoin) PS::Mark("agrav_ready");
    if (host) {
        if (!PS::Await("agrav_ready", 240)) return 0;
        bool inside = false;
        disc_drill::OnGameThread([&] {
            fixtureArmed=ue_wrap::script_gate::WatchName(kGather,0x41475256,&PutFixture,nullptr);
            void* pawn = coop::players::Registry::Get().Local();
            void* scene = ue_wrap::world_singleton::Find(L"trigger_agrav_C");
            if (!pawn || !scene) return;
            static ue_wrap::reflection::InstanceOffset bounds(L"bounds");
            const int off = bounds.Of(scene);
            if (off < 0) return;
            void* box = *reinterpret_cast<void**>(static_cast<uint8_t*>(scene) + off);
            ue_wrap::FVector center{};
            static ue_wrap::reflection::InstanceOffset movement(L"CharacterMovement");
            const int movementOff=movement.Of(pawn);
            void* cmc=movementOff>=0 ? *reinterpret_cast<void**>(static_cast<uint8_t*>(pawn)+movementOff) : nullptr;
            if (!cmc || !ue_wrap::reflection::IsLive(cmc)) return;
            ue_wrap::ParamFrame fly(ue_wrap::reflection::FindDispatchFunctionCached(ue_wrap::reflection::ClassOf(cmc),L"SetMovementMode"));
            if (!fly.valid() || !fly.Set<uint8_t>(L"NewMovementMode",5) || !ue_wrap::Call(cmc,fly)) return;
            inside = box && E::TryGetComponentLocation(box, center) && E::SetActorLocation(pawn, center);
            UE_LOGI("agrav: host entering event bounds (%.0f,%.0f,%.0f)",center.X,center.Y,center.Z);
        });
        bool cameraReady = inside && PS::WaitFor("the base camera before the native physics query",20,[&] {
            bool ready=false;
            disc_drill::OnGameThread([&] {
                void* camera=ue_wrap::world_singleton::Find(L"PlayerCameraManager");
                void* pawn=coop::players::Registry::Get().Local();
                ue_wrap::FVector at{}, body{};
                ready=camera && pawn && E::TryGetActorLocation(camera,at) && E::TryGetActorLocation(pawn,body) &&
                    at.Z>6100 && at.Z<8500 && std::abs(at.X+775)<1500 && std::abs(at.Y-1385)<1500 &&
                    std::abs(at.Z-body.Z)<350;
            });
            return ready;
        },false);
        if (!cameraReady || !coop::event_fire_sync::HostFire(coop::event_fire_sync::FireKind::RunEvent, L"agrav", L"None")) {
            RV::Say(tag, RV::Outcome::Invalid, "could not enter bounds and fire the native row"); return 0;
        }
    }
    bool began = false;
    if (rejoin) {
        PS::Mark("agrav_rejoined_world");
        std::string snapshot;
        if (PS::AwaitText("agrav_expected_phase",snapshot,90)) {
            float expected=0;
            std::istringstream input(snapshot);
            if (input>>expected && expected>0.01f) {
                began=PS::WaitFor("restored at the host's current phase",25,[&] {
                    bool matches=false;
                    disc_drill::OnGameThread([&] {
                        matches=A::Inspect(view) && view.cloak>0.01f && std::abs(view.cloak-expected)<0.12f &&
                            view.light && view.hover;
                    });
                    return matches;
                },false);
            }
        }
    } else began = phase(true, 160);
    bool motion=false;
    if (began && !rejoin) {
        std::string sample;
        if (host) {
            // A newly spawned rock first drops to the floor. A busy base can take
            // over a minute to select it from the native overlap (observed at 84 s on a populated save).
            float lowestZ = (std::numeric_limits<float>::max)();
            PS::WaitFor("native test rock rising",180,[&] {
                disc_drill::OnGameThread([&] {
                    void* stone=testRock.Get();
                    ue_wrap::FVector at{};
                    if (!stone || !E::TryGetActorLocation(stone,at)) return;
                    lowestZ = (std::min)(lowestZ,at.Z);
                    if (at.Z-lowestZ<45.f) return;
                    void* part = E::RootComponentOf(stone);
                    if (!part) return;
                    namespace R = ue_wrap::reflection;
                    ue_wrap::ParamFrame gravity(R::FindDispatchFunctionCached(R::ClassOf(part),L"IsGravityEnabled"));
                    if (!gravity.valid() || !ue_wrap::Call(part,gravity) || gravity.Get<bool>(L"ReturnValue")) return;
                    auto id=coop::element::Registry::Get().EidForActor(stone);
                    if (!coop::element::Registry::IsAllowedHostAllocatedEid(id)) return;
                    std::ostringstream out;
                    out<<std::setprecision(9)<<id<<' '<<at.X<<' '<<at.Y<<' '<<at.Z;
                    sample=out.str();
                });
                return !sample.empty();
            },false);
            PS::Mark("agrav_motion",sample.empty()?"none":sample);
            std::string result;
            motion=PS::AwaitText("agrav_motion_read",result,28) && result=="ok";
        } else if (PS::AwaitText("agrav_motion",sample,205)) {
            unsigned id=0;ue_wrap::FVector want{};
            std::istringstream in(sample);
            if (in>>id>>want.X>>want.Y>>want.Z) motion=PS::WaitFor("same airborne rock on the client",12,[&] {
                bool good=false;
                disc_drill::OnGameThread([&] {
                    void* stone=coop::element::LivePropActor(id);ue_wrap::FVector at{};
                    if (!stone || !E::TryGetActorLocation(stone,at)) return;
                    float x=at.X-want.X,y=at.Y-want.Y,z=at.Z-want.Z;
                    good=x*x+y*y+z*z<35.f*35.f;
                });
                return good;
            },false);
            PS::Mark("agrav_motion_read",motion?"ok":"missed");
        }
        UE_LOGI("agrav: airborne rock sample '%s', matched=%d",sample.c_str(),int(motion));
    }
    UE_LOGI("agrav: %s active=%d readback cloak=%.3f camera=%d sound=%d",
        host ? "host" : "client", int(began), view.cloak, int(view.light), int(view.hover));
    if (began && rejoin) PS::Mark("agrav_restored");
    if (began && host && coop::config::ReadEnv("VOTVCOOP_AGRAV_COLD") == "1") {
        // Keep this short phase open while a second client process boots on the test machine.
        disc_drill::OnGameThread([] { ue_wrap::sleep::SetGlobalTimeDilation(0.1f); });
        bool restored=false;
        if (PS::Await("agrav_rejoined_world",140)) {
            A::View current{};
            disc_drill::OnGameThread([&] {A::Inspect(current);});
            PS::Mark("agrav_expected_phase",std::to_string(current.cloak));
            restored=PS::Await("agrav_restored",45);
        }
        disc_drill::OnGameThread([] { ue_wrap::sleep::SetGlobalTimeDilation(1.f); });
        if (!restored) { RV::Say(tag, RV::Outcome::Fail, "new process missed active scene"); return 0; }
    }
    const bool ended = began && phase(false, 240);
    UE_LOGI("agrav: %s ended=%d readback cloak=%.3f camera=%d sound=%d",
        host ? "host" : "client", int(ended), view.cloak, int(view.light), int(view.hover));
    if (ended) CaptureRestingProps(host);
    if (!host) { PS::Mark("agrav_client_done", ended ? "ok" : "missed"); return 0; }
    std::string peer;
    PS::AwaitText("agrav_client_done", peer, 90);
    unsigned lifted=0,released=0;
    disc_drill::OnGameThread([&]{A::NativeGravityEdges(lifted,released);});
    RV::Say(tag, ended && peer == "ok" && motion && lifted && released ? RV::Outcome::Pass : RV::Outcome::Fail,
        "host lifecycle=%d, client lifecycle=%s, native lift=%u release=%u, airborne test rock=%d",
        int(ended), peer.c_str(), lifted, released,int(motion));
    return 0;
}
}
