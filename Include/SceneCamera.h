#pragma once

#include <DirectXMath.h>
#include "CameraData.h"
#include "EditorState.h"

class SceneCamera
{
public:
    enum class ProjectionMode
    {
        Perspective,
        Orthographic
    };

    enum class ViewPreset
    {
        View3D,
        View2D
    };

    // Initializes the editor camera to its default perspective orbit view.
    SceneCamera();

    // Returns the left-handed view matrix derived from eye, target, and up.
    DirectX::XMMATRIX GetView() const;
    // Returns a perspective projection using aspect, clamped to a safe default.
    DirectX::XMMATRIX GetProj(float aspect) const;
    // Returns an orthographic projection preserving the configured view height.
    DirectX::XMMATRIX GetOrthoProj(float aspect) const;
    // Packages camera position, clip values, and selected projection matrices.
    CameraData GetCameraData(float aspect, bool ortho) const;
    // Uses the camera's current projection mode when building CameraData.
    CameraData GetCameraData(float aspect) const;

    // Sets the camera eye point in world space.
    void SetEye(float x, float y, float z) { eye_ = DirectX::XMVectorSet(x, y, z, 1.0f); }
    // Sets the camera look-at target in world space.
    void SetTarget(float x, float y, float z) { target_ = DirectX::XMVectorSet(x, y, z, 1.0f); }
    // Sets the camera up direction.
    void SetUp(float x, float y, float z) { up_ = DirectX::XMVectorSet(x, y, z, 0.0f); }

    void SetFovYRadians(float fovY) { fovY_ = fovY; }
    void SetNearFar(float nearZ, float farZ) { nearZ_ = nearZ; farZ_ = farZ; }
    void SetOrthoHeight(float h) { orthoHeight_ = h; }

    void SetProjectionMode(ProjectionMode mode) { projectionMode_ = mode; }
    ProjectionMode GetProjectionMode() const { return projectionMode_; }
    void ToggleProjectionMode() { projectionMode_ = (projectionMode_ == ProjectionMode::Perspective) ? ProjectionMode::Orthographic : ProjectionMode::Perspective; }
    // Updates and clamps mouse/gamepad navigation tuning values.
    void SetNavigationTuning(bool invertX, bool invertY, bool smoothLook, float lookSmoothing, float flyLookSpeed, float orbitLookSpeed, float flyMoveSpeed,
        float gamepadStickDeadzone, float gamepadLookSensitivity, float gamepadMoveSensitivity, float gamepadZoomSensitivity);

    // Switches between 3D perspective and 2D orthographic editor presets.
    void SetViewPreset(ViewPreset preset);
    ViewPreset GetViewPreset() const { return viewPreset_; }

    // Restores the default orbit pivot, orientation, distance, and projection.
    void ResetToDefaultView();
    void SetFrontView();
    void SetBackView();
    void SetRightView();
    void SetLeftView();
    void SetTopView();
    void SetBottomView();

    // Moves the orbit pivot to position while preserving view direction.
    void FocusOn(const DirectX::XMFLOAT3& position, float distance = 5.0f);
    void FocusOnPoint(const DirectX::XMFLOAT3& position, float distance = 5.0f) { FocusOn(position, distance); }
    // Updates navigation using the default TFZ_RMB control scheme.
    void UpdateEditorNavigation(float deltaTime, bool allowInput);
    // Consumes editor mouse/gamepad input for the selected navigation scheme.
    void UpdateEditorNavigation(float deltaTime, bool allowInput, CameraNavMode navMode);

    // Orbit camera controls (Scene view)
    void UpdateOrbit(float deltaX, float deltaY, float wheelDelta, bool orbit, bool pan, bool precision);
    DirectX::XMVECTOR GetEye() const { return eye_; }

    float GetYaw() const { return yaw_; }
    float GetPitch() const { return pitch_; }
    float GetDistance() const { return distance_; }
    DirectX::XMVECTOR GetTarget() const { return target_; }
    float GetOrthoHeight() const { return orthoHeight_; }
    bool IsFreelooking() const { return freelooking_; }
    DirectX::XMFLOAT3 GetPosition() const;
    DirectX::XMFLOAT3 GetForward() const;
    DirectX::XMFLOAT3 GetRight() const;
    DirectX::XMFLOAT3 GetUp() const;
    bool Is2DMode() const { return viewPreset_ == ViewPreset::View2D; }

private:
    // Backing vectors used for rendering.
    DirectX::XMVECTOR eye_ = DirectX::XMVectorSet(0.0f, 0.0f, -1.0f, 1.0f);
    DirectX::XMVECTOR target_ = DirectX::XMVectorSet(0.0f, 0.5f, 0.0f, 1.0f);
    DirectX::XMVECTOR up_ = DirectX::XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    DirectX::XMVECTOR orbitPivot_ = DirectX::XMVectorSet(0.0f, 0.5f, 0.0f, 1.0f);

    float controlTickAccumulator_ = 0.0f;
    DirectX::XMFLOAT2 pendingMouseDelta_{ 0.0f, 0.0f };
    float pendingMouseWheel_ = 0.0f;

    // Orbit state
    float yaw_ = DirectX::XM_PIDIV4;
    float pitch_ = DirectX::XMConvertToRadians(-25.0f);
    float distance_ = 10.0f;
    bool freelooking_ = false;
    ProjectionMode projectionMode_ = ProjectionMode::Perspective;
    ViewPreset viewPreset_ = ViewPreset::View3D;
    bool invertLookX_ = false;
    bool invertLookY_ = false;
    bool smoothLook_ = true;
    float lookSmoothing_ = 0.10f;
    float flyLookSpeed_ = 0.0018f;
    float orbitLookSpeed_ = 0.0100f;
    float flyMoveSpeed_ = 8.0f;
    float gamepadStickDeadzone_ = 0.18f;
    float gamepadLookSensitivity_ = 1.0f;
    float gamepadMoveSensitivity_ = 1.0f;
    float gamepadZoomSensitivity_ = 1.0f;
    bool orbitInteracting_ = false;
    bool altOrbitLatched_ = false;
    bool gamepadFocusPressed_ = false;
    DirectX::XMFLOAT2 smoothedLookDelta_{ 0.0f, 0.0f };

    float fovY_ = DirectX::XMConvertToRadians(60.0f);
    float nearZ_ = 0.1f;
    float farZ_ = 100.0f;
    float orthoHeight_ = 10.0f;
};
