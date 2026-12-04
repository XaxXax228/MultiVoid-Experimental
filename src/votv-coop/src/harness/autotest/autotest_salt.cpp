// Read the actual pile and physical heart from both worlds, including unregistered duplicates.
#include "harness/autotest.h"
#include "disc_drills.h"
#include "coop/config/config.h"
#include "coop/element/registry.h"
#include "coop/session/rig_verdict.h"
#include "coop/world/event_fire_sync.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"

#include <cmath>
#include <chrono>
#include <string>

namespace harness::autotest {
namespace {
namespace R = ue_wrap::reflection;
namespace OI = ue_wrap::object_index;
namespace W = ue_wrap::world_identity;
namespace EL = coop::element;
namespace PS = peer_signal;
namespace RV = coop::rig_verdict;
constexpr const char* kTag = "salt-event";

struct Sample {
    void* world = nullptr;
    unsigned piles = 0, hearts = 0;
    unsigned pileId = EL::kInvalidId, heartId = EL::kInvalidId;
    bool Complete() const {
        return piles == 1 && hearts == 1 && EL::Registry::IsAllowedHostAllocatedEid(pileId) &&
               EL::Registry::IsAllowedHostAllocatedEid(heartId) && pileId != heartId;
    }
    std::string Text() const {
        return std::to_string(piles) + "/" + std::to_string(pileId) + " " +
               std::to_string(hearts) + "/" + std::to_string(heartId);
    }
};

Sample Read() {
    Sample sample;
    disc_drill::OnGameThread([&] {
        sample.world = W::CurrentWorld();
        if (!sample.world) return;
        auto visit = [](void* ctx, void* obj, int32_t idx) {
            if (R::SlotFlags(idx) & (R::slot_flags::Dying | R::slot_flags::NotYetReadable)) return;
            auto& s = *static_cast<Sample*>(ctx);
            if (R::NameStartsWith(R::NameOf(obj), L"Default__")) return;
            const bool prop = R::NameEquals(R::NameOf(R::ClassOf(obj)), L"prop_C");
            if (prop && !R::NameEquals(ue_wrap::prop::GetPropName(obj), L"goregib_o_4")) return;
            if (W::WorldOf(obj) != s.world) return;
            ue_wrap::FVector at{};
            if (!ue_wrap::engine::TryGetActorLocation(obj, at)) return;
            const float radius = prop ? 1000.f : 1.f;
            if (std::fabs(at.X + 54739.f) > radius || std::fabs(at.Y + 5937.f) > radius ||
                std::fabs(at.Z - 17228.9f) > radius) return;
            const auto id = EL::Registry::Get().EidForActor(obj);
            if (prop) { ++s.hearts; s.heartId = id; }
            else { ++s.piles; s.pileId = id; }
        };
        if (void* cls = OI::ClassByName(L"saltpile_C")) OI::ForEachInstance(cls, visit, &sample);
        if (void* cls = OI::ClassByName(L"prop_C")) OI::ForEachInstance(cls, visit, &sample);
    });
    return sample;
}
}  // namespace

DWORD WINAPI SaltEventThread(LPVOID) {
    if (!PS::Begin(kTag)) return 0;
    const bool host = !IsClientRole();
    if (!(host ? disc_drill::HostWorldUp() : disc_drill::ClientJoined())) return 0;
    const bool rejoin = !host && coop::config::ReadEnv("VOTVCOOP_SALT_REJOIN") == "1";
    if (!rejoin) {
        const auto initial = Read();
        if (!initial.world || initial.piles || initial.hearts) {
            RV::Say(kTag, RV::Outcome::Invalid, "fixture already contains event objects: %s", initial.Text().c_str());
            return 0;
        }
        if (!host) PS::Mark("salt_ready");
        else {
            if (!PS::Await("salt_ready", 240)) return 0;
            if (!coop::event_fire_sync::HostFire(coop::event_fire_sync::FireKind::RunEvent, L"salt", L"None")) {
                RV::Say(kTag, RV::Outcome::Invalid, "host fire refused"); return 0;
            }
        }
    }
    Sample sample;
    std::chrono::steady_clock::time_point since{};
    std::chrono::steady_clock::time_point next{};
    std::string previous;
    const bool appeared = PS::WaitFor("one pile and one named heart with host eids", 90, [&] {
        const auto now = std::chrono::steady_clock::now();
        if (now < next) return false;
        next = now + std::chrono::seconds(1);
        sample = Read();
        const auto current = sample.Text();
        if (current != previous) { since = now; previous = current; }
        return sample.Complete() && now - since >= std::chrono::seconds(3);
    }, false);
    const std::string observed = appeared ? sample.Text() : "unsettled " + sample.Text();
    if (!host) {
        PS::Mark(rejoin ? "salt_rejoined" : "salt_visible", observed);
        UE_LOGI("salt-event: client %s observed=%s", rejoin ? "rejoined" : "initial", observed.c_str());
        return 0;
    }
    std::string peer;
    if (!PS::AwaitText("salt_visible", peer, 110)) return 0;
    if (!appeared || peer != observed) {
        RV::Say(kTag, RV::Outcome::Fail, "live host=%s client=%s", observed.c_str(), peer.c_str()); return 0;
    }
    if (!PS::AwaitText("salt_rejoined", peer, 300)) return 0;
    const auto final = Read();
    RV::Say(kTag, final.Complete() && final.Text() == observed && peer == observed ? RV::Outcome::Pass : RV::Outcome::Fail,
            "live=%s host after rejoin=%s rejoined client=%s", observed.c_str(), final.Text().c_str(), peer.c_str());
    return 0;
}
}  // namespace harness::autotest
