#include "locker_scare.h"
#include "coop/net/protocol.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/facts/function_row.h"

#include <cmath>
#include <cstring>

namespace coop::locker_scare {
namespace {
namespace R = ue_wrap::reflection;
namespace SG = ue_wrap::script_gate;
UE_FACT_FN(kStart, "locker_scare", L"lockerguy_C", L"ReceiveBeginPlay", Declared);
thread_local void* silent = nullptr;
bool watching = false;
SG::Verdict OnStart(const SG::Call& call) {
    return call.object == silent && silent ? SG::Verdict::Cancel : SG::Verdict::Run;
}
void* Timeline(void* actor) {
    static R::InstanceOffset link(L"a");
    const int offset = actor ? link.Of(actor) : -1;
    if (offset < 0) return nullptr;
    void* timeline = *reinterpret_cast<void**>(static_cast<uint8_t*>(actor) + offset);
    return timeline && R::IsLive(timeline) ? timeline : nullptr;
}
void Watch() {
    if (!watching) watching = SG::WatchName(kStart, 0x4c4b5248, &OnStart, nullptr);
}
}
void WritePhase(void* actor, bool snapshot, net::WorldActorSpawnPayload& p) {
    p.birth[0] = uint8_t(snapshot);
    float at = 0;
    if (void* timeline = Timeline(actor)) {
        ue_wrap::ParamFrame f(R::FindDispatchFunctionCached(R::ClassOf(timeline), L"GetPlaybackPosition"));
        if (f.valid() && ue_wrap::Call(timeline, f)) at = f.Get<float>(L"ReturnValue");
    }
    std::memcpy(p.birth + 1, &at, sizeof(at));
    p.birthLen = 1 + sizeof(at);
}
JoinScope::JoinScope(void* actor, const net::WorldActorSpawnPayload& p) {
    if (!actor || p.birthLen != 1 + sizeof(float) || p.birth[0] > 1) return;
    float at;
    std::memcpy(&at, p.birth + 1, sizeof(at));
    if (!std::isfinite(at) || at < 0 || at > 1) return;
    actor_ = actor;
    at_ = at;
    silent_ = p.birth[0] != 0;
    if (silent_) {
        Watch();
        SG::ResolvePendingNames();
        silent = actor;
    }
}
JoinScope::~JoinScope() {
    if (silent_ && silent == actor_) silent = nullptr;
}
void JoinScope::StartTimeline() {
    void* timeline = Timeline(actor_);
    if (!timeline) return;
    ue_wrap::ParamFrame seek(R::FindDispatchFunctionCached(R::ClassOf(timeline), L"SetPlaybackPosition"));
    if (seek.valid() && seek.Set<float>(L"NewPosition", at_) && seek.Set<bool>(L"bFireUpdate", true) &&
        seek.Set<bool>(L"bFireEvents", false)) ue_wrap::Call(timeline, seek);
    if (silent_) {
        ue_wrap::ParamFrame play(R::FindDispatchFunctionCached(R::ClassOf(timeline), L"Play"));
        if (play.valid()) ue_wrap::Call(timeline, play);
    }
}
}
