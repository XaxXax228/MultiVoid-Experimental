#pragma once

namespace coop::net { class Session; }
namespace coop::story_ship_scene {
bool Read(void* actor, bool morning, float (&state)[3]);
void Apply(void* actor, bool morning, const float (&state)[3]);
void ParkMorningMirror(void* actor);
void VisitMorningBox(void* actor, net::Session& host);
struct MorningSight {
    float nextProbe = 0.f;
    float departAt = -1.f;
};
void CheckMorningSight(void* actor, net::Session& host, MorningSight& sight);
void Tick();
void Reset();
}
