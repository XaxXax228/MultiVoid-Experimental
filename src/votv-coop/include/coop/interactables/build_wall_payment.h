#pragma once
#include "coop/items/player_profile.h"
#include <string_view>

namespace coop::build_wall_repair::payment {
enum class Phase : uint8_t { Ask, Offer, Pay, Abort, Accepted, Refused, Refund, Receipt };
// Work on the fully decoded candidate before the profile store takes it, in the same game thread as
// the native wall change. A different sequence may update unrelated inventory, but during Pay the
// key keeps the original balance already verified against the host's authenticated profile.
template <class Repair>
bool Settle(Phase& phase, uint32_t promised, uint32_t actual, int32_t before, int32_t& charge, Repair repair) {
    if (phase == Phase::Pay && promised && promised == actual && charge == before-1)
        phase = repair() ? Phase::Accepted : Phase::Refund;
    if (phase != Phase::Pay && phase != Phase::Accepted && phase != Phase::Refund) return false;
    const int32_t canonical = phase == Phase::Accepted ? before-1 : before;
    if ((charge != before && charge != before-1) || charge == canonical) return false;
    charge = canonical;
    return true;
}
// A key identifies the one tool across a hand switch. An ambiguous key is never spendable.
inline int32_t* Charge(ue_wrap::inventory::PlayerInventory& items, std::wstring_view key, bool heldOnly) {
    if (key.empty() || key == L"None") return nullptr;
    int count = 0;
    int32_t* charge = nullptr;
    auto scan = [&](auto& record, bool held) {
        if (record.key != key) return;
        ++count;
        if ((!heldOnly || held) && record.className == L"prop_wallfixer_C" &&
            record.ints.size() == 1 && record.ints[0].size() == 1)
            charge = &record.ints[0][0];
    };
    for (size_t i = 0; i < items.hold.size(); ++i) scan(items.hold[i].data, i == 0);
    for (auto& item : items.inventory) scan(item, false);
    for (auto& item : items.equipment) scan(item.data, false);
    return count == 1 ? charge : nullptr;
}
}
