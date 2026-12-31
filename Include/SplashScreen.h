#pragma once
#include <string>
#include "SplashSequence.h"

namespace SplashScreen
{
    // Ensures the splash image is uploaded to the GPU (safe to call every frame)
    void EnsureGPUTexture();

    bool Initialize(const char* imagePath);
    void SetStatusText(const char* text);
    // Draw the Options submenu for next-launch settings.
    void DrawStartupMenu();
    // Draws and advances an editor-only splash replay without touching boot presentation state.
    void DrawPreviewOverlay();
    // Reports whether the editor-only replay currently owns editor input.
    bool IsPreviewActive();
    // Releases cached artwork previews after the graphics queue has been synchronized.
    void ReleasePreviewResources();
    void Render();
    void Shutdown();
    void ShowForSeconds(float seconds);
    void Show();
    void RequestFinish();
    void SetMinimumShowTime(float seconds);
    bool IsVisible();
    void DrawSplash();
    void Update(float dt);
    bool IsFinished();
}