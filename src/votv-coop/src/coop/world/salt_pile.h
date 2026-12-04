#pragma once

namespace coop::net { struct WorldActorSpawnPayload; }

namespace coop::salt_pile {

inline constexpr wchar_t kClass[] = L"saltpile_C";
void EnrollFromWorld();
void CopySaveKey(void* actor, coop::net::WorldActorSpawnPayload& payload);
bool FindSavedTwin(void* cls, const coop::net::WorldActorSpawnPayload& payload, void*& twin);

}  // namespace coop::salt_pile
