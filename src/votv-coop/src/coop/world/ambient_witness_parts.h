#pragma once
#include "ue_wrap/core/types.h"
namespace coop::ambient_witness {
enum class Part : uint32_t { Gone, Back, Skull, Corpse, WindShape, VoidShape, Sobbing, WindSound, CorpseSound };
inline bool IsSound(Part p) { return p >= Part::Sobbing; }
struct Pose {
    ue_wrap::FVector location{};
    ue_wrap::FRotator rotation{};
    ue_wrap::FVector scale{1.f, 1.f, 1.f};
};
bool Sample(void* actor, void* component, Part kind, Pose& out);
void* CreateWitness(Part kind, const Pose& pose, float soundAge);
bool MoveWitness(void* actor, const Pose& pose);
}
