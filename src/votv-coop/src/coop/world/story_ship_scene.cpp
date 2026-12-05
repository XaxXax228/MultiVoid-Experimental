#include "story_ship_scene.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/player/remote_player.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/kismet_timer.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/trace.h"
#include "ue_wrap/engine/capsule_overlap.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_attach.h"
#include "ue_wrap/engine/engine_component.h"

#include <algorithm>
#include <cmath>
#include <random>
#include <vector>

namespace coop::story_ship_scene {
namespace {
namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
struct Flight {
    ue_wrap::CachedObjRef actor;
    float alpha, sampleTime;
};
std::vector<Flight> flights;
R::InstanceOffset box(L"Box"), capsule(L"CapsuleComponent"), hull(L"grayUfoSk"), alpha(L"alpha"),
    bs9(L"Audio"), borg(L"Audio3");

void* Part(void* actor, R::InstanceOffset& member) {
    const int offset = actor && R::IsLive(actor) ? member.Of(actor) : -1;
    void* part = offset >= 0 ? *reinterpret_cast<void**>(static_cast<char*>(actor) + offset) : nullptr;
    return part && R::IsLive(part) ? part : nullptr;
}
struct Bit {
    uint8_t* byte = nullptr;
    uint8_t mask = 0;
    Bit(void* actor, const wchar_t* name) {
        int32_t offset;
        if (actor && R::FindBoolProperty(R::ClassOf(actor), name, offset, mask))
            byte = reinterpret_cast<uint8_t*>(actor) + offset;
    }
    bool Get() const { return byte && (*byte & mask); }
    void Set(bool value) {
        if (byte) *byte = value ? *byte | mask : *byte & ~mask;
    }
};

using ue_wrap::FVector;
float Dimension(void* component, const wchar_t* getter) {
    ue_wrap::ParamFrame call(R::FindDispatchFunctionCached(R::ClassOf(component), getter));
    return call.valid() && ue_wrap::Call(component, call) ? call.Get<float>(L"ReturnValue") : 0.f;
}

// For puppets whose capsule collision is parked, test only the visible section of the ray.
// The closest point to an upright capsule's spine lies on its cylinder or at either cap.
bool CrossesCapsule(FVector start, FVector end, FVector center, float radius, float height) {
    const double x = start.X - center.X, y = start.Y - center.Y, z = start.Z - center.Z;
    const double dx = end.X - start.X, dy = end.Y - start.Y, dz = end.Z - start.Z;
    const double planar = dx*dx + dy*dy, length = planar + dz*dz;
    const double spine = height - radius, dot = x*dx + y*dy;
    auto inside = [&](double t) {
        t = std::clamp(t, 0., 1.);
        const double px = x+t*dx, py = y+t*dy;
        const double cap = std::max(0., std::abs(z+t*dz)-spine);
        return px*px + py*py + cap*cap <= radius*radius;
    };
    if (length == 0.) return inside(0.);
    return (planar > 0. && inside(-dot/planar)) ||
           inside(-(dot+(z-spine)*dz)/length) || inside(-(dot+(z+spine)*dz)/length);
}

float Sample(float low, float high) {
    static thread_local std::mt19937 rng{std::random_device{}()};
    return std::uniform_real_distribution<float>(low, high)(rng);
}

bool GuestInSight(void* actor, FVector origin, void* pawn, void* body) {
    FVector center{};
    if (!body || !E::TryGetComponentLocation(body, center)) return false;
    const float r = Dimension(body, L"GetScaledCapsuleRadius");
    const float h = Dimension(body, L"GetScaledCapsuleHalfHeight");
    if (!(r > 0.f && h >= r && std::isfinite(h))) return false;
    const float angle = Sample(0.f, 6.283185307f), distance = Sample(0.f, 700.f);
    const FVector start{origin.X+distance*std::cos(angle), origin.Y+distance*std::sin(angle),
                        origin.Z+300.f+Sample(-250.f,250.f)};
    const FVector target{center.X+Sample(-r,r), center.Y+Sample(-r,r), center.Z+Sample(-h,h)};
    constexpr uint8_t types[]{0,2};  // morningUfo_C.o: WorldStatic and Pawn
    ue_wrap::trace::Hit hit;
    if (!ue_wrap::trace::LineHitForObjects(actor, start, target, types, 2, nullptr, 0, &hit)) return false;
    if (hit.blocked && hit.actor == pawn) return true;
    return CrossesCapsule(start, hit.blocked ? hit.point : target, center, r, h);
}
}

bool Read(void* actor, bool morning, float (&state)[3]) {
    Bit hidden(actor, L"bHidden");
    void* audio = Part(actor, morning ? bs9 : borg);
    if (!hidden.byte || !audio) return false;
    state[1] = E::IsAudioComponentPlaying(audio);
    state[2] = hidden.Get();
    if (morning) {
        Bit fly(actor, L"fly"), away(actor, L"flyAway");
        if (!fly.byte || !away.byte) return false;
        state[0] = float(int(fly.Get()) + 2 * int(away.Get()));
        return true;
    }
    const int offset = alpha.Of(actor);
    if (offset < 0) return false;
    state[0] = *reinterpret_cast<float*>(static_cast<char*>(actor) + offset);
    return state[0] >= 0.f && state[0] < 1.f;
}

void ParkMorningMirror(void* actor) {
    // Its stock BeginPlay installs a half-second random sight check. A replicated hull takes
    // both the fly-away decision and the initial signal-room reveal from the host.
    ue_wrap::kismet_timer::Clear(actor, L"chck");
    if (void* volume = Part(actor, box)) E::SetComponentCollisionEnabled(volume, 0);
}

void VisitMorningBox(void* actor, net::Session& host) {
    Bit fly(actor, L"fly");
    if (!fly.byte || fly.Get()) return;
    void* volume = Part(actor, box);
    const int mode = E::GetComponentCollisionEnabled(volume);
    if (mode != 1 && mode != 3) return;
    auto& registry = players::Registry::Get();
    for (uint8_t slot = 1; slot < players::kMaxPeers; ++slot) {
        if (!host.IsSlotWorldReady(slot) || registry.LifeOf(slot) != players::PuppetLife::Alive) continue;
        auto* player = registry.Puppet(slot);
        void* pawn = player && player->HasPose() ? player->GetActor() : nullptr;
        void* part = Part(pawn, capsule);
        if (!E::PlayerTouchesBox(part, volume).value_or(false)) continue;
        // The native branch only checks for a mainPlayer, then sets fly and unhides the hull.
        // A puppet with parked collision contributes its actual capsule geometry here.
        fly.Set(true);
        E::SetActorHiddenInGame(actor, false);
        return;
    }
}

void CheckMorningSight(void* actor, net::Session& host, MorningSight& sight) {
    Bit away(actor, L"flyAway");
    if (!away.byte || away.Get() || !Bit(actor, L"fly").Get()) return;
    float now;
    if (!E::TryGetWorldTimeSeconds(now)) return;
    if (sight.departAt >= 0.f) {
        if (now >= sight.departAt) {
            away.Set(true);
            UE_LOGI("ufo_sync: HOST morning UFO departed after guest sight");
        }
        return;
    }
    if (now < sight.nextProbe) return;
    sight.nextProbe = now + .5f;
    FVector origin{};
    void* mesh = Part(actor, hull);
    if (!mesh || !E::TryGetComponentLocation(mesh, origin)) return;
    auto& registry = players::Registry::Get();
    for (uint8_t slot = 1; slot < players::kMaxPeers; ++slot) {
        if (!host.IsSlotWorldReady(slot) || registry.LifeOf(slot) != players::PuppetLife::Alive) continue;
        auto* player = registry.Puppet(slot);
        void* pawn = player && player->HasPose() ? player->GetActor() : nullptr;
        if (GuestInSight(actor, origin, pawn, Part(pawn, capsule))) {
            sight.departAt = now + .25f;
            UE_LOGI("ufo_sync: HOST morning UFO sighted guest %u", unsigned(slot));
            return;
        }
    }
}

void Apply(void* actor, bool morning, const float (&state)[3]) {
    if (morning) {
        if (!(state[0] >= 0 && state[0] <= 3 && std::floor(state[0]) == state[0])) return;
        const int flags = static_cast<int>(state[0]);
        Bit(actor, L"fly").Set((flags & 1) != 0);
        Bit(actor, L"flyAway").Set((flags & 2) != 0);
    } else {
        if (!(state[0] >= 0 && state[0] < 1)) return;
        float now;
        if (!E::TryGetWorldTimeSeconds(now)) return;
        auto it = std::find_if(flights.begin(), flights.end(), [actor](auto& f) { return f.actor.Is(actor); });
        if (it == flights.end()) {
            flights.emplace_back();
            it = flights.end() - 1;
            it->actor.Set(actor);
        }
        it->alpha = state[0];
        it->sampleTime = now;
    }
    Bit hidden(actor, L"bHidden");
    if (hidden.byte && hidden.Get() != bool(state[2])) E::SetActorHiddenInGame(actor, state[2] != 0);
    void* audio = Part(actor, morning ? bs9 : borg);
    if (audio && E::IsAudioComponentPlaying(audio) != bool(state[1])) {
        ue_wrap::ParamFrame call(R::FindDispatchFunctionCached(R::ClassOf(audio), state[1] ? L"Play" : L"Stop"));
        ue_wrap::Call(audio, call);
    }
}

void Tick() {
    if (flights.empty()) return;
    float now;
    if (!E::TryGetWorldTimeSeconds(now)) return;
    std::erase_if(flights, [now](Flight& flight) {
        void* actor = flight.actor.Get();
        if (!actor) return true;
        const int offset = alpha.Of(actor);
        if (offset < 0) return true;
        // The stock tick positions ships (with its attached mesh, audio and billboard) and
        // plays the distance-attenuated shake. A zero delta evaluates just the supplied phase.
        // The terminal branch destroys the controller; only the host's destroy owns that edge.
        const float delta = std::clamp(now - flight.sampleTime, 0.f, 2.f);
        *reinterpret_cast<float*>(static_cast<char*>(actor) + offset) =
            std::min(flight.alpha + delta / 480.f, std::nextafter(1.f, 0.f));
        ue_wrap::ParamFrame tick(R::FindDispatchFunctionCached(R::ClassOf(actor), L"ReceiveTick"));
        if (tick.valid() && tick.Set<float>(L"DeltaSeconds", 0.f)) ue_wrap::Call(actor, tick);
        return false;
    });
}
void Reset() { flights.clear(); }
}
