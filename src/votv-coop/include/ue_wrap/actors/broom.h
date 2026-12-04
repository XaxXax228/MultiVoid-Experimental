// ue_wrap/actors/broom.h -- engine access for the held broom and rake. No network or co-op state.
//
// One broom stroke is the ubergraph entry its "clean" montage notify reaches. It aims with the
// holder's `arm`, then runs three loops over what a 50 uu sphere at the hit point overlaps: each
// dispenser pile gets `broomed`, each chip pile is turned into a clump inline, and each physics body
// is pushed along the holder's heading, with the holder's velocity added. The chip-pile loop is the
// one no verb of the pile's announces, so the pile it is on can only be read out of the broom's own
// frame.
// The rake's own `clean` notify traces from the holder's `arm` and uses the rake's heading for
// terrain furrows. It has separate cooked class and notify offsets.
//
// Nothing here holds the broom's class or its functions, since a Blueprint class dies with the
// world that loaded it: a broom is known by its class's name, and each function is looked up on the
// class of the broom in hand. What is kept is layout -- the holder field, the notify's name
// parameter, the loop's pile local -- the same in every world that loads the same cooked class.

#pragma once

#include "ue_wrap/core/ufunction_hook.h"   // CallerFrame

#include <cstdint>

namespace ue_wrap { struct FVector; }

namespace ue_wrap::broom {

enum class Tool : uint8_t { None, Broom, Rake };
const wchar_t* ClassName(Tool tool);
Tool Identify(void* actor);

inline constexpr const wchar_t* kFurrowClass = L"dirthole_rake_C";
inline constexpr uint8_t kRemoveFurrowAction = 4;
inline constexpr uint8_t kMaxFurrowMaterial = 2;
bool IsFurrow(void* actor);
bool ReadFurrowMaterial(void* actor, uint8_t& material);
bool WriteFurrowMaterial(void* actor, uint8_t material);
bool RemoveFurrow(void* actor, void* player);

// The rake's preview fills `loc`, which its clean notify uses to place a furrow.
bool ReadRakeGround(void* rake, FVector& out);
bool WriteRakeGround(void* rake, const FVector& point);
bool RakeGridSnap(void* player);

// Reproject the chosen point onto the same component, as the preview does. Call on the game thread.
bool TraceRakeGround(void* component, const FVector& point, FVector& out);

// Resolve the cleaning tools' classes and the name that starts a stroke. Dispatches the
// string-to-name conversion, so call it from a top-level game-thread pass,
// never from inside a hook. Idempotent; true once resolved.
bool ResolveNames();

// True iff `obj` is a broom (prop_broom_C or a subclass). False before ResolveNames. Game thread.
bool IsBroom(void* obj);

// Read the held tool's player field and the notify-name parameter. The broom also keeps the
// swept pile in a graph local, which the rake does not use. Game thread.
bool ResolveLayout(void* actor);

// True when a call of the notify function carries the name that starts a stroke; every other name
// the montage sends reaches the same body and does nothing. `locals` is that call's frame. False
// before ResolveNames and ResolveLayout. Game thread.
bool IsStrokeNotify(void* actor, const uint8_t* locals);

// The chip pile the stroke loop of `broom` is on, when `frame` is that loop's frame: a native call
// issued by the broom's ubergraph reports the ubergraph as its frame, and the loop keeps its
// current pile in a local the spawn and the destroy both read. Null for any other object or frame,
// and before ResolveLayout. Reads only. Game thread.
void* SweptChipPile(void* broom, const ue_wrap::ufunction_hook::CallerFrame& frame);

// The `player` field read by the stroke's graph. Null before ResolveLayout. Game thread.
void* ReadHolder(void* actor);
bool WriteHolder(void* actor, void* player);

// Run a stroke on `broom` the way its montage notify does: the notify function with the stroke's
// name, through ProcessEvent. False when unresolved or the call did not dispatch. Game thread.
bool FireStroke(void* actor);

// The broom's right mouse button, as the player's input reaches the item in its hand: the press
// takes the broom up and plays the swing montage, whose notify runs each stroke; the release puts
// it down. False when the function does not resolve or the call did not dispatch. Game thread.
bool PressUse(void* broom, void* player);
bool ReleaseUse(void* broom, void* player);

}  // namespace ue_wrap::broom
