#include "VaultCampaign.h"

#include <algorithm>
#include <cctype>
#include <filesystem>

namespace VaultCampaign
{
    // Extracts and lowercases the filename used by campaign routing.
    std::string GetSceneFilenameLower(const std::string& scenePath)
    {
        std::string filename = std::filesystem::path(scenePath).filename().string();
        std::transform(filename.begin(), filename.end(), filename.begin(), [](unsigned char c)
        {
            return static_cast<char>(std::tolower(c));
        });
        return filename;
    }

    // Returns the next campaign scene path for a recognized scene, or null at the end/unknown.
    const char* GetNextVaultScenePath(const std::string& sceneFilenameLower)
    {
        if (sceneFilenameLower == "vault_intro.scene" || sceneFilenameLower == "main.scene")
            return "Assets/Scenes/Vault_Traversal.scene";
        if (sceneFilenameLower == "vault_traversal.scene")
            return "Assets/Scenes/Vault_Priority.scene";
        if (sceneFilenameLower == "vault_priority.scene")
            return "Assets/Scenes/Main.scene";
        return nullptr;
    }

    // Identifies the final authored vault scene.
    bool IsFinalVaultScene(const std::string& sceneFilenameLower)
    {
        return sceneFilenameLower == "vault_priority.scene";
    }

    // Reports whether a recognized nonfinal vault has an automatic next-scene transition.
    bool ShouldAutoAdvanceToNextVault(const std::string& sceneFilenameLower)
    {
        return GetNextVaultScenePath(sceneFilenameLower) != nullptr && !IsFinalVaultScene(sceneFilenameLower);
    }
}
