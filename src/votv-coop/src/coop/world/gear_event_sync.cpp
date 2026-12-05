#include "coop/world/gear_event_sync.h"
#include "coop/net/session.h"
#include "coop/world/spawn_authority.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/component_calls.h"
#include "ue_wrap/core/fname_utils.h"
#include "ue_wrap/core/game_thread.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_component.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/world/world_singleton.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <string>

namespace coop::gear_event_sync {
namespace {
namespace R = ue_wrap::reflection;
namespace E = ue_wrap::engine;
namespace W = ue_wrap::world_identity;
namespace SG = ue_wrap::script_gate;
using Clock = std::chrono::steady_clock;
constexpr uint32_t kGears = 0x47454152;
// Stock gen_gear performs thirteen placement attempts within 100,000 cm of origin.
// Four-centimetre coordinates and a uniform hundredth-scale fit the entire draw into one packet.
constexpr int kLimit = 13;
struct Gear {
    int16_t x, y, z, pitch, yaw, roll;
    uint16_t scale;
    uint8_t mesh, reserved;
};
struct Message { net::EventCuePayload cue; Gear gears[kLimit]; };
static_assert(sizeof(Message) == net::kMaxReliablePayload);
const wchar_t* const meshes[] = {L"", L"gear2_Cube_001", L"gear2_Cube_002", L"gear2_Cube_003",
                                  L"gear2_Cube_004", L"gear2_Cube_005", L"gear2_Cube_006"};
struct Array { void** data; int32_t count, capacity; };
UE_FACT_FN(kGenerate, "gear_event", L"gearer_C", L"gen_gear", Declared);
// runTrigger stops the sound and destroys every generated component.
UE_FACT_FN(kClear, "gear_event", L"gearer_C", L"runTrigger", Declared);
net::Session* session = nullptr;
uint32_t world = 0, sendSeq = 0, receiveSeq = 0;
bool haveSent = false, pending = false;
Message previous{}, desired{};
Clock::time_point poll{}, refresh{};
void CheckWorld() {
    (void)W::CurrentWorld();
    if (W::Generation() == world) return;
    world = W::Generation();
    haveSent = pending = false;
    receiveSeq = 0;
    poll = refresh = {};
}
SG::Verdict Gate(const SG::Call&) {
    return spawn_authority::IsActiveClientSession() ? SG::Verdict::Cancel : SG::Verdict::Run;
}
template<class T> T* Field(void* object, R::InstanceOffset& field) {
    const int off = object ? field.Of(object) : -1;
    return off < 0 ? nullptr : reinterpret_cast<T*>(static_cast<uint8_t*>(object) + off);
}
Array* Gears(void* actor) {
    static R::InstanceOffset member(L"gears");
    auto* a = Field<Array>(actor,member);
    return a && a->count >= 0 && a->count <= kLimit && a->capacity >= a->count &&
           (!a->capacity || a->data) ? a : nullptr;
}
void* Voice(void* actor) {
    static R::InstanceOffset member(L"gears_loop_Cue");
    auto* p = Field<void*>(actor,member);
    return p && *p && R::IsLive(*p) ? *p : nullptr;
}
bool Active(void* object, bool& active) {
    int32_t offset;
    uint8_t mask;
    if (!object || !R::FindBoolProperty(R::ClassOf(object),L"bIsActive",offset,mask)) return false;
    active = (static_cast<uint8_t*>(object)[offset] & mask) != 0;
    return true;
}
bool Pack(float n, float multiplier, int16_t& packed) {
    const float scaled = std::round(n * multiplier);
    if (!(scaled >= -32768 && scaled <= 32767)) return false;
    packed = static_cast<int16_t>(scaled);
    return true;
}
bool ReadPart(void* part, Gear& gear) {
    static R::InstanceOffset meshProp(L"StaticMesh"), scaleProp(L"RelativeScale3D");
    if (!part || !R::IsLive(part)) return false;
    auto* mesh = Field<void*>(part,meshProp);
    auto* scale = Field<ue_wrap::FVector>(part,scaleProp);
    if (!mesh || !scale || !(scale->X > 0 && scale->X <= 650) ||
        scale->X != scale->Y || scale->X != scale->Z) return false;
    if (*mesh) {
        if (!R::IsLive(*mesh)) return false;
        for (int i = 1; i <= 6; ++i) if (R::NameEquals(R::NameOf(*mesh),meshes[i])) gear.mesh = static_cast<uint8_t>(i);
        if (!gear.mesh) return false;
    }
    ue_wrap::FVector p{};
    ue_wrap::FRotator r{};
    gear.scale = static_cast<uint16_t>(std::lround(scale->X * 100));
    return E::TryGetComponentLocation(part,p) && E::TryGetComponentWorldRotation(part,r) &&
           Pack(p.X,.25f,gear.x) && Pack(p.Y,.25f,gear.y) && Pack(p.Z,.25f,gear.z) &&
           Pack(r.Pitch,100,gear.pitch) && Pack(r.Yaw,100,gear.yaw) && Pack(r.Roll,100,gear.roll);
}
bool Read(void* actor, Message& m) {
    Array* a = Gears(actor);
    bool playing = false;
    if (!a || !Active(Voice(actor),playing)) return false;
    m.cue = {kGears, float(a->count), float(playing), 0.f, 0};
    for (int i = 0; i < a->count; ++i) if (!ReadPart(a->data[i],m.gears[i])) return false;
    return true;
}
bool Same(const Message& a, const Message& b) {
    return a.cue.x == b.cue.x && a.cue.y == b.cue.y &&
        !std::memcmp(a.gears,b.gears,static_cast<size_t>(a.cue.x)*sizeof(Gear));
}
void Send(int slot, Message& m) {
    if (++sendSeq == 0) ++sendSeq;
    m.cue.occurrence = sendSeq;
    const int n = static_cast<int>(sizeof(m.cue)) + static_cast<int>(m.cue.x) * static_cast<int>(sizeof(Gear));
    if (slot >= 0) session->SendReliableToSlot(slot,net::ReliableKind::EventCue,&m,n);
    else if (session->SendReliable(net::ReliableKind::EventCue,&m,n)) {
        previous = m;
        haveSent = true;
        refresh = Clock::now() + std::chrono::seconds(15);
    }
}
ue_wrap::FRotator Rotation(const Gear& g) {
    return {g.pitch / 100.f, g.yaw / 100.f, g.roll / 100.f};
}
bool SamePart(const Gear& a, const Gear& b) {
    // At vertical pitch UE can return different yaw/roll pairs for the same mesh pose.
    // Quantizing three Euler angles to hundredths of a degree can add up to 0.03 degrees.
    return a.x == b.x && a.y == b.y && a.z == b.z && a.scale == b.scale && a.mesh == b.mesh &&
           E::RotatorAngleDeg(Rotation(a), Rotation(b)) <= 0.04f;
}
void* Function(void* object, const wchar_t* name) {
    return R::FindDispatchFunctionCached(R::ClassOf(object),name);
}
void* Create(void* actor, const Gear& gear) {
    void* mesh = nullptr;
    if (gear.mesh) {
        const std::wstring name = meshes[gear.mesh];
        const std::wstring path = L"/Game/meshes/gears/oldd/" + name + L"." + name;
        mesh = ue_wrap::asset_load::LoadObjectByPath(path.c_str());
        if (!mesh) return nullptr;
    }
    ue_wrap::FTransform transform{};
    const float scale = gear.scale / 100.f;
    transform.SX = transform.SY = transform.SZ = scale;
    ue_wrap::ParamFrame add(Function(actor,L"AddComponent"));
    const auto name = ue_wrap::fname_utils::StringToFName(L"NODE_AddStaticMeshComponent-0");
    if (!add.valid() || !add.Set(L"TemplateName",name) || !add.Set(L"RelativeTransform",transform) ||
        !ue_wrap::Call(actor,add)) return nullptr;
    void* part = add.Get<void*>(L"ReturnValue");
    if (!part) return nullptr;
    const ue_wrap::FVector location{4.f*gear.x,4.f*gear.y,4.f*gear.z};
    const ue_wrap::FRotator rotation = Rotation(gear);
    ue_wrap::ParamFrame move(Function(part,L"K2_SetWorldLocationAndRotation"));
    // SetStaticMesh accepts nullptr for the native empty mesh draw too.
    ue_wrap::ParamFrame setMesh(Function(part,L"SetStaticMesh"));
    if (!move.valid() || !move.Set(L"NewLocation",location) || !move.Set(L"NewRotation",rotation) ||
        !ue_wrap::Call(part,move) || !setMesh.valid() || !setMesh.Set<void*>(L"NewMesh",mesh) ||
        !ue_wrap::Call(part,setMesh)) {
        E::DestroyComponent(part,actor);
        return nullptr;
    }
    return part;
}
bool Apply(void* actor, const Message& state) {
    Array* a = Gears(actor);
    void* voice = Voice(actor);
    bool active;
    if (!a || !Active(voice,active)) return false;
    // Compare the installed parts before replacing them. Repeated seeds and an
    // audio-only edge must not tear down the scene or restart its loop.
    const int count = static_cast<int>(state.cue.x);
    bool matching = a->count == count;
    for (int i = 0; matching && i < count; ++i) {
        Gear current{};
        matching = ReadPart(a->data[i],current) && SamePart(current, state.gears[i]);
    }
    if (!matching) {
        auto** fresh = count ? static_cast<void**>(R::EngineAlloc(count*sizeof(void*),alignof(void*))) : nullptr;
        if (count && !fresh) return false;
        for (int i = 0; i < count; ++i) {
            fresh[i] = Create(actor,state.gears[i]);
            if (!fresh[i]) {
                for (int j = 0; j < i; ++j) E::DestroyComponent(fresh[j],actor);
                R::EngineFree(fresh);
                return false;
            }
        }
        const Array old = *a;
        *a = {fresh,count,count};
        for (int i = 0; i < old.count; ++i)
            if (old.data[i] && R::IsLive(old.data[i])) E::DestroyComponent(old.data[i],actor);
        if (old.data) R::EngineFree(old.data);
    }
    return active == bool(state.cue.y) || ue_wrap::component_calls::SetActive(voice,state.cue.y != 0,false);
}
}
void Tick(net::Session* s) {
    session = s;
    if (!s || !s->running() || !ue_wrap::game_thread::IsGameThread()) return;
    CheckWorld();
    if (W::CurrentWorldKind() != W::WorldKind::Gameplay || Clock::now() < poll) return;
    poll = Clock::now() + std::chrono::seconds(1);
    static bool watched = false;
    if (!watched) watched = SG::WatchName(kGenerate,kGears,Gate,nullptr) && SG::WatchName(kClear,kGears,Gate,nullptr);
    if (s->role() == net::Role::Host && s->AnyWorldReadyPeer()) {
        Message state{};
        if (Read(ue_wrap::world_singleton::Find(L"gearer_C"),state) &&
            (!haveSent || !Same(state,previous) || Clock::now() >= refresh)) Send(-1,state);
    } else if (s->role() == net::Role::Client && pending) {
        if (Apply(ue_wrap::world_singleton::Find(L"gearer_C"),desired)) pending = false;
    }
}
void OnJoin(int slot) {
    if (!session || session->role() != net::Role::Host) return;
    CheckWorld();
    Message m{};
    if (Read(ue_wrap::world_singleton::Find(L"gearer_C"),m)) Send(slot,m);
}
bool Take(const net::EventCuePayload& cue, const void* bytes, size_t length) {
    if (cue.cueId != kGears) return false;
    if (!ue_wrap::game_thread::IsGameThread() || !session || session->role() != net::Role::Client ||
        !cue.occurrence || !(cue.x >= 0 && cue.x <= kLimit) || float(int(cue.x)) != cue.x ||
        (cue.y != 0 && cue.y != 1) || length != sizeof(cue)+static_cast<size_t>(cue.x)*sizeof(Gear)) return true;
    CheckWorld();
    if (receiveSeq && int32_t(cue.occurrence-receiveSeq) <= 0) return true;
    Message m{};
    std::memcpy(&m,bytes,length);
    for (int i = 0; i < int(cue.x); ++i) {
        const auto& g = m.gears[i];
        if (g.mesh > 6 || !g.scale || g.scale > 65000) return true;
    }
    desired = m;
    receiveSeq = cue.occurrence;
    pending = true;
    poll = {};
    return true;
}
void Reset() {
    session = nullptr;
    world = sendSeq = receiveSeq = 0;
    haveSent = pending = false;
    poll = refresh = {};
}
}
