// Seven real runSpecialEvent arms, the receiver's native clean, and each world's saveSlot.
#include "harness/autotest.h"
#include "ue_wrap/engine/save_capture.h"
#include "disc_drills.h"
#include "coop/config/config.h"
#include "coop/session/rig_verdict.h"
#include "coop/world/event_fire_sync.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/reflection_props.h"
#include "ue_wrap/devices/grime.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/economy.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace harness::autotest {
namespace {
namespace PS = peer_signal;
namespace EF = coop::event_fire_sync;
namespace R = ue_wrap::reflection;
namespace OI = ue_wrap::object_index;
namespace G = ue_wrap::grime;
namespace E = ue_wrap::engine;
namespace W = ue_wrap::world_identity;
namespace RV = coop::rig_verdict;
constexpr const char* tag = "graffiti";

int selectedType=0; // read and changed on the game thread
struct State {
    void* world = nullptr;
    bool readable = true;
    std::vector<std::string> decals;
    unsigned targetCount = 0;
    void* target = nullptr;  // only for immediate use inside the game-thread enumeration task
    float process = 0, rep = 0;
    std::array<unsigned, 7> counts{};
    std::string Poses() const {
        std::string result = "n" + std::to_string(decals.size());
        for (const auto& decal : decals) result += " " + decal;
        return result;
    }
};

void InspectActor(void* context, void* actor, int32_t) {
    auto& s = *static_cast<State*>(context);
    if (!R::IsLive(actor) || R::NameStartsWith(R::NameOf(actor), L"Default__") || W::WorldOf(actor) != s.world) return;
    int32_t type = -1;
    ue_wrap::FVector loc{};
    ue_wrap::FRotator rot{};
    float process = 0;
    if (!G::ReadType(actor, type) || !G::ReadProcess(actor, process) ||
        !E::TryGetActorLocation(actor, loc) || !E::TryGetActorRotation(actor, rot)) {
        s.readable = false;
        return;
    }
    ue_wrap::FVector scale{};
    ue_wrap::ParamFrame scaleFrame(R::FindDispatchFunctionCached(R::ClassOf(actor), L"GetActorScale3D"));
    if (!scaleFrame.valid() || !ue_wrap::Call(actor, scaleFrame) ||
        !scaleFrame.GetRaw(L"ReturnValue", &scale, sizeof(scale))) {
        s.readable = false;
        return;
    }
    std::string pose = std::to_string(type);
    // Hundredths of a cm/degree and four decimal places of scale; sorting removes engine index ordering.
    for (float v : {loc.X,loc.Y,loc.Z,rot.Pitch,rot.Yaw,rot.Roll})
        pose += "/" + std::to_string(std::llround(v * 100.0));
    for (float v : {scale.X,scale.Y,scale.Z})
        pose += "/" + std::to_string(std::llround(v * 10000.0));
    s.decals.push_back(pose);
    if (type >= 0 && type < 7) ++s.counts[type];
    if (type == selectedType) { ++s.targetCount; s.target = actor; s.process = process; }
}

bool ReadOnGameThread(State& s) {
    s = {};
    s.world = W::CurrentWorld();
    void* slot = ue_wrap::economy::SaveSlotPtr();
    int32_t off = -1;
    std::wstring fieldType;
    if (!s.world || !slot || !G::EnsureResolved() || !OI::IsSeeded() || OI::Backlog() != 0 ||
        !R::PropertyOffsetAndClass(R::ClassOf(slot), L"arirReputation", off, fieldType) ||
        off < 0 || fieldType != L"FloatProperty") return false;
    std::memcpy(&s.rep, static_cast<const uint8_t*>(slot) + off, sizeof(s.rep));
    if (!std::isfinite(s.rep)) return false;
    if (auto* cls = OI::ClassByName(L"grime_arirGraffiti_C")) OI::ForEachInstance(cls, &InspectActor, &s);
    std::sort(s.decals.begin(), s.decals.end());
    return s.readable;
}

bool Read(State& s) {
    bool ok = false;
    disc_drill::OnGameThread([&]{ ok = ReadOnGameThread(s); s.target = nullptr; });
    return ok;
}

bool Clean(bool full) {
    bool called = false;
    disc_drill::OnGameThread([&]{
        State s;
        if (!ReadOnGameThread(s) || s.targetCount != 1 || s.process <= 0) return;
        void* fn = R::FindDispatchFunctionCached(R::ClassOf(s.target), L"clean");
        if (!fn) return;
        ue_wrap::ParamFrame frame(fn);
        const float amount = full ? s.process + 1000.f : s.process * 0.25f;
        if (frame.valid() && frame.Set<void*>(L"sponge", nullptr) && frame.Set<float>(L"Sub", amount) &&
            frame.Set<bool>(L"noSound", true))
            called = ue_wrap::Call(s.target, frame);
    });
    return called;
}

std::string Reading(const State& s) {
    return s.Poses() + "|p" + std::to_string(std::lround(s.process * 1000.f)) +
                         "|r" + std::to_string(std::lround(s.rep * 1000.f));
}

bool Compare(const std::string& phase, bool host, const State& expected, bool fullReading, State& observed) {
    const auto key = "graff_" + phase;
    const auto text = [&](const State& s){return fullReading ? Reading(s) : s.Poses();};
    std::string remote;
    if (host) {
        const auto ours = text(expected);
        PS::Mark((key + "_h").c_str(), ours);
        if (!PS::AwaitText((key + "_c").c_str(), remote, 75)) return false;
        UE_LOGI("graffiti: %s %s host=[%s] client=[%s]", phase.c_str(),
                ours == remote ? "PASS" : "FAIL", ours.c_str(), remote.c_str());
        return ours == remote;
    }
    if (!PS::AwaitText((key + "_h").c_str(), remote, 100)) return false;
    const bool equal = PS::WaitFor("the actual graffiti in this world", 30, [&]{
        return Read(observed) && text(observed) == remote;
    }, false);
    PS::Mark((key + "_c").c_str(), equal ? remote : "mismatch " + text(observed));
    return equal;
}
}  // namespace

DWORD WINAPI GraffitiThread(LPVOID) {
    if (!PS::Begin(tag)) return 0;
    const bool host = !IsClientRole();
    if (!(host ? disc_drill::HostWorldUp() : disc_drill::ClientJoined())) return 0;
    State s, observed;
    if (!PS::WaitFor("readable active world and reputation", 45, [&]{return Read(s);})) return 0;
    const auto expected = coop::config::ReadEnv("VOTVCOOP_GRAFFITI_EXPECTED");
    if (!expected.empty()) {
        if (!host) PS::Mark("graff_disk_ready");
        else if (!PS::Await("graff_disk_ready", 240)) return 0;
        const bool loaded = PS::WaitFor("saved decals and reputation", 30,
            [&]{return Read(s) && Reading(s) == expected;}, false);
        const bool paired = Compare("disk", host, s, true, observed);
        if (host) RV::Say("graffiti-disk", loaded && paired ? RV::Outcome::Pass : RV::Outcome::Fail,
            "saved=[%s] loaded=[%s] paired=%d", expected.c_str(), Reading(s).c_str(), paired);
        return 0;
    }
    const bool cold = coop::config::ReadEnv("VOTVCOOP_GRAFFITI_COLD") == "1";
    if (!host && coop::config::ReadEnv("VOTVCOOP_GRAFFITI_REJOIN") == "1") {
        PS::Mark("graff_new_client");
        Compare("rejoin", false, s, true, observed);
        return 0;
    }
    if (!host) PS::Mark("graff_ready");
    else if (!PS::Await("graff_ready", 240)) return 0;
    const State initial = s;
    bool spawned = Compare("initial", host, s, true, observed);
    for (size_t i = 0; i < s.counts.size(); ++i) {
        bool created = true;
        if (host) {
            const auto before = s.decals.size();
            const auto row = L"arirGraff_" + std::to_wstring(i);
            created = EF::HostFire(EF::FireKind::SpecialEvent, row, L"None") &&
                PS::WaitFor("one native graffiti of the requested type", 15, [&]{
                    return Read(s) && s.decals.size() == before + 1 && s.counts[i] == initial.counts[i] + 1;
                }, false);
        }
        const bool match = Compare("variant" + std::to_string(i), host, s, false, observed);
        if (host) UE_LOGI("graffiti: arirGraff_%zu %s native=%d peer=%d actors=%zu typeCount=%u",
                          i, created && match ? "PASS" : "FAIL", created, match, s.decals.size(), s.counts[i]);
        spawned = spawned && created && match;
        if (!host) s = observed;
    }
    if (host) UE_LOGI("graffiti: spawn-summary %s seven native arms", spawned ? "PASS" : "FAIL");
    const int types=coop::config::ReadEnv("VOTVCOOP_GRAFFITI_CLEAN_ALL")=="1"?7:1;
    int cleaned=0;
    for (int type=0;type<types;++type) {
        disc_drill::OnGameThread([&]{selectedType=type;});
        const auto suffix=std::to_string(type);
        const std::string start="graff_start_clean"+suffix;
        if (!Read(s) || s.targetCount != 1 || !(s.process > 0)) {
            RV::Say(tag, RV::Outcome::Invalid, "clean requires one live selected decal with a positive process");
            return 0;
        }
        const auto before = s;
        // 0.9.0n lib_C.addAriralRep(-3, self): negative and positive starting reputation use different divisors.
        const float fraction = std::fabs(before.rep / 100.f);
        const float divisor = before.rep < 0.f ? 1.f + fraction : 1.5f - 0.75f * fraction;
        const float singlePenalty = before.rep - 3.f / divisor;
        if (singlePenalty <= -100.f) {
            RV::Say(tag, RV::Outcome::Invalid, "lower reputation clamp cannot distinguish one penalty from two");
            return 0;
        }
        // The client originates both wipes. Its own game must consume its decal and the host must observe it.
        if (host) PS::Mark(start.c_str());
        else if (!PS::Await(start.c_str(), 30)) return 0;
        if (!host && !Clean(false)) { RV::Say(tag, RV::Outcome::Invalid, "native partial clean unavailable"); return 0; }
        const bool partial = PS::WaitFor("a positive reduced native process", 30, [&]{
            return Read(s) && s.Poses() == before.Poses() && s.process > 0 && s.process < before.process &&
                   std::fabs(s.rep - before.rep) < 0.001f;
        }, false);
        const bool samePartial = Compare("partial"+suffix, host, s, true, observed);
        if (!host && !Clean(true)) { RV::Say(tag, RV::Outcome::Invalid, "native final clean unavailable"); return 0; }
        const bool removed = PS::WaitFor("the actor is gone and one native reputation penalty has been applied", 30, [&]{
            return Read(s) && s.targetCount == 0 && s.decals.size() + 1 == before.decals.size() &&
                   std::fabs(s.rep - singlePenalty) < 0.001f;
        }, false);
        const bool sameEnd = Compare("removed"+suffix, host, s, true, observed);
        const bool matched=partial && samePartial && removed && sameEnd;
        if (host) UE_LOGI("graffiti: clean type=%d %s reputation before=%.5f after=%.5f",type,matched?"MATCH":"UNCONFIRMED",before.rep,s.rep);
        cleaned+=matched;
    }
    bool restored = true;
    if (cold && !host) { UE_LOGI("graffiti: client ready to reconnect"); return 0; }
    if (cold && host) {
        // A newly started client's peer_signal ignores files older than its own process.
        const auto atDisconnect = Reading(s);
        if (!PS::Await("graff_new_client", 300)) return 0;
        if (!Read(s)) return 0;
        restored = Compare("rejoin", true, s, true, observed);
        restored = restored && Reading(s) == atDisconnect;
    }
    if (host) {
        const auto slot = coop::config::ReadEnv("VOTVCOOP_GRAFFITI_CAPTURE");
        if (!slot.empty() && spawned && cleaned == 7 && restored) {
            const bool scratch = slot.size() == 40 && slot.rfind("s_MVExp_", 0) == 0 &&
                                 slot.find_first_not_of("0123456789abcdef", 8) == std::string::npos;
            bool saved = false;
            if (scratch) disc_drill::OnGameThread([&]{
                saved = ue_wrap::save_capture::CaptureLiveWorldToScratchSlot(std::wstring(slot.begin(), slot.end()));
            });
            if (!saved || !Read(s)) {
                RV::Say(tag, RV::Outcome::Invalid, "could not save cleaned graffiti to scratch");
                return 0;
            }
            PS::Mark("graff_saved", Reading(s));
        }
        RV::Say(tag, spawned && cleaned==types && restored ? RV::Outcome::Pass : RV::Outcome::Fail,
                "spawn=%d cleaned=%d/%d rejoin=%s",spawned,cleaned,types,cold?(restored?"pass":"fail"):"skipped");
    }
    return 0;
}
}  // namespace harness::autotest
