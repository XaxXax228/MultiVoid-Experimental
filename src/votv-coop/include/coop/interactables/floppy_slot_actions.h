#pragma once

#include "coop/net/session.h"
#include "ue_wrap/devices/floppy_slot.h"

#include <vector>

namespace coop::floppy_slot_actions {
using Kind = ue_wrap::floppy_slot::DeviceKind;

// 0 and 1 belong to slot claims and canonical state. All action phases use this same reliable lane.
enum class Op : uint8_t { InsertWorld = 2, Eject, ReserveHand, GrantHand, PlacedHand, Cancel };
void Tick(net::Session& session);
void Receive(net::Session& session, uint8_t sender, const std::vector<uint8_t>& packet);
void OnDiscPlaced(uint8_t slot, const std::wstring& key, void* actor);
void OnPeerGone(uint8_t slot);
void Reset();
}

// The action path and the existing state path share device identity, sequence allocation and publication.
namespace coop::floppy_slot_sync {
using ActionDevice = ue_wrap::floppy_slot::DeviceKind;
bool AddressOf(void* device, ActionDevice& kind, uint8_t& index);
void* FindDevice(ActionDevice kind, uint8_t index);
bool HaveCanonical(ActionDevice kind);
uint32_t Generation(ActionDevice kind, uint8_t index);
bool SendAction(net::Session& session, uint8_t to, const std::vector<uint8_t>& bytes);
void PublishDevice(net::Session& session, ActionDevice kind, uint8_t index, void* device);
}

