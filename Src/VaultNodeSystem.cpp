#include "VaultNodeSystem.h"

namespace VaultNodeSystem
{
    // Finds a mutable authoring/runtime node binding by source scene instance ID.
    VaultGameplayState::NodeBinding* FindNodeBindingById(VaultGameplayState& state, uint32_t instanceId)
    {
        for (VaultGameplayState::NodeBinding& node : state.nodes)
        {
            if (node.instanceId == instanceId)
                return &node;
        }
        return nullptr;
    }

    // Finds a const node binding by source scene instance ID.
    const VaultGameplayState::NodeBinding* FindNodeBindingById(const VaultGameplayState& state, uint32_t instanceId)
    {
        for (const VaultGameplayState::NodeBinding& node : state.nodes)
        {
            if (node.instanceId == instanceId)
                return &node;
        }
        return nullptr;
    }

    // Returns the decaying node with the smallest remaining timer, or null.
    const VaultGameplayState::NodeBinding* FindMostUrgentDecayingNode(const VaultGameplayState& state)
    {
        const VaultGameplayState::NodeBinding* bestNode = nullptr;
        for (const VaultGameplayState::NodeBinding& node : state.nodes)
        {
            if (node.state != VaultGameplayState::NodeState::Decaying)
                continue;
            if (!bestNode || node.decayTimer < bestNode->decayTimer)
                bestNode = &node;
        }
        return bestNode;
    }

    // Resolves and caches the runtime entity for a node binding, then returns its component.
    VaultNodeComponent* FindRuntimeComponent(RuntimeWorld* runtimeWorld, VaultGameplayState::NodeBinding& nodeBinding)
    {
        if (!runtimeWorld)
            return nullptr;

        if (nodeBinding.runtimeEntity == kInvalidRuntimeEntityId)
            nodeBinding.runtimeEntity = runtimeWorld->FindBySourceSceneInstanceId(nodeBinding.instanceId);

        return nodeBinding.runtimeEntity != kInvalidRuntimeEntityId
            ? runtimeWorld->GetVaultNode(nodeBinding.runtimeEntity)
            : nullptr;
    }

    // Copies runtime node type/state/timers into the gameplay binding.
    void SyncBindingFromRuntime(RuntimeWorld* runtimeWorld, VaultGameplayState::NodeBinding& nodeBinding)
    {
        VaultNodeComponent* runtimeNode = FindRuntimeComponent(runtimeWorld, nodeBinding);
        if (!runtimeNode)
            return;

        nodeBinding.type = ToVaultNodeType(runtimeNode->type);
        nodeBinding.state = ToVaultNodeState(runtimeNode->state);
        nodeBinding.decayTimer = runtimeNode->decayTimer;
        nodeBinding.decayDuration = runtimeNode->decayDuration;
        nodeBinding.stabilizeDuration = runtimeNode->stabilizeDuration;
        nodeBinding.stabilizeProgress = runtimeNode->stabilizeProgress;
        nodeBinding.warningPlayed = runtimeNode->warningPlayed;
    }

    // Copies gameplay node type/state/timers into the runtime component.
    void SyncBindingToRuntime(RuntimeWorld* runtimeWorld, VaultGameplayState::NodeBinding& nodeBinding)
    {
        VaultNodeComponent* runtimeNode = FindRuntimeComponent(runtimeWorld, nodeBinding);
        if (!runtimeNode)
            return;

        runtimeNode->type = ToRuntimeNodeType(nodeBinding.type);
        runtimeNode->state = ToRuntimeNodeState(nodeBinding.state);
        runtimeNode->decayTimer = nodeBinding.decayTimer;
        runtimeNode->decayDuration = nodeBinding.decayDuration;
        runtimeNode->stabilizeDuration = nodeBinding.stabilizeDuration;
        runtimeNode->stabilizeProgress = nodeBinding.stabilizeProgress;
        runtimeNode->warningPlayed = nodeBinding.warningPlayed;
    }
}
