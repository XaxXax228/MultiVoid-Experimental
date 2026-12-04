#include "harness/autotest.h"
#include "disc_drills.h"
#include "coop/session/rig_verdict.h"
#include "coop/world/black_fog_sync.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/world/world_singleton.h"

namespace harness::autotest {
DWORD WINAPI BlackFogThread(LPVOID) {
    namespace PS=peer_signal;
    namespace RV=coop::rig_verdict;
    namespace R=ue_wrap::reflection;
    constexpr const char* tag="black-fog";
    if (!PS::Begin(tag)) return 0;
    const bool host=!IsClientRole();
    if (!(host ? disc_drill::HostWorldUp() : disc_drill::ClientJoined())) return 0;
    if (host) {
        if (!PS::Await("fog_ready",240)) return 0;
        bool called=false;
        disc_drill::OnGameThread([&] {
            void* gm=ue_wrap::world_singleton::Gamemode();
            if (!gm) return;
            ue_wrap::ParamFrame f(R::FindDispatchFunctionCached(R::ClassOf(gm),L"spawnBlackFog"));
            called=f.valid() && ue_wrap::Call(gm,f);
        });
        if (!called) { RV::Say(tag,RV::Outcome::Invalid,"native spawn unavailable"); return 0; }
    } else PS::Mark("fog_ready");
    const bool dense=PS::WaitFor("native black fog postprocess alpha above 0.92",60,[&] {
        bool pass=false;
        disc_drill::OnGameThread([&] {
            if (host) {
                void* fog=ue_wrap::world_singleton::Find(L"blackFog_C");
                static R::InstanceOffset speed(L"spd");
                const int off=fog ? speed.Of(fog) : -1;
                if (off>=0) *reinterpret_cast<float*>(static_cast<uint8_t*>(fog)+off)=5.f;
            }
            bool present=false;float alpha=0;
            pass=coop::black_fog_sync::Inspect(present,alpha) && present && alpha>=0.92f;
        });
        return pass;
    },false);
    if (!host) PS::Mark("fog_dense",dense?"ok":"missed");
    if (host) {
        std::string peer;
        if (!PS::AwaitText("fog_dense",peer,75) || !dense || peer!="ok") {
            RV::Say(tag,RV::Outcome::Fail,"dense postprocess host=%d client=%s",int(dense),peer.c_str());return 0;
        }
        bool shortened=PS::WaitFor("host native hold phase",15,[] {
            bool done=false;
            disc_drill::OnGameThread([&] {
                void* fog=ue_wrap::world_singleton::Find(L"blackFog_C");
                static R::InstanceOffset timer(L"a");
                const int off=fog ? timer.Of(fog) : -1;
                if (off<0) return;
                auto& left=*reinterpret_cast<float*>(static_cast<uint8_t*>(fog)+off);
                if (left>3.f) { left=2.f;done=true; }
            });
            return done;
        },false);
        if (!shortened) { RV::Say(tag,RV::Outcome::Invalid,"native 180s hold was never reached"); return 0; }
    }
    const bool ended=dense && PS::WaitFor("native postprocess gone",30,[] {
        bool gone=false;
        disc_drill::OnGameThread([&] { bool active=false;float a=0;gone=coop::black_fog_sync::Inspect(active,a) && !active; });
        return gone;
    },false);
    if (!host) { PS::Mark("fog_clear",ended?"ok":"missed");return 0; }
    std::string peer;
    PS::AwaitText("fog_clear",peer,35);
    RV::Say(tag,ended && peer=="ok" ? RV::Outcome::Pass : RV::Outcome::Fail,
        "dense postprocess on both peers; cleanup host=%d client=%s",int(ended),peer.c_str());
    return 0;
}
}
