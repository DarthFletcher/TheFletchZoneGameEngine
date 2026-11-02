#pragma once

#include <cstdint>

enum class VaultMissionState : uint8_t
{
    Inactive = 0,
    ActivatingNodes,
    CoreUnlocked,
    Completed,
    Escaped,
    Failed
};

enum class VaultScannerMode : uint8_t
{
    Objectives = 0,
    Threats,
    All
};

enum class CameraMode : uint8_t
{
    FirstPerson = 0,
    ThirdPerson,
    Tactical
};

class Game {
public:
    // Initializes, updates, and shuts down gameplay-owned runtime state.
    bool Initialize(); // ✅ Ensure it matches the cpp function signature
    void Update(float deltaTime);
    void Shutdown();

    // The following accessors expose mission, interaction, scanner, presentation, and camera state to UI.
    VaultMissionState GetVaultMissionState() const;
    const char* GetVaultMissionObjectiveText() const;
    bool HasInteractionTarget() const;
    uint32_t GetInteractionTargetId() const;
    const char* GetInteractionPrompt() const;
    const char* GetInteractionActionLabel() const;
    bool HasVaultWarning() const;
    const char* GetVaultWarningText() const;
    int GetVaultActiveNodeCount() const;
    int GetVaultTotalNodeCount() const;
    bool CanRestartVaultRun() const;
    bool IsVaultCoreUnlocked() const;
    bool IsVaultMissionCompleted() const;
    bool IsVaultMissionEscaped() const;
    bool IsVaultMissionFailed() const;
    bool CanAdvanceToNextVault() const;
    bool AdvanceToNextVaultNow();
    float GetNextVaultAutoAdvanceSecondsRemaining() const;
    const char* GetVaultProgressionLabel() const;
    const char* GetNextVaultButtonLabel() const;
    void GetVaultMoodAccentColor(float& r, float& g, float& b) const;
    void GetVaultMoodSecondaryColor(float& r, float& g, float& b) const;
    bool IsTutorialVault() const;
    const char* GetVaultTutorialHeader() const;
    const char* GetVaultTutorialHintPrimary() const;
    const char* GetVaultTutorialHintSecondary() const;
    bool HasVaultContextHint() const;
    const char* GetVaultContextHintTitle() const;
    const char* GetVaultContextHintText() const;
    float GetVaultContextHintAlpha() const;
    bool HasVaultScannerTarget() const;
    const char* GetVaultScannerTargetLabel() const;
    float GetVaultScannerDistance() const;
    float GetVaultScannerStrength() const;
    float GetVaultScannerDirectionAngleRadians() const;
    VaultScannerMode GetVaultScannerMode() const;
    void SetVaultScannerMode(VaultScannerMode mode);
    bool HasVaultThreatSignal() const;
    float GetVaultThreatSignalStrength() const;
    CameraMode GetCameraMode() const;
    void SetCameraMode(CameraMode mode);
    const char* GetCameraModeLabel() const;
    const char* GetNextVaultActionText() const;
    const char* GetVaultEndOverlayTitle() const;
    const char* GetVaultEndOverlaySubtitle() const;
    bool HasVaultPresentationBanner() const;
    const char* GetVaultPresentationBannerText() const;
    float GetVaultPresentationBannerAlpha() const;
    bool HasVaultFailPulse() const;
    float GetVaultFailPulseAlpha() const;
};
