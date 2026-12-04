#pragma once
namespace coop::net { struct WorldActorSpawnPayload; }
namespace coop::locker_scare {
void WritePhase(void* actor, bool snapshot, net::WorldActorSpawnPayload& payload);
// Only the one materialising snapshot skips the native opening sound. Its
// original material timeline resumes at the host's position after FinishSpawn.
class JoinScope {
public:
    JoinScope(void* actor, const net::WorldActorSpawnPayload& payload);
    ~JoinScope();
    void StartTimeline();
private:
    void* actor_ = nullptr;
    float at_ = 0;
    bool silent_ = false;
};
}
