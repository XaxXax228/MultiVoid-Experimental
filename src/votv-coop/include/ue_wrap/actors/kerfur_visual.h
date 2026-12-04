#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace ue_wrap::kerfur_visual {

// Stable indices of the 0.9.0n list_kerfurDrip data table. Zero ends the list.
constexpr size_t kAccessoryCount = 12;
using AccessoryRows = std::array<uint8_t, kAccessoryCount>;

constexpr bool ValidAccessoryRows(const AccessoryRows& rows) {
    unsigned seen = 0;
    bool ended = false;
    for (uint8_t row : rows) {
        if (!row) {
            ended = true;
            continue;
        }
        if (ended || row > kAccessoryCount || (seen & (1u << row))) return false;
        seen |= 1u << row;
    }
    return true;
}

uint8_t AccessoryId(std::wstring_view name);
const wchar_t* AccessoryName(uint8_t row);
bool ReadAccessories(void* actor, AccessoryRows& rows);
bool DriveAccessories(void* actor, const AccessoryRows& rows);
bool RunEquip(void* actor, void* player, void* held, uint8_t row);
bool RunUnequip(void* actor, uint8_t row);

// The cooked pat montage has one meowPat notify. Its Blueprint increments meow by
// 0.02 and takes the player-0 reaction branch only above 1.0.
constexpr bool SafeGuestPatMeter(float meow) { return meow >= 0.f && meow + 0.02f <= 1.f; }
bool CanAcceptGuestPat(void* actor);

enum class Montage : uint8_t { None, Body, Subaction, Face };

struct MontageSample {
    Montage montage = Montage::None;
    float time = 0.f;
    float rate = 1.f;
};

constexpr uint8_t MontageSection(Montage montage, float time) {
    if (montage == Montage::Face) return time >= 1.5416666f ? 1 : 0;
    if (montage != Montage::Body) return 0;
    // CompositeSections in the cooked 0.9.0n body montage, in timeline order.
    if (time >= 35.9166679f) return 4;  // nosus
    if (time >= 29.875f) return 3;      // pat
    if (time >= 15.75f) return 2;       // report
    return time >= 1.75f ? 1 : 0;       // fixServer / serverFix
}

constexpr uint16_t MontageTimeCs(MontageSample sample) {
    if (!(sample.time > 0.f)) return 0;
    if (sample.time >= 655.34f) return 65535;
    const auto floor = static_cast<uint16_t>(sample.time * 100.f);
    // If rounding down would start in the previous section, round up inside this one.
    const bool previous = MontageSection(sample.montage, floor * 0.01f) <
                          MontageSection(sample.montage, sample.time);
    return static_cast<uint16_t>(floor + (previous ? 1 : 0));
}

enum class MontageUpdate { Keep, Start, Stop, Seek };

constexpr MontageUpdate ChooseMontageUpdate(MontageSample previous, MontageSample wanted, MontageSample local) {
    if (wanted.montage == Montage::None)
        return local.montage == Montage::None ? MontageUpdate::Keep : MontageUpdate::Stop;
    if (previous.montage != wanted.montage || wanted.time + 0.03f < previous.time ||
        MontageSection(previous.montage, previous.time) != MontageSection(wanted.montage, wanted.time))
        return MontageUpdate::Start;
    // A client may finish a one-shot just before the last in-flight sample arrives. Leave it
    // stopped until the host announces a new playback or the authoritative time restarts.
    if (local.montage == Montage::None) return MontageUpdate::Keep;
    if (local.montage != wanted.montage) return MontageUpdate::Start;
    const float delta = local.time - wanted.time;
    return (delta > 0.35f || delta < -0.35f || local.rate != wanted.rate) ? MontageUpdate::Seek
                                                                      : MontageUpdate::Keep;
}

struct VisualState {
    MontageSample body, face;
    float grab = 0.f;
    bool hasBody = false, hasFace = false, hasGrab = false;
    bool onAtv = false, hasAtv = false;
    bool animating = false, hasAnimating = false;
};

struct MontageCursor {
    void* anim = nullptr;
    int32_t index = -1;
    MontageSample sample;
};

struct AppliedVisual {
    MontageCursor body, face;
};

// Read the native montage phase and AnimBP inputs on the game thread. Drive only the
// mirror's visual state. No callback proxy is installed and no gameplay verb is fired.
VisualState ReadVisual(void* actor);
void DriveVisual(void* actor, const VisualState& visual, AppliedVisual& applied);

}  // namespace ue_wrap::kerfur_visual
