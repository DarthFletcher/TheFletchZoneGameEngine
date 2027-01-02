#pragma once

#include <windows.h>
#include <dxgi1_6.h>
#include <d3d12.h>
#include <wrl.h>
#include <vector>
#include <combaseapi.h>
#include <chrono>
#include <array>
#include <DirectXMath.h>

#include "Utils.h"
#include "HintMacros.h"
#include "Logger.h"

#include <format>
#include <typeinfo>

// ✅ ImGui Headers
#include "imgui.h"
#include "imgui_impl_win32_custom.h"
#include "imgui_impl_dx12_custom.h"
#include <future>
#include <algorithm>

#include "SceneCamera.h"
#include "Camera.h"
#include "EditorCommon.h"

// Phase 4A: engine-owned mesh container
#include "Mesh.h"
#include "DescriptorAllocator.h"
#include "TextRenderer.h"

// Phase 3A: scene render scaffolding (logs only).
#include "Scene.h"
#include "MaterialContracts.h"

extern HWND mainHwnd;
extern ID3D12DescriptorHeap* g_SRVHeap;

struct Texture;

// Forward declaration (definition in `Mesh.h`).

struct FrameRenderBuffer {
    Microsoft::WRL::ComPtr<ID3D12Resource> IndexBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> VertexBuffer;
};

// Editor setting (kept in Graphics module for now)
inline ViewMode g_EditorViewMode = ViewMode::Mode3D;

struct PickRay
{
    DirectX::XMFLOAT3 origin;
    DirectX::XMFLOAT3 dir;
};

class Entity;
struct Material;

// Temporary bridge until a real Scene/World is wired into rendering.
// Implemented in `Src/Main.cpp`.
const std::vector<Entity*>& GetSceneEntitiesForRendering();

// Phase 3D: resize authority.
enum class ResizeSource : uint8_t
{
    Window,
    DPI,
    User,
    Engine,
    Unknown,
};

class Graphics {
public:
    static constexpr UINT SceneRootParamSceneCB = 0;
    static constexpr UINT SceneRootParamInstanceSRV = 1;
    static constexpr UINT SceneRootParamMaterialCB = 2;
    static constexpr UINT SceneRootParamMaterialAlbedoSRV = 3;
    static constexpr UINT SceneRootParamMaterialNormalSRV = 4;
    static constexpr UINT SceneRootParamMaterialMetallicSRV = 5;
    static constexpr UINT SceneRootParamMaterialRoughnessSRV = 6;

    struct DirectionalLight
    {
        DirectX::XMFLOAT3 direction = { 0.5f, -1.0f, 0.3f };
        float intensity = 1.0f;
        DirectX::XMFLOAT3 color = { 1.0f, 1.0f, 1.0f };
        float ambient = 0.12f;
    };

    void EnsureValidCommandQueue();
    Graphics();
    ~Graphics();

    struct CBAllocation
    {
        D3D12_GPU_VIRTUAL_ADDRESS GpuAddress = 0;
        uint8_t* CpuPtr = nullptr;
    };

    CBAllocation AllocateFrameCB(size_t size);
    void BindMaterial(Material* material);
    // Returns a mutable reference to Graphics-owned directional-light settings.
    DirectionalLight& GetDirectionalLight() { return directionalLight; }
    // Returns a read-only view of Graphics-owned directional-light settings.
    const DirectionalLight& GetDirectionalLight() const { return directionalLight; }
    // Returns a mutable reference to the normal-map green-channel flip setting.
    bool& GetFlipNormalGreenChannel() { return flipNormalGreenChannel; }
    // Returns the current normal-map green-channel flip setting by value.
    bool GetFlipNormalGreenChannel() const { return flipNormalGreenChannel; }

    void ToggleVSync(bool enable);
    static bool lockResolutionWhenMaximized;
    std::future<void> LoadTextureAsync(std::string filePath);
    void CheckMSAAQuality();
    void InitializeMSAA();
    void CheckDeviceHealth();
    void AdjustResolutionBasedOnFPS(float currentFPS);
    void LogFPS();
    void UploadImGuiFontTexture();
    static bool vsyncEnabled;
    static bool allowTearing;
    static bool imguiInitialized;
    static bool imguiPlatformInitialized;

    static Graphics& GetInstance();

    static constexpr unsigned int kGraphicsAbiSignature = 0x47525831; // 'GRX1'

    D3D12_CPU_DESCRIPTOR_HANDLE imguiFontCPU = {};
    D3D12_GPU_DESCRIPTOR_HANDLE imguiFontGPU = {};

    D3D12_RESOURCE_STATES currentStates[3] = {
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COMMON
    };

    UINT backBufferCount = 0;

    struct FrameContext
    {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        UINT64 fenceValue = 0;
    };

    static constexpr UINT kBackBufferCount = 3;

    std::array<FrameContext, kBackBufferCount> frames{};

    void OnResize(HWND hWnd, UINT width, UINT height);

    ID3D12Device* GetDevice() const;
    ID3D12Device* GetImGuiDevice() const;
    ID3D12DescriptorHeap* GetImGuiSrvHeap() const;

    // Returns the non-owning window handle associated with this renderer.
    HWND GetHWND() const { return hWnd; }

    bool show_console = true;
    bool show_inspector = true;

    UINT lastPresentedFrame = (UINT)-1;

    bool Initialize(HWND hWnd);
    void Shutdown();
    void ResetDevice();
    void SafeReleaseResource(Microsoft::WRL::ComPtr<ID3D12Resource>& resource, bool logNullRelease);

    template <typename T>
    void SafeReleaseComPtr(const char* name, Microsoft::WRL::ComPtr<T>& resource, bool logNullRelease)
    {
        if (resource) {
            uintptr_t address = reinterpret_cast<uintptr_t>(resource.Get());
            Logger::Log(LogLevel::Info, std::format("[DX12] [RELEASE] 🔄 [{}] Releasing COM Object at 0x{:X}", name, address));
            resource.Reset();
            Logger::Log(LogLevel::Info, std::format("[DX12] [OK] ✅ [{}] COM Object Released Successfully.", name));
        }
        else if (logNullRelease) {
            Logger::Log(LogLevel::Debug, std::format("[DX12] [INFO] ℹ️ [{}] SafeReleaseComPtr: NULL pointer of type '{}'.", name, typeid(T).name()));
        }
    }

    void HandleDeviceLost(HWND hWnd);
    void CheckDeviceStatus(HWND hWnd);

    void Render(HWND hWnd);
    void Present(HWND hWnd);
    void SignalFence();
    void WaitForFrame(UINT frameIndex);
    void BeginDockSpace();
    void BeginFrame(HWND hWnd);
    void EndFrame(HWND hWnd);

    void CheckFrameHealth();

    // Frame contract: forbid GPU resource creation during `Render()`.
    void AssertNotInRender(const char* reason);

    UINT64 lastSignaledFenceValue = 0;

    bool InitializeImGui(HWND hWnd);
    void CacheImGuiResources(ID3D12Device* inDevice, ID3D12DescriptorHeap* inHeap);
    void OnImGuiReady();
    void SetupImGuiFontsAndScaling(HWND hWnd);

    // Wrapper macro for call-site tracing.
    void ReloadImGuiFont(float fontSize);
    void ReloadImGuiFontImpl(float fontSize, const char* callerFile, int callerLine);

    void ProcessPendingFontReload();

    void PostImGuiInitFixes();
    bool SafeResetAllocator(ID3D12CommandAllocator* allocator, bool commandListIsOpen);

    void FlushGPU();
    void WaitForGPU(HWND hWnd);
    void ValidateCommandAllocator();
    void RecoverFromFenceError();
    void CheckFenceState();
    void RecoverFromAllocatorError(HWND hWnd);

    // Phase 1C: single helper for all fence waits
    void WaitForFenceValue(UINT64 value);

    void ListAvailableGPUs();
    // Returns the current non-owning direct command-queue pointer.
    ID3D12CommandQueue* GetCommandQueue() const { return commandQueue.Get(); }
    // Returns the legacy non-owning command-allocator pointer.
    ID3D12CommandAllocator* GetCommandAllocatorRaw() const { return commandAllocator.Get(); }

    static D3D12_CPU_DESCRIPTOR_HANDLE AllocateSRV();
    static DescriptorAllocation AllocateSRVPair();

    // Queues creation of the diagnostic text resources for the next safe frame boundary.
    void RequestDiagnosticTextInitialization();
    // Rebuilds one shared world-label batch before GPU preparation; UseGlobal is resolved by the shader from the current global quality each frame.
    void PrepareWorldLabels();
    // Enables or disables the fixed diagnostic text draw in the Scene View.
    void SetDiagnosticTextEnabled(bool enabled) { diagnosticTextEnabled = enabled; }
    // Reports whether the diagnostic text draw is enabled.
    bool IsDiagnosticTextEnabled() const { return diagnosticTextEnabled; }
    // Enables or disables the fixed camera-facing world-text diagnostic draw.
    void SetDiagnosticWorldTextEnabled(bool enabled) { diagnosticWorldTextEnabled = enabled; }
    // Reports whether the world-space diagnostic text draw is enabled.
    bool IsDiagnosticWorldTextEnabled() const { return diagnosticWorldTextEnabled; }
    // Reports whether the diagnostic text renderer has completed initialization.
    bool IsDiagnosticTextInitialized() const { return diagnosticText.IsInitialized(); }
    // Reports whether text-renderer initialization is pending or has failed.
    bool IsDiagnosticTextInitializationPending() const { return diagnosticTextInitializationRequested; }
    bool HasDiagnosticTextInitializationFailed() const { return diagnosticTextInitializationFailed; }
    // Returns a user-facing status that identifies automatic or manual initialization.
    const char* GetDiagnosticTextInitializationStatus() const
    {
        if (diagnosticText.IsInitializedFor(device.Get()))
            return diagnosticTextInitializedAutomatically ? "Initialized automatically" : "Initialized manually";
        if (diagnosticTextInitializationRequested)
            return diagnosticTextInitializationAutomatic ? "Automatic initialization pending" : "Manual initialization pending";
        return diagnosticTextInitializationFailed ? "Initialization failed - manual retry available" : "Not initialized";
    }
    // Returns the diagnostic text renderer's latest initialization error.
    const std::string& GetDiagnosticTextError() const { return diagnosticText.GetLastError(); }
    // Returns the diagnostic text font atlas for diagnostics-panel inspection.
    const FontAtlas& GetDiagnosticFontAtlas() const { return diagnosticText.GetFontAtlas(); }
    // Returns the diagnostic text pipeline for diagnostics-panel inspection.
    const TextPipeline& GetDiagnosticTextPipeline() const { return diagnosticText.GetPipeline(); }
    // Selects the diagnostic and persistent-label text sampling mode.
    void SetDiagnosticTextRenderMode(TextRenderMode mode) { diagnosticText.SetRenderMode(mode); }
    TextRenderMode GetDiagnosticTextRenderMode() const { return diagnosticText.GetPipeline().GetRenderMode(); }

    // Returns a mutable reference to the Graphics-owned ImGui SRV heap ComPtr.
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>& GetImguiHeap() { return imguiHeap; }
    // Returns a retained ComPtr copy of the current graphics command list.
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> GetCommandList() const { return commandList; }

    bool IsUploadReady() const;

    // Scene viewport render target (offscreen texture) exposed to UI.
    void EnsureSceneRenderTarget(UINT width, UINT height);
    void RequestSceneRenderTargetResize(UINT width, UINT height);
    void RequestSceneRenderTargetResize(UINT width, UINT height, ResizeSource source);
    void ProcessPendingSceneRenderTargetResize();
    void RenderSceneToTarget();
    void EnsureGameRenderTarget(UINT width, UINT height);
    void RequestGameRenderTargetResize(UINT width, UINT height);
    void RequestGameRenderTargetResize(UINT width, UINT height, ResizeSource source);
    void ProcessPendingGameRenderTargetResize();
    void RenderGameViewToTarget();
    // Updates editor input flags consumed by scene-camera navigation.
    void SetSceneViewportCameraInputState(bool hovered, bool focused, bool allowCameraInput)
    {
        sceneViewportHovered = hovered;
        sceneViewportFocused = focused;
        sceneViewportAllowCameraInput = allowCameraInput;
    }
    // Updates editor input flags consumed by Game View input handling.
    void SetGameViewportInputState(bool hovered, bool focused, bool allowInput)
    {
        gameViewportHovered = hovered;
        gameViewportFocused = focused;
        gameViewportAllowInput = allowInput;
    }
    // Returns the current scene viewport hover state.
    bool IsSceneViewportHovered() const { return sceneViewportHovered; }
    // Returns the current scene viewport focus state.
    bool IsSceneViewportFocused() const { return sceneViewportFocused; }
    // Returns whether scene-camera input is currently permitted.
    bool IsSceneViewportCameraInputAllowed() const { return sceneViewportAllowCameraInput; }
    // Returns the current Game View hover state.
    bool IsGameViewportHovered() const { return gameViewportHovered; }
    // Returns the current Game View focus state.
    bool IsGameViewportFocused() const { return gameViewportFocused; }
    // Returns whether Game View input is currently permitted.
    bool IsGameViewportInputAllowed() const { return gameViewportAllowInput; }
    // Returns the GPU texture identifier for the Scene View ImGui image.
    ImTextureID GetSceneImGuiTextureID() const { return sceneImGuiTextureID; }
    // Returns the current Scene View render-target dimensions in pixels.
    ImVec2 GetSceneRenderTargetSize() const { return ImVec2((float)sceneRTWidth, (float)sceneRTHeight); }
    // Returns the GPU texture identifier for the Game View ImGui image.
    ImTextureID GetGameImGuiTextureID() const { return gameImGuiTextureID; }
    // Returns the current Game View render-target dimensions in pixels.
    ImVec2 GetGameRenderTargetSize() const { return ImVec2((float)gameRTWidth, (float)gameRTHeight); }
    // Returns the GPU texture identifier for the BlackFlame effect image.
    ImTextureID GetBlackFlameEffectTextureID() const { return blackFlameImGuiTextureID; }

    // Editor access
    // Returns the mutable editor scene camera owned by Graphics.
    SceneCamera& GetSceneCamera() { return sceneCamera; }

    // View mode (editor setting)
    // Returns the current editor view mode.
    ViewMode GetViewMode() const { return g_EditorViewMode; }
    // Updates the editor view mode; no GPU resources are changed here.
    void SetViewMode(ViewMode mode) { g_EditorViewMode = mode; }

    // Diagnostics helpers (read-only)
    // Returns the active swap-chain back-buffer index.
    UINT GetBackBufferIndex() const { return currentBackBufferIndex; }
    // Returns the last applied swap-chain width in pixels.
    UINT GetSwapChainWidth() const { return (UINT)screenWidth; }
    // Returns the last applied swap-chain height in pixels.
    UINT GetSwapChainHeight() const { return (UINT)screenHeight; }

    // Returns the allocated Scene View width.
    UINT GetSceneRTWidth() const { return sceneRTWidth; }
    // Returns the allocated Scene View height.
    UINT GetSceneRTHeight() const { return sceneRTHeight; }
    // Reports whether a Scene View resize is queued for a safe frame boundary.
    bool IsSceneRTPendingResize() const { return pendingSceneRTResize; }
    // Returns the queued Scene View width, or zero when no request is queued.
    UINT GetPendingSceneRTWidth() const { return pendingSceneRTW; }
    // Returns the queued Scene View height, or zero when no request is queued.
    UINT GetPendingSceneRTHeight() const { return pendingSceneRTH; }

    // Deferred main swapchain resize (called from WM_SIZE). Applied at top of BeginFrame.
    void RequestResize(UINT width, UINT height);
    void RequestResize(UINT width, UINT height, ResizeSource source);

    // Scene picking helpers
    PickRay ComputeScenePickRay(ImVec2 mousePos, ImVec2 sceneMin, ImVec2 sceneSize) const;
    bool TryPickSceneGridY0(ImVec2 mousePos, ImVec2 sceneMin, ImVec2 sceneSize, DirectX::XMFLOAT3& outHitPos, PickRay* outRay) const;
    bool TryPickSceneGridZ0(ImVec2 mousePos, ImVec2 sceneMin, ImVec2 sceneSize, DirectX::XMFLOAT3& outHitPos, PickRay* outRay) const;

    // GPU timing (timestamps)
    static constexpr UINT TimestampCount = 2;

    // Reports whether timestamp queries and their readback buffer are ready.
    bool IsGpuTimingAvailable() const { return timestampQueryHeap && timestampReadbackBuffer && gpuTimestampFrequency != 0; }
    // Returns the most recently resolved GPU frame duration in milliseconds.
    double GetLastGpuFrameTimeMS() const { return lastGpuFrameTimeMS; }

#ifndef NDEBUG
    struct DeferredReleaseDebugStats
    {
        uint64_t enqueued = 0;
        uint64_t released = 0;
        size_t peakQueue = 0;

        UINT64 oldestFence = 0;
        int stuckFrames = 0;
    };

    DeferredReleaseDebugStats drStats;
    uint64_t frameCounter = 0;
#endif

    struct DeferredReleaseItem
    {
        UINT64 fenceValue = 0;
        Microsoft::WRL::ComPtr<IUnknown> object;
        const char* tag = nullptr;
    };

    template<typename T>
    // Moves a resource into fence-stamped deferred ownership and clears the
    // caller's ComPtr so it cannot be released before submitted GPU work ends.
    void EnqueueDeferredRelease(Microsoft::WRL::ComPtr<T>& obj)
    {
        if (!obj)
            return;

        DeferredReleaseItem item;
        // Tag with a fence value that is guaranteed to be signaled *after* all currently-recorded work
        // that might reference this object. Using `lastSignaledFenceValue` can retire too early.
        const UINT64 stampedFence = fenceValue + 1;
        item.fenceValue = stampedFence;
        item.object = obj;
        deferredReleases.push_back(std::move(item));

#ifndef NDEBUG
        drStats.enqueued++;
        drStats.peakQueue = (std::max)(drStats.peakQueue, deferredReleases.size());
        if (drStats.oldestFence == 0 || item.fenceValue < drStats.oldestFence)
            drStats.oldestFence = item.fenceValue;
#endif

        obj.Reset();
    }

    template<typename T>
    // Defers a resource release like EnqueueDeferredRelease and preserves a
    // diagnostic tag for lifetime debugging.
    void EnqueueDeferredReleaseTagged(Microsoft::WRL::ComPtr<T>& obj, const char* tag)
    {
        if (!obj)
            return;

        DeferredReleaseItem item;
        const UINT64 stampedFence = fenceValue + 1;
        item.fenceValue = stampedFence;
        item.object = obj;
        item.tag = tag;
        deferredReleases.push_back(std::move(item));

#ifndef NDEBUG
        drStats.enqueued++;
        drStats.peakQueue = (std::max)(drStats.peakQueue, deferredReleases.size());
        if (drStats.oldestFence == 0 || item.fenceValue < drStats.oldestFence)
            drStats.oldestFence = item.fenceValue;
#endif

        obj.Reset();
    }

    void ProcessDeferredReleases();

    // Returns read-only access to the Graphics-owned built-in cube mesh.
    const MeshData& GetCubeMesh() const { return m_cubeMesh; }
    // Returns read-only access to the Graphics-owned built-in sphere mesh.
    const MeshData& GetSphereMesh() const { return m_sphereMesh; }
    // Returns read-only access to the Graphics-owned built-in plane mesh.
    const MeshData& GetPlaneMesh() const { return m_planeMesh; }
    // Returns read-only access to the Graphics-owned built-in cylinder mesh.
    const MeshData& GetCylinderMesh() const { return m_cylinderMesh; }
    // Returns read-only access to the Graphics-owned built-in capsule mesh.
    const MeshData& GetCapsuleMesh() const { return m_capsuleMesh; }
    // Returns read-only access to the Graphics-owned built-in torus mesh.
    const MeshData& GetTorusMesh() const { return m_torusMesh; }
    // Returns read-only access to the Graphics-owned built-in cone mesh.
    const MeshData& GetConeMesh() const { return m_coneMesh; }

    // CP9-B: one-shot staged upload into a GPU-local DEFAULT buffer (uses uploadCommandList/uploadAllocator).
    void UploadBufferToDefault(ID3D12Resource* dstDefault, const void* srcData, size_t numBytes);

    // CP13: debug line overlay (frustum + bounds)
    void EnsureDebugLineResources();
    // Returns the non-owning debug-line pipeline-state pointer.
    ID3D12PipelineState* GetDebugLinePSO() const { return m_DebugLinePSO.Get(); }
    // Returns the non-owning debug-line vertex-buffer pointer.
    ID3D12Resource* GetDebugLineVB() const { return m_DebugLineVB.Get(); }
    // Returns the persistent CPU mapping for the debug-line vertex buffer.
    void* GetDebugLineVBMapped() const { return m_DebugLineVBMapped; }
    // Returns the maximum vertex count supported by the debug-line buffer.
    UINT GetDebugLineVBMaxVerts() const { return m_DebugLineVBMaxVerts; }

    // Scene: expose the root signature used by the Scene pass (b0 at root param 0)
    // NOTE: Some refactor configurations create the Scene pass root signature in `Scene.cpp`.
    // In that case, the Scene pass can publish it here via `SetExternalSceneRootSignature()`.
    // Returns the internally owned or externally published scene root signature.
    ID3D12RootSignature* GetSceneRootSignature() const { return sceneRootSignature ? sceneRootSignature.Get() : m_ExternalSceneRootSignature; }
    // Stores a non-owning scene root-signature pointer supplied by another owner.
    void SetExternalSceneRootSignature(ID3D12RootSignature* rs) { m_ExternalSceneRootSignature = rs; }

private:
    HRESULT CreateDX12Device();
    void ExecuteCommandLists(std::vector<ID3D12CommandList*>& commandLists);
    void CreateRenderTargetViews();
    void CreateCommandInterfaces();
    void CreateSwapChain(HWND hWnd, UINT width, UINT height);
    bool ResizeSwapChainBuffers(UINT bufferCount, UINT width, UINT height, DXGI_FORMAT format, UINT flags);
    void HandleResize(HWND hWnd);
    void ApplyPendingResize(HWND hWnd);

    // Graphics owns GPU geometry (Phase 4A)
    MeshData m_cubeMesh;
    MeshData m_sphereMesh;
    MeshData m_planeMesh;
    MeshData m_cylinderMesh;
    MeshData m_capsuleMesh;
    MeshData m_torusMesh;
    MeshData m_coneMesh;
    DirectionalLight directionalLight{};
    bool flipNormalGreenChannel = false;

    bool fontUploaded = false;
    HWND hWnd = nullptr;
    bool commandListOpen = false;
    bool frameStarted = false;
    UINT64 currentFenceValue = 0;
    bool ImGuiFrameStarted = false;

    static std::chrono::high_resolution_clock::time_point frameStart;
    static double deltaTime;
    static double totalTime;
    static int frameCount;

    int screenWidth = 1920;
    int screenHeight = 1080;

    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> swapChain;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> commandQueue;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> backBuffers[3];
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> commandAllocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> commandList;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipelineState;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> strongQueue;
    Microsoft::WRL::ComPtr<IDXGIFactory4> dxgiFactory;

    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> uploadAllocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> uploadCommandList;

    UINT currentBackBufferIndex = 0;
    UINT rtvDescriptorSize = 0;
    UINT64 fenceValue = 0;
    static HANDLE fenceEvent;

    static const int FrameRenderBufferCount = 3;
    FrameRenderBuffer FrameRenderBuffers[FrameRenderBufferCount];

    Microsoft::WRL::ComPtr<IDXGIAdapter1> selectedGPU;
    std::vector<std::wstring> gpuList;

    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> imguiHeap;

    static constexpr UINT numFramesInFlight = 2;
    void OnResize(UINT, UINT);

    // Deferred font reload (until after first Present and before command list recording).
    bool pendingFontReload = false;
    float pendingFontPixelSize = 0.0f;
    bool loggedDeferredFontBeforeFirstPresent = false;

    // Log once when a resize is requested before the first present (intentional defer).
    bool loggedDeferredResizeBeforeFirstPresent = false;

    ID3D12Device* imguiDevice = nullptr;
    ID3D12DescriptorHeap* imguiSrvHeap = nullptr;

    SceneCamera sceneCamera;
    bool sceneViewportHovered = false;
    bool sceneViewportFocused = false;
    bool sceneViewportAllowCameraInput = false;
    bool gameViewportHovered = false;
    bool gameViewportFocused = false;
    bool gameViewportAllowInput = false;

    UINT pendingWidth = 0;
    UINT pendingHeight = 0;
    bool pendingResize = false;
    ResizeSource pendingResizeSource = ResizeSource::Unknown;

    UINT pendingSceneRTW = 0;
    UINT pendingSceneRTH = 0;
    bool pendingSceneRTResize = false;
    ResizeSource pendingSceneRTResizeSource = ResizeSource::Unknown;

    UINT pendingGameRTW = 0;
    UINT pendingGameRTH = 0;
    bool pendingGameRTResize = false;
    ResizeSource pendingGameRTResizeSource = ResizeSource::Unknown;

    Microsoft::WRL::ComPtr<ID3D12Resource> sceneRenderTarget;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> sceneRtvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE sceneRtvHandle = {};

    Microsoft::WRL::ComPtr<ID3D12Resource> sceneDepth;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> sceneDsvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE sceneDsvHandle = {};
    D3D12_RESOURCE_STATES sceneDepthState = D3D12_RESOURCE_STATE_COMMON;

    D3D12_CPU_DESCRIPTOR_HANDLE sceneSrvCpu = {};
    D3D12_GPU_DESCRIPTOR_HANDLE sceneSrvGpu = {};
    ImTextureID sceneImGuiTextureID = (ImTextureID)0;

    UINT sceneRTWidth = 0;
    UINT sceneRTHeight = 0;
    D3D12_RESOURCE_STATES sceneRTState = D3D12_RESOURCE_STATE_COMMON;

    Microsoft::WRL::ComPtr<ID3D12Resource> gameRenderTarget;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> gameRtvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE gameRtvHandle = {};
    Microsoft::WRL::ComPtr<ID3D12Resource> gameDepth;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> gameDsvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE gameDsvHandle = {};
    D3D12_CPU_DESCRIPTOR_HANDLE gameSrvCpu = {};
    D3D12_GPU_DESCRIPTOR_HANDLE gameSrvGpu = {};
    ImTextureID gameImGuiTextureID = (ImTextureID)0;
    UINT gameRTWidth = 0;
    UINT gameRTHeight = 0;
    D3D12_RESOURCE_STATES gameRTState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES gameDepthState = D3D12_RESOURCE_STATE_COMMON;
    Camera gameCamera;

    struct SceneVertex
    {
        float pos[3];
        float color[4];
    };

    struct alignas(256) SceneCBData
    {
        float viewProj[16];
        float cameraPos[3];
        float gridFadeDist;
    };

    void EnsureScenePipeline();
    void EnsureSceneGeometry();
    // Detects labels eligible for world rendering so initialization can be queued before rendering.
    bool HasRenderableWorldLabels() const;
    // Refreshes cached label anchors and hierarchy visibility after gameplay updates, without allocating during the render pass.
    void RefreshWorldLabelTransforms();

    Microsoft::WRL::ComPtr<ID3D12RootSignature> sceneRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> sceneTrianglePSO;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> sceneGridPSO;

    Microsoft::WRL::ComPtr<ID3D12Resource> sceneTriangleVB;
    D3D12_VERTEX_BUFFER_VIEW sceneTriangleVBV = {};

    Microsoft::WRL::ComPtr<ID3D12Resource> sceneGridVB;
    D3D12_VERTEX_BUFFER_VIEW sceneGridVBV = {};
    UINT sceneGridVertexCount = 0;

    Microsoft::WRL::ComPtr<ID3D12Resource> sceneCB;
    SceneCBData sceneCBData = {};
    void* sceneCBPtr = nullptr;

    Microsoft::WRL::ComPtr<ID3D12Resource> sceneAxesVB;
    D3D12_VERTEX_BUFFER_VIEW sceneAxesVBV = {};
    UINT sceneAxesVertexCount = 0;

    TextRenderer diagnosticText;
    bool diagnosticTextInitializationRequested = false;
    bool diagnosticTextInitializationAutomatic = false;
    bool diagnosticTextInitializedAutomatically = false;
    bool diagnosticTextInitializationFailed = false;
    bool diagnosticTextEnabled = false;
    bool diagnosticWorldTextEnabled = false;

    struct alignas(256) BlackFlameFxCBData
    {
        float time = 0.0f;
        float state = 0.0f;
        float pulse = 0.0f;
        float visualProfile = 0.0f;
        float resolution[2] = { 512.0f, 512.0f };
        float execPulse = 0.0f;
        float denyPulse = 0.0f;
        float adminPulse = 0.0f;
        float colorBias[3] = { 1.0f, 1.0f, 1.0f };
        float lightInfluence = 0.0f;
        float focusPulse = 0.0f;
        float glitchIntensity = 0.0f;
        float stability = 1.0f;
        float padding1[48]{};
    };

    void EnsureBlackFlamePanelEffect();
    void RenderBlackFlamePanelEffect();

    Microsoft::WRL::ComPtr<ID3D12Resource> blackFlameRenderTarget;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> blackFlameRtvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE blackFlameRtvHandle = {};
    D3D12_CPU_DESCRIPTOR_HANDLE blackFlameSrvCpu = {};
    D3D12_GPU_DESCRIPTOR_HANDLE blackFlameSrvGpu = {};
    ImTextureID blackFlameImGuiTextureID = (ImTextureID)0;
    D3D12_RESOURCE_STATES blackFlameRTState = D3D12_RESOURCE_STATE_COMMON;
    UINT blackFlameRTWidth = 512;
    UINT blackFlameRTHeight = 512;
    Texture* blackFlameCardTexture = nullptr;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> blackFlameRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> blackFlamePSO;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> blackFlameHaloPSO;

    std::vector<DeferredReleaseItem> deferredReleases;

    // Unwind helper: if a frame is in a bad state, never return leaving the command list open.
    void AbortFrame(const char* why);

    // Main swapchain has successfully presented at least once.
    bool hasPresentedOnce = false;

    void Dx12HealthCheck();

    enum class FramePhase : uint8_t { None, Begun, Rendered, Ended, Presented };
    FramePhase healthPhase = FramePhase::None;

    uint64_t healthFrameCounter = 0;
    uint64_t lastHealthFrameIndex = 0;
    bool hadLastHealthFrameIndex = false;

    uint64_t lastHealthFenceValue = 0;
    bool hadLastHealthFenceValue = false;

    uint64_t lastHealthCompletedFence = 0;
    bool hadLastHealthCompletedFence = false;

    size_t dx12InfoQueueLastIndex = 0;

    std::chrono::steady_clock::time_point healthThrottleLast{};

    bool logged_FrameIndexRegressed = false;
    bool logged_FenceValueRegressed = false;
    bool logged_CompletedFenceRegressed = false;

    bool logged_FrameOrder_RenderBeforeBegin = false;
    bool logged_CommandListOpenMismatch = false;

    bool logged_Dx12_DeviceRemoved = false;
    bool logged_Dx12_SwapchainBackBufferIndexOOR = false;
    bool logged_Dx12_RtvHeapNull = false;
    bool logged_Dx12_BackBufferNull = false;

    bool m_FrameActive = false;
    bool m_InsideRender = false;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_FrameCB;
    uint8_t* m_FrameCBMapped = nullptr;
    size_t m_FrameCBSize = 0;
    size_t m_FrameCBOffset = 0;

    struct InstanceUploadFrame
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> Staging;
        size_t StagingSizeBytes = 0;
        UINT64 FenceValue = 0;
    };

    static constexpr UINT kUploadRingSize = kBackBufferCount; // match swapchain buffer count
    InstanceUploadFrame m_InstanceUploadRing[kUploadRingSize] = {};

    // CP13 debug line overlay resources (created lazily)
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_DebugLinePSO;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_DebugLineVB;
    void* m_DebugLineVBMapped = nullptr;
    UINT m_DebugLineVBMaxVerts = 0;

    ID3D12RootSignature* m_ExternalSceneRootSignature = nullptr;

    // GPU timing
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> timestampQueryHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> timestampReadbackBuffer;
    UINT64 gpuTimestampFrequency = 0;
    double lastGpuFrameTimeMS = 0.0;
    bool gpuTimingQueryIssued = false;
    bool gpuTimingDataReady = false;
};

// Call-site tracing helper. Use everywhere instead of direct `ReloadImGuiFont()`.
#ifndef RELOAD_IMGUI_FONT
#define RELOAD_IMGUI_FONT(sizePx) Graphics::GetInstance().ReloadImGuiFontImpl((sizePx), __FILE__, __LINE__)
#endif
