#pragma once

#include <cstdint>
#include <string>
#include <vector>
namespace coop::net { class Session; struct EventCuePayload; }
namespace coop::treehouse_sync {
void Install(coop::net::Session* session);
void OnJoin(int slot);
bool OnCue(const coop::net::EventCuePayload& p);
void Reset();
inline constexpr wchar_t kArrowClass[] = L"arirShipVanishing_C";
int ArrowKeyIndex(const std::wstring& key);
void EnrollArrows();
bool ArrowIds(unsigned (&ids)[2]);

// The same readback the diagnostic compares on each peer after a real event fire.
struct View { int stage = 0; uint32_t visuals = 0, collision = 0; };
bool Inspect(View& out, int* ownedSpawnerCount = nullptr);
bool OwnedPropIds(std::vector<uint32_t>& ids, unsigned& withoutId);
std::string Describe(const View& v);
}
