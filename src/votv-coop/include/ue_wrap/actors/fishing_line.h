#pragma once

#include "ue_wrap/core/types.h"

namespace ue_wrap::fishing_line {
struct Shape {
    FVector tip{}, buoy{}, hook{};
    float length = 0;
};
bool Rod(void* actor);
void* ActiveLine(void* rod);
void* LineClass();
bool IsCatch(void* line, void* actor);
float RemainingLife(void* actor);
bool Read(void* rod, void* line, Shape& shape, void*& catchActor);
bool NearRod(void* rod, const FVector& tip);
bool Configure(void* rod, void* passiveLine);
bool Apply(void* rod, void* passiveLine, const Shape& shape, void* existingCatch);
void Unbind(void* rod, void* passiveLine);
void Hide(void* passiveLine);
}  // namespace ue_wrap::fishing_line
