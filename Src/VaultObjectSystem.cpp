#include "VaultObjectSystem.h"

namespace VaultObjectSystem
{
    // Resolves and caches a ring's runtime entity, returning its component when present.
    VaultRingComponent* FindRingRuntimeComponent(RuntimeWorld* runtimeWorld, VaultGameplayState::RingBinding& ringBinding)
    {
        if (!runtimeWorld)
            return nullptr;

        if (ringBinding.runtimeEntity == kInvalidRuntimeEntityId)
            ringBinding.runtimeEntity = runtimeWorld->FindBySourceSceneInstanceId(ringBinding.instanceId);

        return ringBinding.runtimeEntity != kInvalidRuntimeEntityId
            ? runtimeWorld->GetVaultRing(ringBinding.runtimeEntity)
            : nullptr;
    }

    // Resolves and caches a ring's runtime entity, returning its mutable transform.
    RuntimeTransformComponent* FindRingRuntimeTransform(RuntimeWorld* runtimeWorld, VaultGameplayState::RingBinding& ringBinding)
    {
        if (!runtimeWorld)
            return nullptr;

        if (ringBinding.runtimeEntity == kInvalidRuntimeEntityId)
            ringBinding.runtimeEntity = runtimeWorld->FindBySourceSceneInstanceId(ringBinding.instanceId);

        return ringBinding.runtimeEntity != kInvalidRuntimeEntityId
            ? runtimeWorld->GetTransform(ringBinding.runtimeEntity)
            : nullptr;
    }

    // Writes ring active/completed presentation state to its runtime component.
    void SyncRingBindingToRuntime(RuntimeWorld* runtimeWorld, VaultGameplayState::RingBinding& ringBinding, bool active, bool completed)
    {
        VaultRingComponent* runtimeRing = FindRingRuntimeComponent(runtimeWorld, ringBinding);
        if (!runtimeRing)
            return;

        runtimeRing->active = active;
        runtimeRing->completed = completed;
    }

    // Resolves and caches a core binding's runtime component.
    VaultCoreComponent* FindCoreRuntimeComponent(RuntimeWorld* runtimeWorld, VaultGameplayState::CoreBinding& coreBinding)
    {
        if (!runtimeWorld)
            return nullptr;

        if (coreBinding.runtimeEntity == kInvalidRuntimeEntityId)
            coreBinding.runtimeEntity = runtimeWorld->FindBySourceSceneInstanceId(coreBinding.instanceId);

        return coreBinding.runtimeEntity != kInvalidRuntimeEntityId
            ? runtimeWorld->GetVaultCore(coreBinding.runtimeEntity)
            : nullptr;
    }

    // Resolves and caches an exit binding's runtime component.
    VaultExitComponent* FindExitRuntimeComponent(RuntimeWorld* runtimeWorld, VaultGameplayState::ExitBinding& exitBinding)
    {
        if (!runtimeWorld)
            return nullptr;

        if (exitBinding.runtimeEntity == kInvalidRuntimeEntityId)
            exitBinding.runtimeEntity = runtimeWorld->FindBySourceSceneInstanceId(exitBinding.instanceId);

        return exitBinding.runtimeEntity != kInvalidRuntimeEntityId
            ? runtimeWorld->GetVaultExit(exitBinding.runtimeEntity)
            : nullptr;
    }

    // Imports runtime core unlock state into both gameplay state and mission state.
    void SyncCoreBindingFromRuntime(RuntimeWorld* runtimeWorld, VaultGameplayState::CoreBinding& coreBinding, VaultGameplayState& state, VaultMission& mission)
    {
        VaultCoreComponent* runtimeCore = FindCoreRuntimeComponent(runtimeWorld, coreBinding);
        if (!runtimeCore)
            return;

        state.coreUnlocked = runtimeCore->unlocked;
        mission.coreUnlocked = runtimeCore->unlocked;
    }

    // Exports unlock/stabilized mission state to the runtime core component.
    void SyncCoreBindingToRuntime(RuntimeWorld* runtimeWorld, VaultGameplayState::CoreBinding& coreBinding, const VaultGameplayState& state, const VaultMission& mission)
    {
        VaultCoreComponent* runtimeCore = FindCoreRuntimeComponent(runtimeWorld, coreBinding);
        if (!runtimeCore)
            return;

        runtimeCore->unlocked = mission.coreUnlocked || state.coreUnlocked;
        runtimeCore->stabilized = mission.state == VaultMissionState::Completed ||
            mission.state == VaultMissionState::Escaped;
    }

    // Imports runtime exit offset/open state into the gameplay binding.
    void SyncExitBindingFromRuntime(RuntimeWorld* runtimeWorld, VaultGameplayState::ExitBinding& exitBinding)
    {
        VaultExitComponent* runtimeExit = FindExitRuntimeComponent(runtimeWorld, exitBinding);
        if (!runtimeExit)
            return;

        exitBinding.openOffsetY = runtimeExit->openOffsetY;
        exitBinding.opened = runtimeExit->opened;
    }

    // Exports mission unlock/open state and offset to the runtime exit component.
    void SyncExitBindingToRuntime(RuntimeWorld* runtimeWorld, VaultGameplayState::ExitBinding& exitBinding, const VaultMission& mission)
    {
        VaultExitComponent* runtimeExit = FindExitRuntimeComponent(runtimeWorld, exitBinding);
        if (!runtimeExit)
            return;

        runtimeExit->unlocked = mission.state == VaultMissionState::Completed ||
            mission.state == VaultMissionState::Escaped;
        runtimeExit->opened = exitBinding.opened;
        runtimeExit->openOffsetY = exitBinding.openOffsetY;
    }
}
