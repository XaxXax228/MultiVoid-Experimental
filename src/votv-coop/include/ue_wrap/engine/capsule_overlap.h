#pragma once
#include "ue_wrap/core/types.h"
#include <optional>
#include <span>
namespace ue_wrap::engine {
// An upright player capsule against a world-space sphere component.
// Empty when either shape's transform or native dimensions cannot be read.
std::optional<bool> PlayerTouchesBox(void* capsule, void* box);
std::optional<bool> PlayerTouchesSphere(void* capsule, void* sphere);

// Query the upright character capsule and its contact margin for dynamic physics candidates.
// Returns up to out.size() actors of the requested class, excluding the character itself.
size_t OverlapCharacterCapsule(void* character, void* actorClass, float margin, std::span<void*> out);

// Query dynamic physics actors inside a world-space box. Excludes context itself.
size_t OverlapDynamicBox(void* context, void* actorClass, const FVector& center, const FVector& extent,
                         std::span<void*> out);
}
