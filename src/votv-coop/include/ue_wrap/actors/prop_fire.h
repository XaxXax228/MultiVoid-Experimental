// ue_wrap/actors/prop_fire.h -- the prop's fire members: the flame a prop carries once it burns, and the verbs that
// light it. Engine-wrapper layer (principle 7). Implementation: src/ue_wrap/actors/prop_fire.cpp.

#pragma once

namespace ue_wrap::prop {

// The live component in a prop's `flameBase` field, or null when absent. Game thread.
void* PropFlameBase(void* prop);
bool PropFlameBaseValid(void* prop);

// The prop's attemptIgnite(), resolved on its own class (FindDispatchFunctionCached). False when the function does
// not resolve or the call could not run. Game thread.
bool CallAttemptIgnite(void* prop);

// The prop_C's ignite(fuel) on `prop`, resolved on its own class as above. False when the function does not resolve
// or the call could not run. Game thread.
bool CallIgnite(void* prop, float fuel);

}  // namespace ue_wrap::prop
