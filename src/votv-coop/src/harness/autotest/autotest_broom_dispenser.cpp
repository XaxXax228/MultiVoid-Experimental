// Test the original dispenser verdict with a real first hit and an eligible native pile.
#include "broomstroke_world.h"
#include "disc_drills.h"
#include "coop/config/config.h"
#include "coop/element/registry.h"
#include "coop/player/hand_item.h"
#include "coop/session/rig_verdict.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection_props.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/core/sdk_profile.h"
#include "ue_wrap/core/trace.h"
#include "ue_wrap/core/ufunction_hook.h"
#include "ue_wrap/devices/grime.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_mainplayer.h"
#include "ue_wrap/engine/hit_result.h"
#include "ue_wrap/engine/world_identity.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <set>
#include <sstream>

namespace harness::autotest::broom_world {
namespace {
namespace R = ue_wrap::reflection;
namespace OI = ue_wrap::object_index;
namespace UP = ue_wrap::prop;
namespace E = ue_wrap::engine;
namespace W = ue_wrap::world_identity;
namespace PS = peer_signal;
namespace RV = coop::rig_verdict;
namespace SG = ue_wrap::script_gate;
namespace UH = ue_wrap::ufunction_hook;
namespace CT = ue_wrap::broom;
using Vec = ue_wrap::FVector;
using Ref = ue_wrap::CachedObjRef;
constexpr const char* tag = "broom-dispenser";
constexpr const char* kCleaningTag = "cleaning-play";
constexpr const char* kFurrowTag = "rake-furrow";
constexpr int watchTag = 0x6d1;
UE_FACT_FN(kBroomed, "dev.dispenser", nullptr, L"broomed", AnyClass);
UE_FACT_FN(kRakeTrace, "dev.dispenser", L"KismetSystemLibrary", L"LineTraceSingleForObjects", Declared);
UE_FACT_FN(kRakeOverlap, "dev.dispenser", L"KismetSystemLibrary", L"SphereOverlapActors", Declared);
Ref watched;
Ref rakeLeaf;
void* rakeTraceFn = nullptr;
void* rakeOverlapFn = nullptr;
int32_t rakeHitBytes = 0;
struct ActorArray { void** data; int32_t num, max; };
int entered = 0; // game thread
SG::Verdict CountEntry(const SG::Call& call) {
    if (watched.Get() == call.object) ++entered;
    return SG::Verdict::Run;
}

bool RakeFrame(void* source, UH::CallerFrame& frame) {
    if (!ue_wrap::game_thread::IsGameThread() || CT::Identify(source) != CT::Tool::Rake) return false;
    frame = UH::CurrentCallerFrame();
    return frame.function && frame.locals &&
           R::NameEquals(R::NameOf(frame.function), L"ExecuteUbergraph_prop_rake");
}

void TraceWitness(void*, void* source, void*) {
    UH::CallerFrame frame{};
    if (!RakeFrame(source, frame)) return;
    const int32_t startOff = R::FindPropertyOffset(frame.function, L"CallFunc_arm_start");
    const int32_t endOff = R::FindPropertyOffset(frame.function, L"CallFunc_arm_end");
    const int32_t hitOff = R::FindPropertyOffset(frame.function, L"CallFunc_LineTraceSingleForObjects_OutHit");
    if (startOff < 0 || endOff < 0 || hitOff < 0) return;
    Vec start{}, end{};
    std::memcpy(&start, frame.locals + startOff, sizeof(start));
    std::memcpy(&end, frame.locals + endOff, sizeof(end));
    ue_wrap::hit_result::Hit hit{};
    const bool read = ue_wrap::hit_result::Parse(frame.locals + hitOff, rakeHitBytes, &hit);
    const auto actor = hit.actor ? R::ClassNameOf(hit.actor) : L"-";
    UE_LOGI("rake-drill: HOST native trace aim=(%.2f,%.2f,%.2f)->(%.2f,%.2f,%.2f) read=%d blocked=%d "
            "hit=(%.2f,%.2f,%.2f) actor=%ls", start.X, start.Y, start.Z, end.X, end.Y, end.Z, read,
            hit.blocking, hit.location.X, hit.location.Y, hit.location.Z, actor.c_str());
}

void OverlapWitness(void*, void* source, void*) {
    UH::CallerFrame frame{};
    if (!RakeFrame(source, frame)) return;
    const int32_t off = R::FindPropertyOffset(frame.function, L"CallFunc_SphereOverlapActors_OutActors");
    if (off < 0) return;
    ActorArray out{};
    std::memcpy(&out, frame.locals + off, sizeof(out));
    const bool selected = out.data && out.num > 0 && out.num <= out.max && out.num < 65536 &&
                          std::find(out.data, out.data + out.num, rakeLeaf.Get()) != out.data + out.num;
    UE_LOGI("rake-drill: HOST native overlap count=%d selectedFixtureLeaf=%d", out.num, selected);
}

bool WatchNativeRake(const Ref& leaf) {
    const auto trace = ue_wrap::facts::Resolve(kRakeTrace);
    const auto overlap = ue_wrap::facts::Resolve(kRakeOverlap);
    if (!trace || !overlap) return false;
    rakeHitBytes = R::FindParamSize(trace.Fn(), L"OutHit");
    if (rakeHitBytes <= 0 || !ue_wrap::hit_result::Readable()) return false;
    rakeLeaf = leaf;
    if (!UH::InstallPostHook(trace, &TraceWitness, false) || !UH::InstallPostHook(overlap, &OverlapWitness, false))
        return false;
    rakeTraceFn = trace.Fn();
    rakeOverlapFn = overlap.Fn();
    return UH::SetArmed(rakeTraceFn, &TraceWitness, true) && UH::SetArmed(rakeOverlapFn, &OverlapWitness, true);
}

void StopNativeRakeWatch() {
    UH::SetArmed(rakeTraceFn, &TraceWitness, false);
    UH::SetArmed(rakeOverlapFn, &OverlapWitness, false);
    rakeLeaf.Reset();
}

struct Subject {
    Ref actor;
    std::wstring key;
    Vec position{};
    int units = 0;
    float distance = 0;
};

std::string NarrowKey(const std::wstring& key) {
    std::string out;
    for (wchar_t c : key) out.push_back(static_cast<char>(c));  // Candidates admits ASCII keys only.
    return out;
}

bool InWorld(void* actor) {
    return actor && R::IsLive(actor) && !R::NameStartsWith(R::NameOf(actor), L"Default__") && W::CurrentWorld() &&
           W::WorldOf(actor) == W::CurrentWorld();
}

int Contents(void* actor) {
    static R::InstanceOffset a(L"amountA"), b(L"amountB"), typeA(L"typeA"), typeB(L"typeB");
    const int ia = a.Of(actor), ib = b.Of(actor), ta = typeA.Of(actor), tb = typeB.Of(actor);
    if (ia < 0 || ib < 0 || ta < 0 || tb < 0) return -1;
    const auto* bytes = static_cast<const uint8_t*>(actor);
    const int va = *reinterpret_cast<const int32_t*>(bytes + ia),
              vb = *reinterpret_cast<const int32_t*>(bytes + ib);
    if (va < 0 || vb < 0 || va > 4 || vb > 4 || (va && !bytes[ta]) || (vb && !bytes[tb])) return -1;
    return va + vb;
}

template <class Predicate, class Visitor> void Visit(Predicate& accepts, Visitor& visit) {
    std::pair<Predicate*, Visitor*> both{&accepts, &visit};
    OI::ForEachClass(
        [](void* p, void* cls, void*) {
            const auto& pair = *static_cast<decltype(both)*>(p);
            if (!(*pair.first)(cls)) return;
            OI::ForEachInstance(
                cls,
                [](void* v, void* object, int32_t) {
                    if (InWorld(object)) (*static_cast<Visitor*>(v))(object);
                },
                pair.second);
        },
        &both);
}

std::vector<Subject> Candidates() {
    std::vector<Subject> result;
    Vec anchor{ue_wrap::profile::name::kKPPSpawnX, ue_wrap::profile::name::kKPPSpawnY,
               ue_wrap::profile::name::kKPPSpawnZ};
    void* base = UP::TrashBitsPileClass();
    auto cls = [&](void* c) { return base && UP::WalksToBase(c, base); };
    auto add = [&](void* a) {
        Subject s;
        s.units = Contents(a);
        if (s.units < 1 || s.units > 4 || !E::TryGetActorLocation(a, s.position)) return;
        s.key = UP::GetInteractableKeyString(a);
        if (s.key.empty() || s.key == L"None" ||
            s.key.find_first_not_of(L"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") !=
                std::wstring::npos)
            return;
        s.actor.Set(a);
        s.distance = Dist(anchor, s.position);
        result.push_back(s);
    };
    Visit(cls, add);
    std::sort(result.begin(), result.end(), [](const Subject& a, const Subject& b) {
        return a.distance != b.distance ? a.distance < b.distance : a.key < b.key;
    });
    return result;
}

// prop_broom_C: arm(0), blocking LineTraceSingleForObjects(0,1), then the 50 cm sphere
// at THAT hit's Location with object types (1,3) and the trashBitsPile_C class filter.
bool ContainsInStroke(void* tool, const Vec& from, const Vec& end, void* target, void* cls,
                      float radius, uint8_t* types, int32_t nTypes, Vec& point) {
    ue_wrap::trace::Hit hit{};
    if (!tool || !target || !cls || !ue_wrap::trace::LineHitStatDyn(tool, from, end, &hit) || !hit.blocked)
        return false;
    point = hit.point;
    static auto* cdo = R::FindClassDefaultObject(L"KismetSystemLibrary");
    if (!cdo) return false;
    ue_wrap::ParamFrame f(R::FindDispatchFunctionCached(R::ClassOf(cdo), L"SphereOverlapActors"));
    struct Array {
        void* data;
        int32_t num, max;
    };
    Array objectTypes{types, nTypes, nTypes}, out{};
    if (!f.valid() || !f.Set<void*>(L"WorldContextObject", tool) || !f.Set<Vec>(L"SpherePos", point) ||
        !f.Set<float>(L"SphereRadius", radius) || !f.SetRaw(L"ObjectTypes", &objectTypes, sizeof(objectTypes)) ||
        !f.Set<void*>(L"ActorClassFilter", cls) || !ue_wrap::Call(cdo, f) ||
        !f.GetRaw(L"OutActors", &out, sizeof(out)))
        return false;
    bool selected = false;
    if (out.data && out.num > 0 && out.num <= out.max && out.num < 65536) {
        auto** a = static_cast<void**>(out.data);
        selected = std::find(a, a + out.num, target) != a + out.num;
    }
    if (out.data) R::EngineFree(out.data);
    return selected;
}

bool InStroke(void* broom, const Vec& from, const Vec& end, const Subject& s, Vec& point) {
    uint8_t types[] = {1, 3};
    return ContainsInStroke(broom, from, end, s.actor.Get(), UP::TrashBitsPileClass(), 50.f, types, 2, point);
}

void* LocalTool() {
    auto* player = coop::players::Registry::Get().Local();
    E::MainPlayerGrabState g{};
    return player && E::ReadMainPlayerGrabState(player, g) ? g.holdingActor : nullptr;
}

struct Approach {
    Subject pile;
    Vec stand;
    float yaw;
};

bool Select(Subject& selected) {
    std::vector<Approach> options;
    disc_drill::OnGameThread([&] {
        const auto candidates = Candidates();
        void* broom = LocalTool();
        for (const auto& s : candidates) {
            for (int side = 0; side < 4; ++side) {
                const float dx = side == 0 ? 70.f : side == 1 ? -70.f : 0.f;
                const float dy = side == 2 ? 70.f : side == 3 ? -70.f : 0.f;
                const Vec start{s.position.X + dx, s.position.Y + dy, s.position.Z + 157.f};
                const float t = 300.f / Dist(start, s.position);
                const Vec end{start.X - dx * t, start.Y - dy * t, start.Z - 157.f * t};
                Vec hit{};
                if (!InStroke(broom, start, end, s, hit)) continue;
                options.push_back({s, {start.X, start.Y, s.position.Z + 90.f}, std::atan2(-dy, -dx) * 57.29578f});
            }
            if (options.size() >= 20) break;
        }
        UE_LOGI("broom-dispenser: filled candidates=%zu planned approaches=%zu", candidates.size(),
                options.size());
    });
    for (const auto& choice : options) {
        StandAt(choice.stand, choice.yaw);
        LookAt(choice.pile.position, "CLIENT", "C");
        bool reachable = false;
        disc_drill::OnGameThread([&] {
            auto* pawn = coop::players::Registry::Get().Local();
            Vec start{}, end{}, hit{};
            reachable = pawn && E::ReadMainPlayerArm(pawn, start, end) &&
                        InStroke(LocalTool(), start, end, choice.pile, hit);
            UE_LOGI("broom-dispenser: key=%ls units=%d actual first hit=(%.1f,%.1f,%.1f) pile=(%.1f,%.1f,%.1f) "
                    "selected=%d",
                    choice.pile.key.c_str(), choice.pile.units, hit.X, hit.Y, hit.Z, choice.pile.position.X,
                    choice.pile.position.Y, choice.pile.position.Z, reachable);
        });
        if (reachable) {
            selected = choice.pile;
            return true;
        }
    }
    return false;
}

struct Props {
    std::set<uint32_t> ids;
    unsigned count = 0;
};
Props Nearby(const Vec& point, bool leavesOnly = false) {
    Props result;
    auto cls = [leavesOnly](void* c) {
        return leavesOnly ? R::NameEquals(R::NameOf(c), L"prop_garbageClump_leaves_C") : UP::IsClassDescendantOfProp(c);
    };
    auto add = [&](void* obj) {
        if (coop::hand_item::IsHandAxisActor(obj)) return;
        Vec loc{};
        if (!E::TryGetActorLocation(obj, loc) || Dist(loc, point) > 300.f) return;
        ++result.count;
        auto eid = coop::element::Registry::Get().EidForActor(obj);
        if (eid != coop::element::kInvalidId) result.ids.insert(eid);
    };
    Visit(cls, add);
    return result;
}
} // namespace

bool SelectReachableDispenser(bool client, Dispenser& selected, int& nearTrash, int& unread) {
    Subject pile;
    if (client) {
        if (!Select(pile)) return false;
        PS::Mark("combined_dispenser_key", NarrowKey(pile.key));
    } else {
        std::string key;
        if (!PS::AwaitText("combined_dispenser_key", key, 30)) return false;
        const std::wstring wide(key.begin(),key.end());
        disc_drill::OnGameThread([&] {
            for (const auto& candidate : Candidates())
                if (candidate.key == wide) { pile = candidate; break; }
        });
    }
    disc_drill::OnGameThread([&] {
        selected.pile = pile.actor.Get();
        if (!selected.pile) return;
        selected.key = pile.key;
        selected.pos = pile.position;
        selected.idx = R::InternalIndexOf(selected.pile);
        nearTrash = CountTrashNear(selected.pos,300.f,unread);
    });
    if (!selected.pile) return false;
    if (!client) { PS::Mark("combined_dispenser_counted"); return true; }
    return PS::Await("combined_dispenser_counted",15);
}

namespace {
bool ProofOneDispenser(bool client, int round, const char* verdictTag) {
    const std::string prefix = "dispenser_" + std::to_string(round);
    const auto keySignal = prefix + "_key";
    const auto readySignal = prefix + "_ready";
    const auto swingsSignal = prefix + "_swings";
    const auto resultSignal = prefix + "_result";
    Subject s;
    if (client) {
        if (!Select(s)) {
            RV::Say(verdictTag, RV::Outcome::Invalid, "round %d has no filled dispenser under the native overlap", round);
            return false;
        }
        PS::Mark(keySignal.c_str(), NarrowKey(s.key));
    } else {
        std::string key;
        if (!PS::AwaitText(keySignal.c_str(), key, 120)) return false;
        const std::wstring wide(key.begin(), key.end());
        disc_drill::OnGameThread([&] {
            for (const auto& c : Candidates())
                if (c.key == wide) {
                    s = c;
                    break;
                }
            watched = s.actor;
            entered = 0;
            if (!SG::WatchName(kBroomed, watchTag, &CountEntry, nullptr)) s.key.clear();
        });
        if (s.key.empty()) {
            RV::Say(verdictTag, RV::Outcome::Invalid, "host has no eligible matching dispenser/watch for round %d", round);
            return false;
        }
    }
    Props before;
    disc_drill::OnGameThread([&] { before = Nearby(s.position); });
    if (!client)
        PS::Mark(readySignal.c_str(), std::to_string(s.units));
    else {
        std::string units;
        if (!PS::AwaitText(readySignal.c_str(), units, 45) || units != std::to_string(s.units)) {
            RV::Say(verdictTag, RV::Outcome::Invalid, "starting native contents differ in round %d", round);
            return false;
        }
        for (int i = 0; i < 4; ++i) {
            bool live = false;
            disc_drill::OnGameThread([&] { live = s.actor.Alive(); });
            if (!live) break;
            Swing("CLIENT", "C", 1, 2000);
            ::Sleep(600);
        }
        PS::Mark(swingsSignal.c_str());
    }
    if (!client && !PS::Await(swingsSignal.c_str(), 45)) return false;
    std::string state;
    bool gone = false;
    unsigned gained = 0;
    unsigned settled = 0;
    const bool good = PS::WaitFor(
        "dispenser removed and real new props assigned element IDs", 30,
        [&] {
            const auto previous = state;
            disc_drill::OnGameThread([&] {
                gone = !s.actor.Alive();
                const auto now = Nearby(s.position);
                std::ostringstream ids;
                gained = 0;
                for (const auto id : now.ids)
                    if (!before.ids.count(id)) {
                        ++gained;
                        ids << ' ' << id;
                    }
                state = std::to_string(now.count) + " ids" + ids.str();
            });
            settled = gone && gained > 0 && previous == state ? settled + 1 : 0;
            return settled >= 5;
        },
        false);
    if (client) {
        PS::Mark(resultSignal.c_str(), (good ? "pass " : "fail ") + state);
        return good;
    }
    std::string other;
    const bool replied = PS::AwaitText(resultSignal.c_str(), other, 45);
    int calls = 0;
    disc_drill::OnGameThread([&] {
        calls = entered;
        SG::UnwatchName(kBroomed, watchTag, &CountEntry, nullptr);
        watched.Reset();
    });
    const bool agree = good && replied && calls > 0 && other == "pass " + state;
    UE_LOGI("broom-dispenser: round=%d native broomed=%d key=%ls units=%d before=%u gone=%d added=%u host=%s client=%s",
            round, calls, s.key.c_str(), s.units, before.count, gone, gained, state.c_str(), other.c_str());
    if (!agree || verdictTag == tag)
        RV::Say(verdictTag, agree ? RV::Outcome::Pass : RV::Outcome::Fail,
                "round=%d native broomed=%d key=%ls units=%d before=%u gone=%d added=%u host=%s client=%s", round,
                calls, s.key.c_str(), s.units, before.count, gone, gained, state.c_str(), other.c_str());
    if (agree) PS::Mark((prefix + "_agreed").c_str());
    return agree;
}

bool PrepareDispenserProof(bool client, const char* verdictTag) {
    if (!PS::Begin(verdictTag) || !(client ? disc_drill::ClientJoined() : disc_drill::HostWorldUp())) return false;
    if (client && (!WatchNotifies("CLIENT", false) || !EquipBroom("CLIENT"))) {
        RV::Say(verdictTag, RV::Outcome::Invalid, "client could not equip a broom and observe its montage");
        return false;
    }
    return true;
}

bool RakeSoil(void* physMaterial) {
    if (!physMaterial) return false;
    // The rake's cooked ground branch admits these materials. Do not select an arbitrary
    // horizontal blocker such as an indoor floor or the top of a prop.
    const auto& material = R::NameOf(physMaterial);
    return R::NameEquals(material, L"dirt") || R::NameEquals(material, L"grass") ||
           R::NameEquals(material, L"gravel") || R::NameEquals(material, L"sand");
}

bool OutdoorGround(void* context, const Vec& above, const Vec& below, ue_wrap::trace::Hit& hit) {
    return ue_wrap::trace::LineHitStatDyn(context, above, below, &hit) && hit.blocked && hit.actor &&
           hit.normal.Z >= 0.8f && (RakeSoil(hit.physMaterial) ||
               R::NameStartsWith(R::NameOf(R::ClassOf(hit.actor)), L"Landscape"));
}

std::vector<Vec> RakeGroundCandidates(bool requireSoil) {
    std::vector<Vec> sites;
    disc_drill::OnGameThread([&] {
        auto* player = coop::players::Registry::Get().Local();
        Vec at{};
        if (!player || !E::TryGetActorLocation(player, at)) return;
        for (const float radius : {190.f, 340.f, 620.f}) {
            for (const auto& dir : {Vec{1.f, 0.f, 0.f}, Vec{-1.f, 0.f, 0.f},
                                    Vec{0.f, 1.f, 0.f}, Vec{0.f, -1.f, 0.f}}) {
                const Vec from{at.X + dir.X * radius, at.Y + dir.Y * radius, at.Z + 100.f};
                ue_wrap::trace::Hit hit{};
                if (!OutdoorGround(player, from, {from.X, from.Y, from.Z - 420.f}, hit)) continue;
                if (requireSoil && !RakeSoil(hit.physMaterial)) continue;
                sites.push_back(hit.point);
                if (!requireSoil) return;
            }
        }
    });
    return sites;
}

bool FindRakeGround(Vec& spot) {
    const auto sites = RakeGroundCandidates(false);
    if (sites.empty()) return false;
    spot = sites.front();
    UE_LOGI("rake-drill: CLIENT outdoor ground=(%.2f,%.2f,%.2f)", spot.X, spot.Y, spot.Z);
    return true;
}

bool PrepareRake(bool client, Vec& spot) {
    if (client) {
        disc_drill::OnGameThread([] {
            void* player = coop::players::Registry::Get().Local();
            if (!player || !LocalTool()) return;
            ue_wrap::ParamFrame drop(R::FindDispatchFunctionCached(R::ClassOf(player), L"throwHoldingProp"));
            ue_wrap::Call(player, drop);
        });
        if (!EquipBroom("CLIENT", CT::Tool::Rake)) return false;
        if (!FindRakeGround(spot)) {
            // The stock KPP approach is a general outdoor starting point for the search.
            namespace P = ue_wrap::profile::name;
            StandAt({P::kKPPSpawnX, P::kKPPSpawnY, P::kKPPSpawnZ}, 0.f);
            if (!FindRakeGround(spot)) return false;
        }
        std::ostringstream coords;
        coords << std::setprecision(9) << spot.X << ' ' << spot.Y << ' ' << spot.Z;
        PS::Mark("rake_ground", coords.str());
    } else {
        std::string coords;
        if (!PS::AwaitText("rake_ground", coords, 45)) return false;
        std::istringstream input(coords);
        if (!(input >> spot.X >> spot.Y >> spot.Z)) return false;
        bool matches = false;
        disc_drill::OnGameThread([&] {
            auto* player = coop::players::Registry::Get().Local();
            ue_wrap::trace::Hit hit{};
            const bool ground = OutdoorGround(player, {spot.X, spot.Y, spot.Z + 80.f},
                                               {spot.X, spot.Y, spot.Z - 80.f}, hit);
            matches = ground && Dist(spot, hit.point) <= 5.f;
            UE_LOGI("rake-drill: HOST outdoor ground=(%.2f,%.2f,%.2f) actor=%ls matches=%d", hit.point.X,
                    hit.point.Y, hit.point.Z, hit.actor ? R::ClassNameOf(hit.actor).c_str() : L"-", matches);
        });
        if (!matches) return false;
    }
    return true;
}

Ref SeedLeaves(const Vec& spot) {
    Ref result;
    disc_drill::OnGameThread([&] {
        constexpr auto* name = L"grime_fallenLeaves_C";
        void* cls = R::FindClass(name);
        if (!cls) {
            ue_wrap::asset_load::LoadObjectByPath(L"/Game/objects/grime_fallenLeaves.grime_fallenLeaves_C");
            cls = R::FindClass(name);
        }
        if (!cls) return;
        const ue_wrap::FRotator ground{90.f, 0.f, 0.f};
        void* actor = E::BeginDeferredSpawn(cls, spot, ground);
        float process = 0.f;
        if (actor && E::FinishDeferredSpawn(actor, spot, ground) &&
            ue_wrap::grime::ReadProcess(actor, process) && process > 0.f) result.Set(actor);
    });
    return result;
}

bool ProofRake(bool client) {
    Vec spot{};
    if (!PrepareRake(client, spot)) {
        RV::Say(kCleaningTag, RV::Outcome::Invalid, "could not equip the rake or agree on real ground");
        return false;
    }
    Props before;
    disc_drill::OnGameThread([&] { before = Nearby(spot, true); });
    // Both peers begin with the same stock leaf decal where their saves would place it. Neither
    // test changes its collision, lifetime, or cleanup code. Everything born from it is observed.
    Ref leaves = SeedLeaves(spot);
    if (!leaves.Alive()) {
        RV::Say(kCleaningTag, RV::Outcome::Invalid, "the stock fallen leaves did not seed as live grime");
        return false;
    }
    if (!client) {
        bool watching = false;
        disc_drill::OnGameThread([&] { watching = WatchNativeRake(leaves); });
        if (!watching) UE_LOGW("rake-drill: native trace/overlap witnesses unavailable on this host");
        PS::Mark("rake_host_ready");
    }
    else {
        if (!PS::Await("rake_host_ready", 30) || !AimAt(spot, 0.f, "CLIENT", "RAKE")) return false;
        bool overlap = false;
        disc_drill::OnGameThread([&] {
            auto* player = coop::players::Registry::Get().Local();
            Vec start{}, end{}, point{};
            uint8_t trigger = 6;  // 0.9.0n lib_obj_C::obj_trigger; rake overlaps only this type.
            const auto leaf = leaves.Get();
            overlap = leaf && player && E::ReadMainPlayerArm(player, start, end) &&
                      ContainsInStroke(LocalTool(), start, end, leaf, R::ClassOf(leaf), 10.f, &trigger, 1, point);
            UE_LOGI("rake-drill: native first hit=(%.2f,%.2f,%.2f) leaf=(%.2f,%.2f,%.2f) selected=%d",
                    point.X, point.Y, point.Z, spot.X, spot.Y, spot.Z, overlap);
        });
        if (!overlap) {
            RV::Say(kCleaningTag, RV::Outcome::Invalid, "the native rake trace does not select the leaf");
            return false;
        }
        ::Sleep(2500);  // let the normal grime index observe the decal and the player's pose settle
        if (Swing("CLIENT", "RAKE", 1, 2000, ue_wrap::broom::Tool::Rake) != 1) {
            RV::Say(kCleaningTag, RV::Outcome::Invalid, "the held rake did not emit a clean montage notify");
            return false;
        }
        PS::Mark("rake_swung");
    }
    if (!client && !PS::Await("rake_swung", 45)) {
        disc_drill::OnGameThread([] { StopNativeRakeWatch(); });
        return false;
    }
    bool leafGone = false;
    std::set<uint32_t> added;
    unsigned physical = 0;
    const bool good = PS::WaitFor("native rake outcome", 30, [&] {
        disc_drill::OnGameThread([&] {
            leafGone = !leaves.Alive();
            const auto current = Nearby(spot, true);
            physical = current.count;
            added.clear();
            for (const auto id : current.ids) if (!before.ids.count(id)) added.insert(id);
        });
        return leafGone && added.size() == 1 && physical == before.count + 1;
    }, false);
    const uint32_t eid = added.size() == 1 ? *added.begin() : 0;
    UE_LOGI("rake-drill: %s leafGone=%d native leaf clumps %u->%u newEid=%u", client ? "CLIENT" : "HOST",
            leafGone, before.count, physical, eid);
    const std::string result = (good ? "pass " : "fail ") + std::to_string(eid);
    if (client) {
        PS::Mark("rake_result", result);
        return good;
    }
    disc_drill::OnGameThread([] { StopNativeRakeWatch(); });
    std::string remote;
    const bool replied = PS::AwaitText("rake_result", remote, 45);
    const bool agree = good && replied && remote == result;
    RV::Say(kCleaningTag, agree ? RV::Outcome::Pass : RV::Outcome::Fail,
            "three stock dispensers; rake host leafGone=%d newEid=%u host=%s client=%s",
            leafGone, eid, result.c_str(), remote.c_str());
    return agree;
}

struct FurrowSample {
    int count = 0;
    uint32_t eid = 0;
    int matType = -1;
    Vec loc{}, scale{};
    ue_wrap::FRotator rot{};
    std::wstring mesh;
};

FurrowSample ReadFurrow(const Vec& spot) {
    FurrowSample value;
    auto classIsFurrow = [](void* cls) { return R::NameEquals(R::NameOf(cls), L"dirthole_rake_C"); };
    auto visit = [&](void* obj) {
        Vec loc{};
        if (!E::TryGetActorLocation(obj, loc) || Dist(loc, spot) > 160.f) return;
        ++value.count;
        value.loc = loc;
        E::TryGetActorRotation(obj, value.rot);
        value.scale = E::GetActorScale3D(obj);
        auto id = coop::element::Registry::Get().EidForActor(obj);
        value.eid = id == coop::element::kInvalidId ? 0u : static_cast<uint32_t>(id);
        static R::InstanceOffset material(L"matType"), hole(L"hole"), mesh(L"StaticMesh");
        const auto* raw = static_cast<const uint8_t*>(obj);
        const auto matOff = material.Of(obj), holeOff = hole.Of(obj);
        if (matOff >= 0) std::memcpy(&value.matType, raw + matOff, sizeof(value.matType));
        if (holeOff < 0) return;
        void* component = nullptr;
        std::memcpy(&component, raw + holeOff, sizeof(component));
        const int meshOff = component ? mesh.Of(component) : -1;
        if (meshOff < 0) return;
        void* asset = nullptr;
        std::memcpy(&asset, static_cast<const uint8_t*>(component) + meshOff, sizeof(asset));
        if (asset) value.mesh = R::ToString(R::NameOf(asset));
    };
    Visit(classIsFurrow, visit);
    return value;
}

bool AimAtFurrowGround(const Vec& spot, const char* who) {
    if (!AimAt(spot, 0.f, who, "FURROW")) return false;
    bool ok = false;
    disc_drill::OnGameThread([&] {
        auto* player = coop::players::Registry::Get().Local();
        Vec from{}, end{};
        ue_wrap::trace::Hit hit{};
        if (!player || !E::ReadMainPlayerArm(player, from, end) || !OutdoorGround(LocalTool(), from, end, hit) ||
            !hit.component || !hit.physMaterial || Dist(spot, hit.point) > 90.f) return;
        if (!RakeSoil(hit.physMaterial)) return;
        const auto collision = R::FindDispatchFunctionCached(R::ClassOf(hit.component), L"GetCollisionObjectType");
        ue_wrap::ParamFrame params(collision);
        ok = ue_wrap::Call(hit.component, params) && params.Get<uint8_t>(L"ReturnValue") == 0;
        UE_LOGI("rake-furrow: %s native aim hits %ls at (%.2f,%.2f,%.2f) material=%ls static=%d",
                who, R::ClassNameOf(hit.actor).c_str(), hit.point.X, hit.point.Y, hit.point.Z,
                R::ToString(R::NameOf(hit.physMaterial)).c_str(), ok);
    });
    return ok;
}

bool NativeFurrowRemove(const Vec& spot, uint32_t eid, const char* who) {
    if (!AimAt(spot, 0.f, who, "REMOVE-FURROW")) return false;
    bool invoked = false;
    disc_drill::OnGameThread([&] {
        auto* el = coop::element::Registry::Get().Get(static_cast<coop::element::ElementId>(eid));
        auto* player = coop::players::Registry::Get().Local();
        void* obj = el ? el->GetActor() : nullptr;
        if (!obj || !player || !R::IsLiveByIndex(obj, el->GetInternalIdx())) return;
        auto* fn = R::FindDispatchFunctionCached(R::ClassOf(obj), L"actionOptionIndex");
        ue_wrap::ParamFrame params(fn);
        invoked = params.valid() && params.Set<void*>(L"player", player) && params.Set<uint8_t>(L"action", 4) &&
                  ue_wrap::Call(obj, params);
    });
    return invoked;
}

bool ProveFurrowRound(bool client, bool guestMakes, bool preJoin = false) {
    const bool maker = client == guestMakes;
    const char* who = client ? "CLIENT" : "HOST";
    const std::string prefix = guestMakes ? "guest_furrow" : "host_furrow";
    const auto siteSignal = prefix + "_site", readySignal = prefix + "_ready", doneSignal = prefix + "_done";
    const auto stateSignal = prefix + "_sample", removeSignal = prefix + "_remove", goneSignal = prefix + "_gone";
    Vec spot{};
    if (maker) {
        if (!WatchNotifies(who, !client) || !EquipBroom(who, CT::Tool::Rake)) return false;
        namespace P = ue_wrap::profile::name;
        StandAt({P::kKPPSpawnX, P::kKPPSpawnY, P::kKPPSpawnZ}, 0.f);
        bool aimed = false;
        for (const Vec& candidate : RakeGroundCandidates(true)) {
            if (!AimAtFurrowGround(candidate, who)) continue;
            spot = candidate;
            aimed = true;
            break;
        }
        if (!aimed) return false;
        if (preJoin) {
            FurrowSample seed;
            disc_drill::OnGameThread([&] { seed = ReadFurrow(spot); });
            if (seed.count != 0 || Swing(who, "PRE-JOIN-FURROW", 1, 3500, CT::Tool::Rake) != 1) return false;
            if (!PS::WaitFor("native furrow registered before first guest", 15, [&] {
                disc_drill::OnGameThread([&] { seed = ReadFurrow(spot); });
                return seed.count == 1 && seed.eid != 0;
            }, false)) return false;
            if (harness::session_runtime::Session().IsSlotWorldReady(1)) return false;
            UE_LOGI("rake-furrow: HOST pre-join birth seeded eid=%u material=%d", seed.eid, seed.matType);
        }
        // Signal files older than the receiving drill are ignored. Publish the site only
        // after the guest is in-game, including when the furrow was created before joining.
        if (!guestMakes && !PS::Await("furrow_client_ready", 240)) return false;
        std::ostringstream coords;
        coords << std::setprecision(9) << spot.X << ' ' << spot.Y << ' ' << spot.Z;
        PS::Mark(siteSignal.c_str(), coords.str());
    } else {
        std::string coords;
        if (!PS::AwaitText(siteSignal.c_str(), coords, 45)) return false;
        std::istringstream input(coords);
        if (!(input >> spot.X >> spot.Y >> spot.Z)) return false;
    }
    if (!preJoin) {
        FurrowSample before;
        disc_drill::OnGameThread([&] { before = ReadFurrow(spot); });
        if (before.count != 0) return false;
        if (!maker) PS::Mark(readySignal.c_str());
        else {
            if (!PS::Await(readySignal.c_str(), 45) || Swing(who, "FURROW", 1, 3500, CT::Tool::Rake) != 1)
                return false;
            PS::Mark(doneSignal.c_str());
        }
        if (!maker && !PS::Await(doneSignal.c_str(), 45)) return false;
    }
    FurrowSample sample;
    const bool saw = PS::WaitFor("a single native furrow with a shared Element ID", 25, [&] {
        disc_drill::OnGameThread([&] { sample = ReadFurrow(spot); });
        return sample.count == 1 && sample.eid != 0 && sample.matType >= 0 && !sample.mesh.empty();
    }, false);
    UE_LOGI("rake-furrow: %s maker=%s physicalCount=%d eid=%u material=%d mesh=%ls "
            "pos=(%.2f,%.2f,%.2f) rot=(%.2f,%.2f,%.2f) scale=(%.2f,%.2f,%.2f)",
            who, guestMakes ? "CLIENT" : "HOST", sample.count, sample.eid, sample.matType, sample.mesh.c_str(),
            sample.loc.X, sample.loc.Y, sample.loc.Z, sample.rot.Pitch, sample.rot.Yaw, sample.rot.Roll,
            sample.scale.X, sample.scale.Y, sample.scale.Z);
    if (!saw) return false;
    std::ostringstream state;
    state << sample.eid << ' ' << sample.matType << ' ' << NarrowKey(sample.mesh) << ' ' << std::setprecision(9)
          << sample.loc.X << ' ' << sample.loc.Y << ' ' << sample.loc.Z << ' '
          << sample.rot.Pitch << ' ' << sample.rot.Yaw << ' ' << sample.rot.Roll << ' '
          << sample.scale.X << ' ' << sample.scale.Y << ' ' << sample.scale.Z;
    if (maker) {
        PS::Mark(stateSignal.c_str(), state.str());
        if (!PS::Await(removeSignal.c_str(), 45)) return false;
    } else {
        std::string wire;
        if (!PS::AwaitText(stateSignal.c_str(), wire, 45)) return false;
        std::istringstream input(wire);
        FurrowSample remote;
        std::string mesh;
        if (!(input >> remote.eid >> remote.matType >> mesh >> remote.loc.X >> remote.loc.Y >> remote.loc.Z >>
              remote.rot.Pitch >> remote.rot.Yaw >> remote.rot.Roll >> remote.scale.X >> remote.scale.Y >> remote.scale.Z))
            return false;
        const auto angle = [](float a, float b) { return std::fabs(ue_wrap::NormalizeAxis(a - b)); };
        if (remote.eid != sample.eid || remote.matType != sample.matType || mesh != NarrowKey(sample.mesh) ||
            Dist(remote.loc, sample.loc) > 1.f || Dist(remote.scale, sample.scale) > 0.01f ||
            angle(remote.rot.Pitch, sample.rot.Pitch) > 1.f || angle(remote.rot.Yaw, sample.rot.Yaw) > 1.f ||
            angle(remote.rot.Roll, sample.rot.Roll) > 1.f) return false;
        if (!NativeFurrowRemove(sample.loc, sample.eid, who)) return false;
        PS::Mark(removeSignal.c_str());
    }
    const bool gone = PS::WaitFor("the same furrow's native removal on both peers", 20, [&] {
        disc_drill::OnGameThread([&] { sample = ReadFurrow(spot); });
        return sample.count == 0;
    }, false);
    if (!gone) return false;
    UE_LOGI("rake-furrow: %s maker=%s physicalCount=0 following native remove", who, guestMakes ? "CLIENT" : "HOST");
    if (!maker) PS::Mark(goneSignal.c_str());
    return !maker || PS::Await(goneSignal.c_str(), 25);
}
} // namespace

void RunDispenserProof(bool client) {
    if (PrepareDispenserProof(client, tag)) ProofOneDispenser(client, 1, tag);
}

void RunCleaningPlay(bool client) {
    if (!PrepareDispenserProof(client, kCleaningTag)) return;
    for (int round = 1; round <= 3; ++round) {
        if (!ProofOneDispenser(client, round, kCleaningTag)) return;
        if (client && !PS::Await(("dispenser_" + std::to_string(round) + "_agreed").c_str(), 45)) return;
    }
    ProofRake(client);
}

void RunRakeFurrowProof(bool client) {
    const bool preJoin = coop::config::ReadEnv("VOTVCOOP_RAKE_FURROW_PREJOIN") == "1";
    if (!PS::Begin(kFurrowTag)) return;
    if (!(client ? disc_drill::ClientJoined() : disc_drill::HostWorldUp())) return;
    if (client) PS::Mark("furrow_client_ready");
    const bool hostMade = ProveFurrowRound(client, false, preJoin);
    const bool guestMade = hostMade && ProveFurrowRound(client, true);
    if (!client || !guestMade)
        RV::Say(kFurrowTag, guestMade ? RV::Outcome::Pass : RV::Outcome::Fail,
                "host birth and guest removal=%d, guest birth and host removal=%d", hostMade, guestMade);
}
} // namespace harness::autotest::broom_world
