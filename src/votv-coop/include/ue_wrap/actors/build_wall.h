#pragma once
#include "ue_wrap/core/types.h"
#include <cstdint>
#include <string>
#include <vector>

namespace ue_wrap::build_wall {
enum class Stage : uint8_t { Unfinished, Finished, WetConcrete, Radioactive };
struct State {
    Stage stage = Stage::Unfinished;
    std::wstring key, wallType;
    FVector location{}, scale{};
    FRotator rotation{};
    int32_t shape = 0, bricks = 0, requirement = 0;
    float health = 0.f, maxHealth = 0.f, dryTime = 0.f;
};
// Exact native wall classes in the active gameplay world. Never includes the hand-tool preview.
bool TypeOf(void* actor, Stage& stage);
void List(std::vector<void*>& out);
// The process copy of saveSlot.localGameRules as enforced by the native placement tool.
bool PlacementAllowed();
bool Read(void* actor, State& out);
bool Apply(void* actor, const State& s);
using BeforeFinish = void (*)(void* actor, void* context);
void* Spawn(const State& state, BeforeFinish beforeFinish = nullptr, void* context = nullptr);
struct Placement {
    FVector location{}, scale{}, pivotB{};
    FRotator rotation{};
    int32_t shape=0, material=-1;
};
bool ReadBuilderCheat(void* heldTool, bool& cheat);
bool ReadPlacement(void* heldTool, Placement& out);
void* Place(void* hostHandMirror, const Placement& placement);
bool ContributionMaterial(void* ingredient);
bool TryContribute(void* unfinished, void* ingredient);
bool ReadFixer(void* actor, int32_t& concrete, bool& cheat);
bool SetFixerCharge(void* actor, int32_t expected, int32_t charge);
bool SaveHeldFixer(void* actor);
bool Repair(void* wall, bool& didRepair);
} // namespace ue_wrap::build_wall
