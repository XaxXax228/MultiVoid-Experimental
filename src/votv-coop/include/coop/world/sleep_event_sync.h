#pragma once
#include "coop/net/protocol.h"
namespace coop::net { class Session; }
namespace coop::sleep_event_sync {
void Install(net::Session* session);
void IdentifyBed(net::SleepBedRestPayload& message);
void RecordRest(int slot, const net::SleepBedRestPayload& message);
void RemoteWoke(net::Session& session, int slot);
void ForgetSlot(int slot);
void Reset();
bool OnCue(const net::EventCuePayload& cue);
}
