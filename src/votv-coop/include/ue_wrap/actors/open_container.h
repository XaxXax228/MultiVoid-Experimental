#pragma once

#include "ue_wrap/core/types.h"
#include <vector>

namespace ue_wrap::open_container {

struct Member {
    void* actor;
    FVector relativeLocation;
    FRotator relativeRotation;
};

struct Motion { FVector linear, angular; uint32_t eventId = 0; };

// Game thread. A successful read contains only live props physically parented to the vessel.
bool Supported(void* container);
bool Read(void* container, std::vector<Member>& out);
bool Matches(void* container, const std::vector<Member>& desired);
bool ReadMotion(void* container, Motion& out);
bool ReleaseAbsent(void* container, const std::vector<Member>& desired, const Motion* releaseMotion);
bool Apply(void* container, const std::vector<Member>& desired, const Motion* releaseMotion);

}  // namespace ue_wrap::open_container
