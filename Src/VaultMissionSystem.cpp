#include "VaultMissionSystem.h"

namespace VaultMissionSystem
{
    // Returns whether the mission has ended in failure or escape.
    bool IsTerminalState(VaultMissionState state)
    {
        return state == VaultMissionState::Failed || state == VaultMissionState::Escaped;
    }

    // Returns whether core completion or escape has been reached.
    bool IsCompletedOrEscaped(VaultMissionState state)
    {
        return state == VaultMissionState::Completed || state == VaultMissionState::Escaped;
    }

    // Allows restart only after failure/escape when a captured level-start snapshot exists.
    bool CanRestartRun(const VaultMission& mission, bool hasLevelStartSnapshot)
    {
        return hasLevelStartSnapshot &&
            (mission.state == VaultMissionState::Escaped || mission.state == VaultMissionState::Failed);
    }

    // Allows progression only after escape and when campaign routing provides another scene.
    bool CanAdvanceToNextVault(const VaultMission& mission, bool hasNextVaultScene)
    {
        return mission.state == VaultMissionState::Escaped && hasNextVaultScene;
    }

    // Returns true when too many nodes have decayed during a nonterminal mission.
    bool ShouldFailFromDecay(const VaultMission& mission)
    {
        return !IsTerminalState(mission.state) &&
            mission.state != VaultMissionState::Completed &&
            mission.decayedNodes >= mission.maxDecayedNodes;
    }

    // Initializes mission counters and timing from discovered vault settings.
    void ResetForDiscoveredVault(VaultMission& mission, const VaultGameplaySettings& settings, int totalNodes)
    {
        mission.state = VaultMissionState::ActivatingNodes;
        mission.totalNodes = totalNodes;
        mission.activatedNodes = 0;
        mission.decayedNodes = 0;
        mission.maxDecayedNodes = settings.maxDecayedNodes;
        mission.nodeDecayDuration = settings.nodeDecayDuration;
        mission.nodeDecayWarningSeconds = settings.nodeDecayWarningSeconds;
        mission.coreUnlocked = false;
    }

    // Stores current active/total node counts for objective and UI consumers.
    void UpdateNodeProgress(VaultMission& mission, int activeNodeCount, int totalNodes)
    {
        mission.totalNodes = totalNodes;
        mission.activatedNodes = activeNodeCount;
    }

    // Updates core availability and moves an in-progress mission between node activation and core-unlocked states.
    void UpdateCoreAvailability(VaultMission& mission, bool coreUnlocked)
    {
        mission.coreUnlocked = coreUnlocked;
        if (mission.state != VaultMissionState::Completed &&
            mission.state != VaultMissionState::Escaped &&
            mission.state != VaultMissionState::Failed)
        {
            mission.state = coreUnlocked ? VaultMissionState::CoreUnlocked : VaultMissionState::ActivatingNodes;
        }
    }
}
