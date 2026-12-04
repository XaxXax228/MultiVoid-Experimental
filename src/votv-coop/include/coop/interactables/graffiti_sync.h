#pragma once

#include <cstddef>

namespace coop::net { class Session; }
namespace ue_wrap::script_gate { struct Call; enum class Verdict : unsigned char; }
namespace coop::graffiti_sync {
bool IsGraffiti(void* actor);
void Install(net::Session* session);
void Reset();
void Tick();
void Join(int slot);
bool Receive(const void* payload, size_t length, int sender);
ue_wrap::script_gate::Verdict CleanPre(const ue_wrap::script_gate::Call& call);
void CleanPost(const ue_wrap::script_gate::Call& call);
bool ClientHasType(int type);
}
