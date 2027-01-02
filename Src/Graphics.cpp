// Graphics.cpp - DirectX 12 Graphics Engine Implementation
#define NOMINMAX

// Add this near the top of Graphics.cpp, after includes but before any usage
#ifndef IMGUI_NUM_FRAMES_IN_FLIGHT
#define IMGUI_NUM_FRAMES_IN_FLIGHT 3
#endif

// System Headers
#include <windows.h>
#include <dxgi1_6.h>
#include <d3d12.h>
#include <dxgidebug.h>
#include <ShellScalingAPI.h>
#include <string>
#include <codecvt>
#include <locale>
#include <unordered_set>
#include <unordered_map>
#include <future>
#include <thread>
#include <algorithm>
#include <format>
#include <queue>
#include <vector>
#include <cstring>
#if __has_include(<pix3.h>)
#include <pix3.h>
#define GFX_HAS_PIX 1
#else
#define GFX_HAS_PIX 0
#endif

#if !GFX_HAS_PIX
// Keeps render-event instrumentation calls valid when the optional PIX header
// is unavailable; these fallback functions intentionally have no side effects.
static inline void PIXBeginEvent(ID3D12GraphicsCommandList*, UINT64, const char*) {}
static inline void PIXEndEvent(ID3D12GraphicsCommandList*) {}
#endif
#pragma comment(lib, "Shcore.lib")
#include <d3d12sdklayers.h> // Required for DRED interfaces

// ImGui Headers
#include "imgui.h"
#include "imgui_impl_win32_custom.h"   // ✅ Replaces default Win32 backend
#include "imgui_impl_dx12_custom.h"
#include "ImGuiUtils.h"
#include "imgui_internal.h"
#include "GpuMarkers.h"

// Engine Headers
#include "Graphics.h"
#include "MaterialManager.h"
#include "Mesh.h"
#include "logger.h"
#include "UI.h"
#include "ImGuiPlatformIO_Extended.h" // <- Add this below imgui_impl_win32.h and imgui_impl_dx12.h
#include <Engine.h>
#include <SplashScreen.h>
#include "ShaderUtils.h"
#include <DirectXMath.h>

#include "CameraSystem.h"

// ✅ Define and Initialize Static Variables (Fixes "unresolved external" error)
std::chrono::high_resolution_clock::time_point Graphics::frameStart = std::chrono::high_resolution_clock::now();
double Graphics::deltaTime = 0.0;
double Graphics::totalTime = 0.0;
int Graphics::frameCount = 0;
bool Graphics::vsyncEnabled = true;
HANDLE Graphics::fenceEvent = nullptr;
bool Graphics::allowTearing = true;
bool Graphics::imguiInitialized = false; // ✅ Track ImGui Initialization State // ✅ Track ImGui DX12 backend state
bool Graphics::imguiPlatformInitialized = false; // ✅ Track ImGui Win32 backend state
bool Graphics::lockResolutionWhenMaximized = true; // default true

static bool ImGuiFrameStarted = false; // ✅ Track ImGui frame lifecycle
// Add this at file scope near other static variables (top of Graphics.cpp)
static bool imguiReadyPublished = false;
static bool g_ImGuiRenderedThisFrame = false;

// One-shot font upload gate: initialized true, cleared after successful upload.
static bool g_ImGuiFontsNeedUpload = true;

#ifndef NDEBUG
// Runtime isolation toggles (debug builds only)
bool g_r_skipScene = false;
bool g_r_skipImGui = false;
bool g_r_skipSplashUpload = false;
bool g_r_skipDebugLines = false;
bool g_r_nearlyEmptyFrame = false;
bool g_r_postExecuteFenceWait = false;
#endif

// ENGINE RULE:
// Present() must be called exactly once per frame, and only by Engine.
static bool g_PresentedThisFrame = false;

// Tracks which view mode the scene grid VB was built for (so we can rebuild on mode swap)
static ViewMode g_LastSceneGridBuiltViewMode = ViewMode::Mode3D;

// Static variable to track the next available SRV descriptor
static UINT g_SRVDescriptorIndex = 1; // slot 0 reserved for ImGui font

// Reserve stable SRV slots for engine-owned ImGui textures to avoid descriptor leaks/overflow during resize spam.
static constexpr UINT kSceneSrvDescriptorIndex = 1;
static constexpr UINT kBlackFlameSrvDescriptorIndex = 2;
static constexpr UINT kGameSrvDescriptorIndex = 3;
static constexpr UINT kFirstDynamicSrvDescriptorIndex = kGameSrvDescriptorIndex + 1;
static constexpr const char* kBlackFlameCardTexturePath = "Assets/Icons/The_Fletch_Zone_Icon.png";

static void RequestScreenshot();
static void ExportRaytraceScene();

// SRV allocator callbacks (custom ImGui DX12 backend signatures)
static void ImGui_SrvDescriptorAlloc(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* out_cpu_handle, D3D12_GPU_DESCRIPTOR_HANDLE* out_gpu_handle);
static void ImGui_SrvDescriptorFree(ImGui_ImplDX12_InitInfo* /*info*/, D3D12_CPU_DESCRIPTOR_HANDLE /*cpu_handle*/, D3D12_GPU_DESCRIPTOR_HANDLE /*gpu_handle*/);

// After includes, at file scope
ID3D12DescriptorHeap* g_SRVHeap = nullptr; // global definition

// Scene diagnostics (throttled)
static std::chrono::steady_clock::time_point g_SceneDiag_Last = std::chrono::steady_clock::now();
static uint64_t g_SceneDiag_Frame = 0;

// Returns true if enough time has passed since the last log, and updates the timestamp. Default interval is 1 second.
// Returns whether the scene diagnostic interval elapsed and advances its timer.
static bool SceneDiag_ShouldLog(std::chrono::milliseconds interval = std::chrono::milliseconds(1000))
{
    const auto now = std::chrono::steady_clock::now();
    if (now - g_SceneDiag_Last >= interval)
    {
        g_SceneDiag_Last = now;
        return true;
    }

    return false;
}

// Forwards a graphics diagnostic event to the optional engine-level state
// owner. No event is delivered when the engine singleton is unavailable.
static void NotifyBlackFlameEngineEvent(EngineEventType evt)
{
    extern Engine* g_engineInstance;
    if (g_engineInstance)
        g_engineInstance->GetEditorState().blackFlameAI.OnEngineEvent(evt);
}

// Debug utility to convert D3D12_RESOURCE_STATES to a human-readable string (for diagnostics/logging)
// Converts common D3D12 resource states to labels used by diagnostics.
static const char* D3D12StateToString(D3D12_RESOURCE_STATES s)
{
    switch (s)
    {
    case D3D12_RESOURCE_STATE_COMMON: return "COMMON/PRESENT"; // 0 == COMMON and 0 == PRESENT
    case D3D12_RESOURCE_STATE_RENDER_TARGET: return "RENDER_TARGET";
    case D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE: return "PIXEL_SHADER_RESOURCE";
    case D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE: return "NON_PIXEL_SHADER_RESOURCE";
    case D3D12_RESOURCE_STATE_COPY_DEST: return "COPY_DEST";
    case D3D12_RESOURCE_STATE_COPY_SOURCE: return "COPY_SOURCE";
    default: return "(other)";
    }
}

// Creates or recreates the Game View color target, depth buffer, RTV/DSV
// descriptors, and stable SRV used by the editor preview.
// Width and height are clamped to at least one pixel. Existing resources are
// deferred for fence-safe release because previously recorded GPU work may
// still reference them. The new resources begin in shader-resource state.
void Graphics::EnsureGameRenderTarget(UINT width, UINT height)
{
    if (!device)
        return;

    width = (std::max)(1u, width);
    height = (std::max)(1u, height);

    if (gameRenderTarget && gameRtvHeap && gameSrvCpu.ptr != 0 && gameSrvGpu.ptr != 0 &&
        gameRTWidth == width && gameRTHeight == height)
        return;

    EnqueueDeferredRelease(gameRenderTarget);
    EnqueueDeferredRelease(gameDepth);
    gameRtvHeap.Reset();
    gameDsvHeap.Reset();

    gameRTWidth = width;
    gameRTHeight = height;

    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        static const float kGameClearColor[4] = { 0.05f, 0.07f, 0.12f, 1.0f };
        D3D12_CLEAR_VALUE clear{};
        clear.Format = desc.Format;
        clear.Color[0] = kGameClearColor[0];
        clear.Color[1] = kGameClearColor[1];
        clear.Color[2] = kGameClearColor[2];
        clear.Color[3] = kGameClearColor[3];

        CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_DEFAULT);
        const HRESULT hr = device->CreateCommittedResource(
            &heapProps,
            D3D12_HEAP_FLAG_NONE,
            &desc,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            &clear,
            IID_PPV_ARGS(&gameRenderTarget));

        if (FAILED(hr) || !gameRenderTarget)
        {
            Logger::Log(LogLevel::Error, std::format("❌ EnsureGameRenderTarget: failed to create game RT HR=0x{:08X}", (UINT)hr));
            gameRTWidth = gameRTHeight = 0;
            return;
        }

        gameRTState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }

    {
        D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
        rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvDesc.NumDescriptors = 1;
        rtvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

        const HRESULT hr = device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&gameRtvHeap));
        if (FAILED(hr) || !gameRtvHeap)
        {
            Logger::Log(LogLevel::Error, std::format("❌ EnsureGameRenderTarget: failed to create game RTV heap HR=0x{:08X}", (UINT)hr));
            gameRTWidth = gameRTHeight = 0;
            gameRenderTarget.Reset();
            return;
        }

        gameRtvHandle = gameRtvHeap->GetCPUDescriptorHandleForHeapStart();
        device->CreateRenderTargetView(gameRenderTarget.Get(), nullptr, gameRtvHandle);
    }

    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_D32_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE clear{};
        clear.Format = DXGI_FORMAT_D32_FLOAT;
        clear.DepthStencil.Depth = 1.0f;
        clear.DepthStencil.Stencil = 0;

        CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_DEFAULT);
        const HRESULT hr = device->CreateCommittedResource(
            &heapProps,
            D3D12_HEAP_FLAG_NONE,
            &desc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE,
            &clear,
            IID_PPV_ARGS(&gameDepth));

        if (FAILED(hr) || !gameDepth)
        {
            Logger::Log(LogLevel::Error, std::format("❌ EnsureGameRenderTarget: failed to create game depth HR=0x{:08X}", (UINT)hr));
            gameDsvHeap.Reset();
            gameDsvHandle = {};
            gameDepthState = D3D12_RESOURCE_STATE_COMMON;
        }
        else
        {
            gameDepthState = D3D12_RESOURCE_STATE_DEPTH_WRITE;

            D3D12_DESCRIPTOR_HEAP_DESC dsvDesc{};
            dsvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
            dsvDesc.NumDescriptors = 1;
            dsvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

            const HRESULT hrH = device->CreateDescriptorHeap(&dsvDesc, IID_PPV_ARGS(&gameDsvHeap));
            if (FAILED(hrH) || !gameDsvHeap)
            {
                Logger::Log(LogLevel::Error, std::format("❌ EnsureGameRenderTarget: failed to create game DSV heap HR=0x{:08X}", (UINT)hrH));
                EnqueueDeferredRelease(gameDepth);
                gameDsvHandle = {};
                gameDepthState = D3D12_RESOURCE_STATE_COMMON;
            }
            else
            {
                gameDsvHandle = gameDsvHeap->GetCPUDescriptorHandleForHeapStart();
                D3D12_DEPTH_STENCIL_VIEW_DESC view{};
                view.Format = DXGI_FORMAT_D32_FLOAT;
                view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                view.Flags = D3D12_DSV_FLAG_NONE;
                device->CreateDepthStencilView(gameDepth.Get(), &view, gameDsvHandle);
            }
        }
    }

    {
        gameSrvCpu = {};
        gameSrvGpu = {};
        gameImGuiTextureID = (ImTextureID)0;

        if (imguiHeap)
        {
            const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = imguiHeap->GetCPUDescriptorHandleForHeapStart();
            const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = imguiHeap->GetGPUDescriptorHandleForHeapStart();
            gameSrvCpu.ptr = cpuStart.ptr + (SIZE_T)kGameSrvDescriptorIndex * (SIZE_T)inc;
            gameSrvGpu.ptr = gpuStart.ptr + (UINT64)kGameSrvDescriptorIndex * (UINT64)inc;
            gameImGuiTextureID = (ImTextureID)gameSrvGpu.ptr;
            if (g_SRVDescriptorIndex <= kGameSrvDescriptorIndex)
                g_SRVDescriptorIndex = kFirstDynamicSrvDescriptorIndex;

            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(gameRenderTarget.Get(), &srvDesc, gameSrvCpu);
        }
    }
}

// Queues a Game View resize for processing outside command recording.
// Dimensions are clamped and the source is retained for resize diagnostics.
void Graphics::RequestGameRenderTargetResize(UINT width, UINT height)
{
    RequestGameRenderTargetResize(width, height, ResizeSource::Unknown);
}

// Records a deferred Game View resize request without allocating GPU resources.
// Applying the request later ensures descriptor and resource replacement occurs
// at a safe frame boundary.
void Graphics::RequestGameRenderTargetResize(UINT width, UINT height, ResizeSource source)
{
    width = (std::max)(1u, width);
    height = (std::max)(1u, height);

    if (gameRTWidth == width && gameRTHeight == height && !pendingGameRTResize)
        return;

    pendingGameRTW = width;
    pendingGameRTH = height;
    pendingGameRTResize = true;
    pendingGameRTResizeSource = source;
}

// Applies the pending Game View resize and clears the request state.
// Resource creation is performed by EnsureGameRenderTarget before the next
// render pass records commands that use the target.
void Graphics::ProcessPendingGameRenderTargetResize()
{
    if (!pendingGameRTResize)
        return;

    EnsureGameRenderTarget(pendingGameRTW, pendingGameRTH);
    pendingGameRTResize = false;
    pendingGameRTW = 0;
    pendingGameRTH = 0;
    pendingGameRTResizeSource = ResizeSource::Unknown;
}

// Debug utilities for D3D12 InfoQueue (debug builds only)
#ifndef NDEBUG
// Clears stored D3D12 InfoQueue messages before a new diagnostic interval.
static void DX12_ClearInfoQueue(ID3D12Device* device)
{
    if (!device)
        return;

    Microsoft::WRL::ComPtr<ID3D12InfoQueue> q;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&q))) && q)
        q->ClearStoredMessages();
}

// Dumps messages from the D3D12 InfoQueue to the logger, with an optional reason tag for context. Limits to maxMessages for brevity.
// Copies recent D3D12 debug-layer messages to the logger, bounded by
// maxMessages, and reports barrier-related diagnostics to the engine event bus.
static void DX12_DumpInfoQueue(ID3D12Device* device, const char* reasonTag, uint64_t maxMessages = 50)
{
    if (!device)
        return;

    Microsoft::WRL::ComPtr<ID3D12InfoQueue> q;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&q))) || !q)
        return;

    const uint64_t count = q->GetNumStoredMessagesAllowedByRetrievalFilter();
    if (count == 0)
        return;

    const uint64_t start = (count > maxMessages) ? (count - maxMessages) : 0;
    Logger::Log(LogLevel::Error, std::format("[InfoQueue] Dumping {} message(s) ({} total) | {}",
        (unsigned long long)(count - start), (unsigned long long)count, (reasonTag ? reasonTag : "(no tag)")), "[DX12]");

    bool sawBarrierMismatch = false;

    for (uint64_t i = start; i < count; ++i)
    {
        SIZE_T len = 0;
        if (FAILED(q->GetMessage(i, nullptr, &len)) || len == 0)
            continue;

        std::vector<uint8_t> bytes(len);
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
        if (FAILED(q->GetMessage(i, msg, &len)) || !msg)
            continue;

        const char* sev = "INFO";
        switch (msg->Severity)
        {
        case D3D12_MESSAGE_SEVERITY_CORRUPTION: sev = "CORRUPTION"; break;
        case D3D12_MESSAGE_SEVERITY_ERROR:      sev = "ERROR"; break;
        case D3D12_MESSAGE_SEVERITY_WARNING:    sev = "WARN"; break;
        case D3D12_MESSAGE_SEVERITY_INFO:       sev = "INFO"; break;
        case D3D12_MESSAGE_SEVERITY_MESSAGE:    sev = "MSG"; break;
        default: break;
        }

        const char* desc = msg->pDescription ? msg->pDescription : "(no description)";
        if ((msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR || msg->Severity == D3D12_MESSAGE_SEVERITY_WARNING) &&
            (strstr(desc, "RESOURCE_BARRIER") || strstr(desc, "resource barrier") || strstr(desc, "RESOURCE STATE") || strstr(desc, "resource state")))
        {
            sawBarrierMismatch = true;
        }

        Logger::Log(LogLevel::Error, std::format("[InfoQueue] #{} {} id={} : {}",
            (unsigned long long)i, sev, (unsigned)msg->ID, desc), "[DX12]");
    }

    if (sawBarrierMismatch)
        NotifyBlackFlameEngineEvent(EngineEventType::ResourceBarrierMismatch);
}
#endif

// Converts a wide string (std::wstring) to a UTF-8 encoded std::string
// Converts a Windows wide string to UTF-8 for diagnostic logging.
// Returns an empty string for empty input; no GPU or engine state is changed.
static std::string WStringToUTF8(const std::wstring& wstr)
{
    if (wstr.empty()) return {};
    int size = WideCharToMultiByte(CP_UTF8, 0, wstr.data(), -1, nullptr, 0, nullptr, nullptr);
    std::string str(size, 0);
    WideCharToMultiByte(CP_UTF8, 0, wstr.data(), -1, str.data(), size, nullptr, nullptr);
    str.pop_back(); // remove null terminator
    return str;
}

// Resolves the first existing font file path from a list of candidates
namespace
{
    // Returns the first regular file found in the candidate list, or an empty
    // string when no candidate exists. This only performs filesystem queries.
    static std::string ResolveFontPath(std::initializer_list<const char*> candidates)
    {
        for (const char* candidate : candidates)
        {
            if (!candidate || !*candidate)
                continue;

            const DWORD attrs = GetFileAttributesA(candidate);
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
                return candidate;
        }

        return {};
    }

	// Builds the ImGui font atlas with specified sizes and fallback options. Returns true if successful.
    // Rebuilds the ImGui CPU font atlas from the available UI, bold, mono, and
    // icon fonts. The ImGui backend owns the eventual GPU upload; this helper
    // only updates the current ImGui context and returns its build result.
    static bool BuildEditorFontAtlas(float sizePx)
    {
        if (!ImGui::GetCurrentContext())
            return false;

        ImGuiIO& io = ImGui::GetIO();
        if (!io.Fonts)
            return false;

        io.Fonts->Clear();

        const float uiSize = (std::max)(14.0f, sizePx);
        const float monoSize = (std::max)(13.0f, uiSize - 2.0f);

        const std::string uiPath = ResolveFontPath({
            "Fonts/Roboto-Regular.ttf",
            "Assets/Fonts/Roboto-Regular.ttf",
            "Assets/Fonts/Roboto-Medium.ttf",
            "Dependencies/imgui-docking/misc/fonts/Roboto-Medium.ttf"
        });

        const std::string boldPath = ResolveFontPath({
            "Fonts/Roboto-Bold.ttf",
            "Assets/Fonts/Roboto-Bold.ttf",
            "Assets/Fonts/Roboto-Medium.ttf",
            "Dependencies/imgui-docking/misc/fonts/Roboto-Medium.ttf"
        });

        const std::string monoPath = ResolveFontPath({
            "Fonts/JetBrainsMono-Regular.ttf",
            "Assets/Fonts/JetBrainsMono-Regular.ttf",
            "Fonts/JetBrainsMono.ttf",
            "Assets/Fonts/DroidSans.ttf",
            "Dependencies/imgui-docking/misc/fonts/DroidSans.ttf"
        });

        const std::string iconPath = ResolveFontPath({
            "Fonts/fa-solid-900.ttf",
            "Assets/Fonts/fa-solid-900.ttf"
        });

        g_UIFont = !uiPath.empty() ? io.Fonts->AddFontFromFileTTF(uiPath.c_str(), uiSize) : nullptr;
        g_UIFontBold = !boldPath.empty() ? io.Fonts->AddFontFromFileTTF(boldPath.c_str(), uiSize) : nullptr;
        g_MonoFont = !monoPath.empty() ? io.Fonts->AddFontFromFileTTF(monoPath.c_str(), monoSize) : nullptr;

        if (!g_UIFont)
            g_UIFont = io.Fonts->AddFontDefault();
        if (!g_UIFontBold)
            g_UIFontBold = g_UIFont;
        if (!g_MonoFont)
            g_MonoFont = g_UIFont;

        if (!iconPath.empty())
        {
            static const ImWchar iconRanges[] = { 0xf000, 0xf8ff, 0 };

            ImFontConfig iconCfg{};
            iconCfg.MergeMode = true;
            iconCfg.PixelSnapH = true;
            iconCfg.GlyphMinAdvanceX = uiSize;
            iconCfg.DstFont = g_UIFont;
            io.Fonts->AddFontFromFileTTF(iconPath.c_str(), uiSize, &iconCfg, iconRanges);

            if (g_UIFontBold && g_UIFontBold != g_UIFont)
            {
                ImFontConfig boldIconCfg = iconCfg;
                boldIconCfg.DstFont = g_UIFontBold;
                io.Fonts->AddFontFromFileTTF(iconPath.c_str(), uiSize, &boldIconCfg, iconRanges);
            }
        }

        io.FontDefault = g_UIFont;
        const bool built = io.Fonts->Build();

        Logger::Log(built ? LogLevel::Info : LogLevel::Error, std::format(
            "[UI] Font atlas {} | ui='{}' bold='{}' mono='{}' icons='{}' size={:.1f}/{:.1f}",
            built ? "built" : "failed",
            uiPath.empty() ? "<default>" : uiPath,
            boldPath.empty() ? "<default>" : boldPath,
            monoPath.empty() ? "<default>" : monoPath,
            iconPath.empty() ? "<none>" : iconPath,
            uiSize,
            monoSize),
            "UI");

        return built;
    }
}

// ✅ Validate command queue globally when needed
// Verifies that the primary graphics queue exists before queue-dependent work.
// Throws when initialization has not produced a valid queue.
void Graphics::EnsureValidCommandQueue() {
    if (!commandQueue) {
        Logger::Log(LogLevel::Error, "❌ ERROR: commandQueue is NULL!", "[DX12]");
        throw std::runtime_error("CommandQueue is NULL.");
    }
}

// Enforces the frame contract that GPU resource creation occurs outside Render.
// In debug builds, a violation breaks into the debugger; release builds ignore
// the reason and continue without changing runtime behavior.
void Graphics::AssertNotInRender(const char* reason)
{
#ifdef _DEBUG
    if (m_InsideRender)
    {
        OutputDebugStringA("❌ GPU resource creation attempted during Render(): ");
        OutputDebugStringA(reason ? reason : "(unknown)");
        OutputDebugStringA("\n");
        __debugbreak();
    }
#else
    (void)reason;
#endif
}
//===============================================
// Constructor & Destructor Functions
// --------------------------------
// Initializes frame timing and other members
// Ensures proper cleanup on destruction
//===============================================

// Initializes CPU-side graphics state and the default game camera. DX12 device,
// queue, swap-chain, and GPU resources are created later by Initialize().
Graphics::Graphics() : commandListOpen(false) {
    frameStart = std::chrono::high_resolution_clock::now();
    gameCamera.SetLookAt(DirectX::XMFLOAT3(0.0f, 5.0f, -10.0f), DirectX::XMFLOAT3(0.0f, 0.5f, 0.0f), DirectX::XMFLOAT3(0.0f, 1.0f, 0.0f));
    gameCamera.SetPerspective(DirectX::XMConvertToRadians(60.0f), 1.0f, 0.1f, 100.0f);
}

// Shuts down graphics resources through the normal fence-aware Shutdown path.
Graphics::~Graphics() {
    Shutdown();
}

//===============================================
// Toggle VSync Function
// ==============================================
// Enables or disables VSync at runtime
// Call this function to change VSync settings
// Example: Graphics::GetInstance().ToggleVSync(true); // Enable VSync
// Example: Graphics::GetInstance().ToggleVSync(false); // Disable VSync
//===============================================

void Graphics::ToggleVSync(bool enable) {
    Graphics::vsyncEnabled = enable;
    Logger::Log(LogLevel::Info, "✅ VSync " + std::string(enable ? "Enabled" : "Disabled"), "[Core]");

    // Optional: recreate swap chain to ensure tearing settings apply properly
    // CreateSwapChain(hWnd, screenWidth, screenHeight);
}

//===============================================
// Asynchronous Texture Loading Function
// ===============================================
// Loads textures in a separate thread to avoid blocking the main thread
// Usage: auto future = Graphics::GetInstance().LoadTextureAsync("path/to/texture.png");
// The future can be used to check when loading is complete
//===============================================

// Starts the existing asynchronous texture-loading placeholder for filePath.
// The returned future represents completion of its logging/sleep work; it does
// not itself create a DX12 resource or transfer ownership of a texture.
std::future<void> Graphics::LoadTextureAsync(std::string filePath) {
    return std::async(std::launch::async, [filePath]() {
        Logger::Log(LogLevel::Info, "🔄 Loading Texture: " + std::string(filePath.begin(), filePath.end()), "[Core]");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        Logger::Log(LogLevel::Info, "✅ Texture Loaded: " + std::string(filePath.begin(), filePath.end()), "[Core]");
        });
}

//===============================================
//Support for MSAA (Anti-Aliasing) Quality Levels
//===============================================
// Checks and logs the supported MSAA quality levels for 4x MSAA
// Call this during device initialization
//===============================================
// Queries and logs the highest supported quality level for 4x RGBA8 MSAA.
// The result is diagnostic only and does not change current render targets.
void Graphics::CheckMSAAQuality() {
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS msaaQualityLevels = {};
    msaaQualityLevels.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    msaaQualityLevels.SampleCount = 4;
    msaaQualityLevels.Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;

    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &msaaQualityLevels, sizeof(msaaQualityLevels)))) {
        Logger::Log(LogLevel::Error, "❌ Failed to check MSAA Quality Levels.", "[DX12]");
        return;
    }

    UINT msaaQuality = msaaQualityLevels.NumQualityLevels > 0 ? msaaQualityLevels.NumQualityLevels - 1 : 0;
    Logger::Log(LogLevel::Info, "📌 MSAA Quality Levels: " + std::to_string(msaaQuality), "[DX12]");
}

//===============================================
// InitializeMSAA Function
//===============================================
// Sets up MSAA quality levels and logs the result
// Call this during device initialization
//===============================================
// Queries the device's 4x RGBA8 MSAA support during initialization.
// This function records the result for diagnostics; the current renderer uses
// the queried information without allocating an MSAA target here.
void Graphics::InitializeMSAA()
{
    if (!device) return;

    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS msaaQualityLevels = {};
    msaaQualityLevels.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    msaaQualityLevels.SampleCount = 4;
    msaaQualityLevels.Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;

    HRESULT hr = device->CheckFeatureSupport(
        D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS,
        &msaaQualityLevels, sizeof(msaaQualityLevels)
    );

    UINT msaaQuality = msaaQualityLevels.NumQualityLevels > 0 ? msaaQualityLevels.NumQualityLevels - 1 : 0;
    Logger::Log(LogLevel::Info, "📌 MSAA Quality Levels: " + std::to_string(msaaQuality), "[DX12]");

    if (FAILED(hr)) {
        Logger::Log(LogLevel::Error, "❌ ERROR: Failed to check MSAA quality levels! HRESULT: " + std::to_string(hr), "[DX12]");
    }
}

//===============================================
// Checks Device Health Function
//===============================================
// Logs if the GPU has crashed or been removed
// This should be called periodically, e.g., once per frame
// or during critical operations
// to detect device loss early.
//===============================================
// Polls the device removal reason and logs a failure when the device is lost.
// It does not recreate resources; recovery is handled by the device-lost path.
void Graphics::CheckDeviceHealth() {
    if (!device) return;
    HRESULT reason = device->GetDeviceRemovedReason();
    if (reason != S_OK) {
        Logger::Log(LogLevel::Error, "❌ GPU Crashed! Reason Code: " + std::to_string(reason), "[DX12]");
    }
}

//===============================================
// Adjusts Resolution Based On FPS Function
//===============================================,
// Dynamically adjusts screen resolution to maintain target FPS
// Call this function periodically, e.g., once every few seconds
//===============================================
// Throttles resolution requests based on measured FPS.
// The resize is deferred through RequestResize so swap-chain resources are not
// modified while command recording is active.
void Graphics::AdjustResolutionBasedOnFPS(float currentFPS) {
    static auto lastAdjustmentTime = std::chrono::high_resolution_clock::now();

    // ✅ Ensure we wait at least 5 seconds before adjusting resolution
    auto now = std::chrono::high_resolution_clock::now();
    float timeSinceLastAdjustment = std::chrono::duration<float>(now - lastAdjustmentTime).count();
    if (timeSinceLastAdjustment < 5.0f) {
        return; // ⏳ Skip adjustment if it's too soon
    }

    bool resolutionChanged = false; // ✅ Ensure this variable is declared before use

    if (currentFPS < 30.0f && (screenWidth > 1280 || screenHeight > 720)) {
        screenWidth = std::max(1280, screenWidth - 200);  // ✅ Correct syntax: two parameters only
        screenHeight = std::max(720, screenHeight - 100);
        resolutionChanged = true;
    }
    else if (currentFPS > 60.0f && (screenWidth < 1920 || screenHeight < 1080)) {
        screenWidth = std::min(1920, screenWidth + 200);
        screenHeight = std::min(1080, screenHeight + 100);
        resolutionChanged = true;
    }

    if (resolutionChanged) {
        lastAdjustmentTime = now; // ✅ Update last adjustment time
        Logger::Log(LogLevel::Info, "🔄 Adjusting Resolution (deferred): " + std::to_string(screenWidth) + "x" + std::to_string(screenHeight), "[Core]");

        // Phase 0: resizing is deferred and applied at the top of BeginFrame().
        RequestResize((UINT)screenWidth, (UINT)screenHeight);
    }
}

//=================================================
// Logs FPS Frames Function
//=================================================
// Call this once per frame to log FPS every second
//=================================================
// Accumulates frame time and logs the number of frames completed per second.
// This only updates diagnostic counters.
void Graphics::LogFPS() {
    static int frameCounter = 0;
    static double elapsedTime = 0.0;

    frameCounter++;
    elapsedTime += deltaTime;

    if (elapsedTime >= 1.0) {
        Logger::Log(LogLevel::Info, "🎮 FPS: " + std::to_string(frameCounter), "[Core]");
        frameCounter = 0;
        elapsedTime = 0.0;
    }
}

//==============================================================
// ✅ Upload ImGui font texture
// =============================================================
// Uploads the ImGui font texture to the GPU
// Call this after ImGui initialization and before rendering
// to ensure fonts are available for rendering
//==============================================================
// Reports the legacy ImGui font-upload hook when the backend is initialized.
// Actual font upload is performed by the frame/ImGui initialization paths.
void Graphics::UploadImGuiFontTexture() {
    if (!imguiInitialized || !imguiHeap) return;
    Logger::Log(LogLevel::Info, "✅ ImGui font texture uploaded.", "[ImGui]");
}

//====================================
// Initialize Graphics Engine
//====================================
// Initializes the DX12 renderer for the supplied window.
//
// Creates the device, command interfaces, persistent frame constant-buffer
// upload resource, built-in geometry, swap chain, back-buffer views, offscreen
// view targets, and ImGui integration. GPU resources remain owned by Graphics
// until Shutdown or device-loss recovery. Returns false after logging when a
// required resource or subsystem cannot be initialized.
bool Graphics::Initialize(HWND hWnd)
{
    if (!hWnd)
    {
        Logger::Log(LogLevel::Error, "❌ ERROR: hWnd is NULL in Initialize()", "[Core]");
        return false;
    }

    Logger::Log(LogLevel::Info, std::format("✅ hWnd is valid: {}", reinterpret_cast<uintptr_t>(hWnd)), "[Core]");

    commandListOpen = false;
    totalTime = 0.0;
    frameCount = 0;

    ListAvailableGPUs();

    const HRESULT hrDevice = CreateDX12Device();
    if (FAILED(hrDevice) || !device)
    {
        Logger::Log(LogLevel::Error,
            std::format("❌ ERROR: CreateDX12Device failed HR=0x{:08X}. Aborting Graphics::Initialize().", (UINT)hrDevice),
            "[DX12]");
        return false;
    }

    try
    {
        CreateCommandInterfaces();
    }
    catch (const std::exception& e)
    {
        Logger::Log(LogLevel::Error,
            std::format("❌ ERROR: CreateCommandInterfaces threw during Initialize(): {}", e.what()),
            "[DX12]");
        return false;
    }

    // Frame constant buffer upload heap (persistently mapped)
    {
        constexpr size_t kFrameCBSize = 1024u * 64u;

        const CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_UPLOAD);
        const CD3DX12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(kFrameCBSize);

        const HRESULT hr = device->CreateCommittedResource(
            &heapProps,
            D3D12_HEAP_FLAG_NONE,
            &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr,
            IID_PPV_ARGS(&m_FrameCB));

        if (FAILED(hr) || !m_FrameCB)
        {
            Logger::Log(LogLevel::Error, "❌ Failed to create FrameCB upload resource.", "[DX12]");
            return false;
        }

        m_FrameCBSize = kFrameCBSize;
        m_FrameCBOffset = 0;

        const CD3DX12_RANGE readRange(0, 0);
        uint8_t* mapped = nullptr;
        const HRESULT hrMap = m_FrameCB->Map(0, &readRange, reinterpret_cast<void**>(&mapped));
        if (FAILED(hrMap) || !mapped)
        {
            Logger::Log(LogLevel::Error, "❌ Failed to map FrameCB upload resource.", "[DX12]");
            return false;
        }

        m_FrameCBMapped = mapped;

#ifndef NDEBUG
        OutputDebugStringA("[CB] FrameCB mapped once (persistent)\n");
#endif
    }

    // Phase 4B: Graphics owns the built-in primitive meshes (DEFAULT heap + one-time upload).
    if (!fenceEvent)
        fenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);

    if (!CreateCubeMeshDefaultHeap(
        device.Get(),
        uploadCommandList.Get(),
        uploadAllocator.Get(),
        commandQueue.Get(),
        fence.Get(),
        fenceEvent,
        fenceValue,
        m_cubeMesh))
    {
        Logger::Log(LogLevel::Error, "Failed to create cube mesh (DEFAULT heap).", "[Graphics]");
        return false;
    }

    if (!CreateSphereMeshDefaultHeap(
        device.Get(),
        uploadCommandList.Get(),
        uploadAllocator.Get(),
        commandQueue.Get(),
        fence.Get(),
        fenceEvent,
        fenceValue,
        m_sphereMesh))
    {
        Logger::Log(LogLevel::Error, "Failed to create sphere mesh (DEFAULT heap).", "[Graphics]");
        return false;
    }

    if (!CreatePlaneMeshDefaultHeap(
        device.Get(),
        uploadCommandList.Get(),
        uploadAllocator.Get(),
        commandQueue.Get(),
        fence.Get(),
        fenceEvent,
        fenceValue,
        m_planeMesh))
    {
        Logger::Log(LogLevel::Error, "Failed to create plane mesh (DEFAULT heap).", "[Graphics]");
        return false;
    }

    if (!CreateCylinderMeshDefaultHeap(
        device.Get(),
        uploadCommandList.Get(),
        uploadAllocator.Get(),
        commandQueue.Get(),
        fence.Get(),
        fenceEvent,
        fenceValue,
        m_cylinderMesh))
    {
        Logger::Log(LogLevel::Error, "Failed to create cylinder mesh (DEFAULT heap).", "[Graphics]");
        return false;
    }

    if (!CreateCapsuleMeshDefaultHeap(
        device.Get(),
        uploadCommandList.Get(),
        uploadAllocator.Get(),
        commandQueue.Get(),
        fence.Get(),
        fenceEvent,
        fenceValue,
        m_capsuleMesh))
    {
        Logger::Log(LogLevel::Error, "Failed to create capsule mesh (DEFAULT heap).", "[Graphics]");
        return false;
    }

    if (!CreateTorusMeshDefaultHeap(
        device.Get(),
        uploadCommandList.Get(),
        uploadAllocator.Get(),
        commandQueue.Get(),
        fence.Get(),
        fenceEvent,
        fenceValue,
        m_torusMesh))
    {
        Logger::Log(LogLevel::Error, "Failed to create torus mesh (DEFAULT heap).", "[Graphics]");
        return false;
    }

    if (!CreateConeMeshDefaultHeap(
        device.Get(),
        uploadCommandList.Get(),
        uploadAllocator.Get(),
        commandQueue.Get(),
        fence.Get(),
        fenceEvent,
        fenceValue,
        m_coneMesh))
    {
        Logger::Log(LogLevel::Error, "Failed to create cone mesh (DEFAULT heap).", "[Graphics]");
        return false;
    }

    Logger::Log(LogLevel::Info, "✅ Engine primitive meshes created (cube, sphere, plane, cylinder, capsule, torus, cone)", "[Graphics]");

    // 🎮 Log selected GPU info
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory4> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
    {
        if (SUCCEEDED(factory->EnumAdapters(0, &adapter)))
        {
            DXGI_ADAPTER_DESC desc;
            if (SUCCEEDED(adapter->GetDesc(&desc)))
            {
                Logger::Log(LogLevel::Info, std::format("🖥️ Selected GPU: {} | VRAM: {:.2f} GB",
                    WStringToUTF8(desc.Description),
                    desc.DedicatedVideoMemory / (1024.0f * 1024.0f * 1024.0f)), "[DX12]");
            }
        }
    }

    GPUSelection::ListAvailableGPUs();
    Logger::Log(LogLevel::Info, "✅ GPU list populated", "[DX12]");

    if (!commandQueue)
    {
        Logger::Log(LogLevel::Error, "❌ ERROR: Command Queue is NULL after CreateCommandInterfaces!", "[DX12]");
        return false;
    }

    Logger::Log(LogLevel::Info, std::format("📌 commandQueue BEFORE SwapChain: {}", reinterpret_cast<uintptr_t>(commandQueue.Get())), "[DX12]");

    // ✅ 1. Create swap chain
    CreateSwapChain(hWnd, 0, 0);

    if (!swapChain)
    {
        Logger::Log(LogLevel::Error, "❌ ERROR: SwapChain is NULL after creation!", "[DX12]");
        return false;
    }

    Logger::Log(LogLevel::Info, std::format("✅ SwapChain Created. BackBufferIndex: {}", swapChain->GetCurrentBackBufferIndex()), "[DX12]");

    // ✅ 2. Create RTV heap and views (sets `rtvHeap`)
    CreateRenderTargetViews();

    if (!rtvHeap)
    {
        Logger::Log(LogLevel::Error, "❌ ERROR: RTV heap is NULL after CreateRenderTargetViews()!", "[DX12]");
        return false;
    }

    currentBackBufferIndex = swapChain->GetCurrentBackBufferIndex();

    // ✅ 2B. Create the offscreen Scene render target BEFORE first frame.
    // Swapchain resize may be deferred until first Present; the scene RT must still exist before RenderSceneToTarget().
    {
        RECT rc{};
        UINT w = 1, h = 1;
        if (GetClientRect(hWnd, &rc))
        {
            w = (UINT)(std::max)(1L, rc.right - rc.left);
            h = (UINT)(std::max)(1L, rc.bottom - rc.top);
        }
        else
        {
            w = (UINT)(std::max)(1, screenWidth);
            h = (UINT)(std::max)(1, screenHeight);
        }

        EnsureSceneRenderTarget(w, h);

        if (!sceneRenderTarget || sceneRtvHandle.ptr == 0 || sceneRTWidth == 0 || sceneRTHeight == 0)
        {
            Logger::Log(LogLevel::Warning, std::format(
                "[ScenePass] Scene RT not initialized during Initialize() | sceneRT={} rtv=0x{:X} size={}x{} (scene pass will be skipped until created)",
                sceneRenderTarget ? 1 : 0,
                (uint64_t)sceneRtvHandle.ptr,
                sceneRTWidth,
                sceneRTHeight),
                "[Graphics]");
        }
    }

    // ✅ 3. Initialize ImGui (safe now that RTV heap is valid)
    InitializeImGui(hWnd);

    TextureManager& textureManager = TextureManager::GetInstance();
    if (!textureManager.GetWhiteTexture() || !textureManager.GetDefaultNormalTexture())
    {
        Logger::Log(LogLevel::Error, "❌ Failed to initialize built-in fallback textures.", "[Texture]");
        return false;
    }

    blackFlameCardTexture = textureManager.LoadTexture(kBlackFlameCardTexturePath);
    if (!blackFlameCardTexture)
        Logger::Log(LogLevel::Warning, "[BlackFlame] Failed to preload flame card texture.", "BlackFlame");

    EnsureBlackFlamePanelEffect();

    // ✅ Deterministic Scene GPU resource initialization (never during Render)
    Scene::InitializeResources(device.Get());

    // ✅ Patch Main Viewport with Dummy RendererUserData
    ImGuiViewport* main_viewport = ImGui::GetMainViewport();
    if (main_viewport && main_viewport->RendererUserData == nullptr)
    {
        ImGui_ImplDX12_CreateWindow(main_viewport);
        Logger::Log(LogLevel::Info, "✅ Main viewport RendererUserData initialized via ImGui_ImplDX12_CreateWindow().", "[ImGui]");
    }

    ImGuiIO& io = ImGui::GetIO();

    // Disable multi-viewport for now (Phase 0 stability: single swapchain/present/fence path)
    io.ConfigFlags &= ~ImGuiConfigFlags_ViewportsEnable;
    io.ConfigViewportsNoAutoMerge = true;
    io.ConfigViewportsNoTaskBarIcon = false;

    Logger::Log(LogLevel::Info, std::format("📌 commandQueue AFTER ImGui Init: {}", reinterpret_cast<uintptr_t>(commandQueue.Get())), "[ImGui]");

    return true;
}

//==============================
// Shutdown Graphics Engine
//==============================
// Stops GPU work and releases Graphics-owned resources in dependency order.
// FlushGPU waits for submitted work before resources and descriptor heaps are
// released; ImGui is shut down before its heaps are destroyed. SafeRelease and
// deferred-release helpers preserve COM ownership and fence lifetime rules.
void Graphics::Shutdown()
{
    Logger::Log(LogLevel::Info, "🔻 Shutting down graphics...", "[Core]");

#ifndef NDEBUG
    const HRESULT shutdownDeviceReason = device ? device->GetDeviceRemovedReason() : S_OK;
    DX12_ClearInfoQueue(device.Get());
#endif

    // Phase 4A: drop engine-owned static geometry handles before flush/release.
    m_cubeMesh = {};
    m_sphereMesh = {};
    m_planeMesh = {};
    m_cylinderMesh = {};
    m_capsuleMesh = {};
    m_torusMesh = {};
    m_coneMesh = {};

    // Ensure we are not mid-recording when releasing GPU resources.
    if (commandListOpen)
    {
        Logger::Log(LogLevel::Warning, "⚠️ Shutdown called while command list is open; attempting to close it before releasing resources.", "[Core]");
        if (commandList)
        {
            (void)commandList->Close();
        }
        commandListOpen = false;
    }

    FlushGPU();
    SplashScreen::ReleasePreviewResources();

    // TextRenderer owns atlas descriptors and per-frame upload buffers; release them only after
    // the queue has drained so no submitted Scene View draw can reference their resources.
    diagnosticText.Release();
    diagnosticTextEnabled = false;
    diagnosticTextInitializationRequested = false;
    diagnosticTextInitializationAutomatic = false;
    diagnosticTextInitializedAutomatically = false;
    diagnosticTextInitializationFailed = false;

    blackFlameCardTexture = nullptr;
    TextureManager::GetInstance().Shutdown();

    // Ensure all queued releases get a chance to retire (after FlushGPU, fence is complete).
    ProcessDeferredReleases();
    deferredReleases.clear();

    // 1. Shut down ImGui BEFORE freeing ANY DX12 heaps
    if (ImGui::GetCurrentContext())
    {
        Logger::Log(LogLevel::Info, "🧠 Shutting down ImGui safely...", "[ImGui]");

        ImGui_ImplDX12_DestroyFontsTexture();
        ImGui_ImplDX12_Shutdown();
        ImGui_ImplWin32_Shutdown();

        ImGui::DestroyPlatformWindows();
        ImGui::GetPlatformIO() = ImGuiPlatformIO();
        ImGui::DestroyContext();
    }

    // 2. Now free DX12 resources safely (enqueue then reset)
    EnqueueDeferredRelease(sceneRenderTarget);

    // GPU timing resources
    SafeReleaseComPtr("timestampReadbackBuffer", timestampReadbackBuffer, false);
    SafeReleaseComPtr("timestampQueryHeap", timestampQueryHeap, false);
    gpuTimestampFrequency = 0;
    lastGpuFrameTimeMS = 0.0;
    gpuTimingQueryIssued = false;
    gpuTimingDataReady = false;

    // Common resources
    SafeReleaseComPtr("commandQueue", commandQueue, false);
    SafeReleaseComPtr("commandAllocator", commandAllocator, false);
    SafeReleaseComPtr("commandList", commandList, false);
    SafeReleaseComPtr("fence", fence, false);

    // Dedicated upload context
    SafeReleaseComPtr("uploadAllocator", uploadAllocator, false);
    SafeReleaseComPtr("uploadCommandList", uploadCommandList, false);

    SafeReleaseComPtr("rtvHeap", rtvHeap, false);
    SafeReleaseComPtr("imguiHeap", imguiHeap, false);
    SafeReleaseComPtr("sceneRtvHeap", sceneRtvHeap, false);
    SafeReleaseComPtr("sceneDsvHeap", sceneDsvHeap, false);

    // Bizarre: release swapchain last (or it may crash in Windows when exiting)
    SafeReleaseComPtr("swapChain", swapChain, false);

#ifndef NDEBUG
    if (shutdownDeviceReason != S_OK)
        DX12_DumpInfoQueue(device.Get(), "Shutdown dump after abnormal device removal", 100);
#endif
}

// Collects persistent labels into one shared batch before TextRenderer::Prepare so upload growth happens at the synchronized frame boundary.
// Anchors are refreshed from the effective Scene matrices after RuntimeWorld synchronization immediately before Game View drawing;
// UseGlobal and explicit Raster/SDF modes coexist per vertex, while the diagnostic label remains flagged as Scene View-only.
void Graphics::PrepareWorldLabels()
{
    std::vector<TextRenderer::WorldTextInstance> labels;
    labels.reserve(Scene::GetInstances().size() + 1u);
    for (const SceneInstance& instance : Scene::GetInstances())
    {
        const WorldLabel& label = instance.worldLabel;
        if (!label.enabled || !label.visible || label.text.empty() || !Scene::IsInstanceActiveInHierarchy(instance.instanceId))
            continue;

        DirectX::XMFLOAT4X4 world{};
        if (!Scene::TryGetInstanceWorldMatrix(instance.instanceId, world))
            continue;

        const DirectX::XMVECTOR localOffset = DirectX::XMLoadFloat3(&label.localOffset);
        const DirectX::XMVECTOR worldPosition = DirectX::XMVector3TransformCoord(
            localOffset, DirectX::XMLoadFloat4x4(&world));

        TextRenderer::WorldTextInstance drawLabel{};
        drawLabel.text = label.text;
        drawLabel.color = label.color;
        drawLabel.worldScale = label.worldScale;
        drawLabel.renderMode = static_cast<uint32_t>(label.renderingMode);
        drawLabel.sourceInstanceId = instance.instanceId;
        DirectX::XMStoreFloat3(&drawLabel.worldPosition, worldPosition);
        labels.push_back(std::move(drawLabel));
    }

    if (diagnosticWorldTextEnabled)
        labels.push_back({ "WORLD TEXT TEST", { 0.35f, 0.90f, 1.0f, 1.0f }, { 0.0f, 1.5f, 0.0f }, 0.02f, 0, 0, true });

    if (!diagnosticText.SetWorldLabels(labels))
        Logger::Log(LogLevel::Error, diagnosticText.GetLastError(), "TextRenderer");
}

// Recomputes cached label anchors from current effective Scene transforms after Game::Update has synchronized runtime transforms.
// This only updates CPU-side batch metadata; glyph geometry and fence-safe viewport GPU storage remain prepared at BeginFrame.
void Graphics::RefreshWorldLabelTransforms()
{
    if (!diagnosticText.IsInitializedFor(device.Get()))
        return;

    diagnosticText.BeginWorldLabelTransformUpdate();
    for (const SceneInstance& instance : Scene::GetInstances())
    {
        const WorldLabel& label = instance.worldLabel;
        if (!label.enabled || !label.visible || label.text.empty() || label.worldScale <= 0.0f ||
            !Scene::IsInstanceActiveInHierarchy(instance.instanceId))
            continue;

        DirectX::XMFLOAT4X4 world{};
        if (!Scene::TryGetInstanceWorldMatrix(instance.instanceId, world))
            continue;

        const DirectX::XMVECTOR worldPosition = DirectX::XMVector3TransformCoord(
            DirectX::XMLoadFloat3(&label.localOffset), DirectX::XMLoadFloat4x4(&world));
        DirectX::XMFLOAT3 position{};
        DirectX::XMStoreFloat3(&position, worldPosition);
        diagnosticText.UpdateWorldLabelTransform(instance.instanceId, position);
    }
}

// Returns whether the current scene contains an active, enabled, visible label with drawable text.
bool Graphics::HasRenderableWorldLabels() const
{
    for (const SceneInstance& instance : Scene::GetInstances())
    {
        const WorldLabel& label = instance.worldLabel;
        if (label.enabled && label.visible && !label.text.empty() && label.worldScale > 0.0f &&
            Scene::IsInstanceActiveInHierarchy(instance.instanceId))
            return true;
    }
    return false;
}

// Queues Diagnostics initialization or recovery for the next safe frame boundary, even when requested during command recording.
void Graphics::RequestDiagnosticTextInitialization()
{
    if (diagnosticText.IsInitializedFor(device.Get()) || diagnosticTextInitializationRequested)
        return;

    diagnosticTextInitializationFailed = false;
    diagnosticTextInitializationAutomatic = false;
    diagnosticTextInitializationRequested = true;
}

//=================================
// List Available GPUs
//=================================
// Enumerates hardware adapters, removes duplicate names, and stores/logs the
// available GPU list. The temporary DXGI factory and adapter references are
// local COM objects and do not become renderer-owned resources.
void Graphics::ListAvailableGPUs() {
    Logger::Log(LogLevel::Info, "Listing Available GPUs...", "[DX12]");
    gpuList.clear();

    Microsoft::WRL::ComPtr<IDXGIFactory6> factory;
    DX_CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));

    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    UINT index = 0;
    std::unordered_set<std::wstring> uniqueGPUs;

    while (factory->EnumAdapters1(index, &adapter) != DXGI_ERROR_NOT_FOUND) {
        if (!adapter) {
            Logger::Log(LogLevel::Warning, "⚠️ Skipping NULL adapter.");
            continue;
        }

        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        std::wstring gpuNameW(desc.Description);

        if (uniqueGPUs.insert(gpuNameW).second) {
            gpuList.push_back(gpuNameW);

            // ✅ Convert std::wstring to std::string
            int sizeNeeded = WideCharToMultiByte(CP_UTF8, 0, gpuNameW.c_str(), -1, nullptr, 0, nullptr, nullptr);
            std::string gpuName(sizeNeeded, 0);
            WideCharToMultiByte(CP_UTF8, 0, gpuNameW.c_str(), -1, gpuName.data(), sizeNeeded, nullptr, nullptr);

            // ✅ Use std::format() properly
            Logger::Log(LogLevel::Info, std::format("✅ GPU Found: {}", gpuName), "[DX12]");
        }

        adapter.Reset();  // ✅ Safe release
        index++;
    }
}

//====================================
// Create DirectX 12 Device
//====================================
// Creates the DXGI factory, selects the first non-software adapter, and creates
// the D3D12 device at feature level 12.0. Debug-layer and DRED diagnostics are
// enabled when available. Returns the creation HRESULT; the device ComPtr owns
// the successful device until shutdown or recreation.
HRESULT Graphics::CreateDX12Device() {
    Logger::Log(LogLevel::Info, "🔄 Creating DirectX 12 Device...", "[DX12]");

    // ✅ Only reset device if it was previously initialized
    if (device) {
        Logger::Log(LogLevel::Warning, "⚠️ Releasing existing device before recreation.", "[DX12]");
        device.Reset();
    }

    UINT dxgiFactoryFlags = 0;
#ifdef _DEBUG
    Microsoft::WRL::ComPtr<ID3D12Debug1> debug1;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug1))))
    {
        debug1->EnableDebugLayer();
        debug1->SetEnableGPUBasedValidation(TRUE);
        debug1->SetEnableSynchronizedCommandQueueValidation(TRUE);
        dxgiFactoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
        Logger::Log(LogLevel::Info, "✅ DirectX12 Debug Layer Enabled (GPU-based validation + synchronized queue validation).", "[DX12]");
    }
    else
    {
        Microsoft::WRL::ComPtr<ID3D12Debug> debugController;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugController)))) {
            debugController->EnableDebugLayer();
            dxgiFactoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
            Logger::Log(LogLevel::Info, "✅ DirectX12 Debug Layer Enabled.", "[DX12]");
        }
    }
#endif

    Microsoft::WRL::ComPtr<IDXGIFactory6> dxgiFactory;
    HRESULT hr = CreateDXGIFactory2(dxgiFactoryFlags, IID_PPV_ARGS(&dxgiFactory));
    if (FAILED(hr)) {
        Logger::Log(LogLevel::Error, "❌ ERROR: Failed to create DXGI Factory! HRESULT: " + std::to_string(hr), "[DX12]");
        return hr;
    }
    Logger::Log(LogLevel::Info, "✅ DXGI Factory Created Successfully!", "[DX12]");

    // ✅ Ensure selectedGPU is valid before resetting
    if (selectedGPU) {
        selectedGPU.Reset();
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> hardwareAdapter;
    bool gpuFound = false;

    for (UINT adapterIndex = 0; dxgiFactory->EnumAdapters1(adapterIndex, &hardwareAdapter) != DXGI_ERROR_NOT_FOUND; ++adapterIndex) {
        DXGI_ADAPTER_DESC1 desc;
        hardwareAdapter->GetDesc1(&desc);

        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;

        selectedGPU = hardwareAdapter;
        gpuFound = true;
        break;
    }

    if (!gpuFound) {
        Logger::Log(LogLevel::Error, "❌ ERROR: No valid GPU adapter found!", "[DX12]");
        return DXGI_ERROR_NOT_FOUND;
    }

    // =========================================================
    // 🚀 Create the D3D12 Device
    // =========================================================
    hr = D3D12CreateDevice(selectedGPU.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
    if (FAILED(hr)) {
        Logger::Log(LogLevel::Error, "❌ ERROR: Failed to create DirectX 12 Device! HRESULT: " + std::to_string(hr), "[DX12]");
        return hr;
    }

    // =========================================================
    // 🩸 Enable DRED Diagnostics (MUST be done immediately)
    // =========================================================
    {
        Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> dredSettings;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dredSettings))) && dredSettings)
        {
            dredSettings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dredSettings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dredSettings->SetWatsonDumpEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);

            Logger::Log(LogLevel::Info, "🩸 DRED diagnostics enabled (Breadcrumbs + Page Fault + Watson Dumps)", "[DX12]");
        }
        else
        {
            Logger::Log(LogLevel::Warning, "⚠️ DRED interface not available — limited GPU crash detail.", "[DX12]");
        }
    }

    Logger::Log(LogLevel::Info, "✅ DirectX 12 Device Created Successfully!", "[DX12]");
    return S_OK;
}

//==============================
// Flush GPU Function
//==============================

// Signals the graphics fence and blocks until all previously queued work has
// completed. This is the global synchronization point used before releasing or
// replacing resources; it also stamps every frame context with the completed
// signal value.
void Graphics::FlushGPU()
{
    if (!commandQueue || !fence)
        return;

    if (!fenceEvent)
        fenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);

    const UINT64 signalValue = ++fenceValue;
    lastSignaledFenceValue = signalValue;

    const HRESULT hr = commandQueue->Signal(fence.Get(), signalValue);
    if (FAILED(hr))
    {
        NotifyBlackFlameEngineEvent(EngineEventType::FenceSyncIssue);
        Logger::Log(LogLevel::Error, std::format("❌ FlushGPU: commandQueue->Signal failed HR=0x{:08X}", (UINT)hr), "[DX12]");
        return;
    }

    WaitForFenceValue(signalValue);

    for (UINT i = 0; i < NUM_BACK_BUFFERS; ++i)
    {
        frames[i].fenceValue = signalValue;
    }
}

// Phase 1C: Centralized fence waiting (used by BeginFrame, FlushGPU, resize paths)
// Waits for the specified fence value when it has not completed yet.
// The fence event is shared by the renderer, and UINT64_MAX is treated as the
// device-lost sentinel for callers to handle rather than waiting indefinitely.
void Graphics::WaitForFenceValue(UINT64 value)
{
    if (!fence || value == 0)
        return;

    if (!fenceEvent)
        fenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);

    const UINT64 completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX)
        return; // device lost sentinel handled by callers

    if (completed < value)
    {
        (void)fence->SetEventOnCompletion(value, fenceEvent);
        WaitForSingleObject(fenceEvent, INFINITE);
    }
}

//==============================================
// Signal Fence Function
//==============================================

// Signals the graphics queue and associates the signal with the current
// back-buffer frame context. It does not wait; BeginFrame performs the later
// wait before resetting that frame's command allocator.
void Graphics::SignalFence()
{
    if (!commandQueue || !fence)
        return;

    if (!fenceEvent)
        fenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);

    const UINT64 signalValue = ++fenceValue;
    lastSignaledFenceValue = signalValue;

    const HRESULT hr = commandQueue->Signal(fence.Get(), signalValue);
    if (FAILED(hr))
    {
        NotifyBlackFlameEngineEvent(EngineEventType::FenceSyncIssue);
        Logger::Log(LogLevel::Error, std::format("❌ SignalFence: commandQueue->Signal failed HR=0x{:08X}", (UINT)hr), "[DX12]");
        return;
    }

    if (currentBackBufferIndex < NUM_BACK_BUFFERS)
    {
        frames[currentBackBufferIndex].fenceValue = signalValue;
    }
}

//==============================
// Create Swap Chain Function
//==============================

// Creates the flip-discard swap chain for hwnd and records its initial size.
// A zero dimension is replaced with the client-area size. The swap chain is
// created once, uses the configured tearing flag, and starts with zero frame
// fence stamps so the first Present follows the normal synchronization path.
void Graphics::CreateSwapChain(HWND hwnd, UINT width, UINT height)
{
    if (!hwnd || !IsWindow(hwnd))
    {
        Logger::Log(LogLevel::Error, "❌ CreateSwapChain: invalid HWND.", "[DX12]");
        return;
    }

    if (!commandQueue)
    {
        Logger::Log(LogLevel::Error, "❌ CreateSwapChain: commandQueue is NULL.", "[DX12]");
        return;
    }

    if (!dxgiFactory)
    {
        UINT flags = 0;
    #ifdef _DEBUG
        flags |= DXGI_CREATE_FACTORY_DEBUG;
    #endif
        Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
        HRESULT hr = CreateDXGIFactory2(flags, IID_PPV_ARGS(&factory));
        if (FAILED(hr))
        {
            Logger::Log(LogLevel::Error, std::format("❌ CreateSwapChain: CreateDXGIFactory2 failed HR=0x{:08X}", (UINT)hr), "[DX12]");
            return;
        }
        dxgiFactory = factory;
    }

    if (width == 0 || height == 0)
    {
        RECT rc{};
        if (GetClientRect(hwnd, &rc))
        {
            width = (UINT)(std::max)(1L, rc.right - rc.left);
            height = (UINT)(std::max)(1L, rc.bottom - rc.top);
        }
        else
        {
            width = (UINT)(std::max)(1, screenWidth);
            height = (UINT)(std::max)(1, screenHeight);
        }
    }

    screenWidth = (int)width;
    screenHeight = (int)height;

    if (swapChain)
        return;

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = width;
    scDesc.Height = height;
    scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = NUM_BACK_BUFFERS;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    scDesc.Flags = allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> sc1;
    HRESULT hr = dxgiFactory->CreateSwapChainForHwnd(
        commandQueue.Get(),
        hwnd,
        &scDesc,
        nullptr,
        nullptr,
        &sc1);

    if (FAILED(hr))
    {
        Logger::Log(LogLevel::Error, std::format("❌ CreateSwapChainForHwnd failed HR=0x{:08X}", (UINT)hr), "[DX12]");
        return;
    }

    (void)dxgiFactory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    hr = sc1.As(&swapChain);
    if (FAILED(hr))
    {
        Logger::Log(LogLevel::Error, std::format("❌ SwapChain QueryInterface failed HR=0x{:08X}", (UINT)hr), "[DX12]");
        swapChain.Reset();
        return;
    }

    currentBackBufferIndex = swapChain->GetCurrentBackBufferIndex();

    // Pre-First-Signal: ensure all per-backbuffer fence values are zeroed before the first present.
    lastSignaledFenceValue = 0;
    for (UINT i = 0; i < NUM_BACK_BUFFERS; ++i)
    {
        frames[i].fenceValue = 0;
    }
}

//==============================
// Execute Command Lists Function
//=================================
// Submits the supplied command lists to the graphics queue without waiting.
// Callers retain ownership of the list objects and must keep their allocators
// and referenced resources alive until a later fence confirms completion.
void Graphics::ExecuteCommandLists(std::vector<ID3D12CommandList*>& commandLists) {
    if (!commandQueue) {
        Logger::Log(LogLevel::Error, "❌ ERROR: Command Queue is NULL!", "[DX12]");
        return;
    }

    Logger::Log(LogLevel::Info, "🚀 Executing " + std::to_string(commandLists.size()) + " Command Lists...", "[DX12]");
    commandQueue->ExecuteCommandLists((UINT)commandLists.size(), commandLists.data());
}

//==============================
// Create Command Interfaces
//==============================
// Creates per-frame allocators, the direct command queue/list, fence, timestamp
// queries, and the dedicated upload allocator/list. Newly created command
// lists are closed so they can be reset safely by their recording paths.
// Throws for required interface creation failures; Graphics owns all results.
void Graphics::CreateCommandInterfaces() {
    Logger::Log(LogLevel::Info, "Creating Command Interfaces...", "[DX12]");

    if (!device) {
        Logger::Log(LogLevel::Error, "❌ ERROR: Device is NULL before creating command queue!", "[DX12]");
        throw std::runtime_error("Device is NULL before command queue creation.");
    }

    if (!device) {
        Logger::Log(LogLevel::Error, "❌ ERROR: Device is NULL in CreateCommandInterfaces!", "[DX12]");
        return;
    }

    // Phase 1B: create per-frame allocators directly into `frames[]`.
    for (UINT i = 0; i < NUM_BACK_BUFFERS; ++i) {
        frames[i].allocator.Reset();
        frames[i].fenceValue = 0;

        HRESULT hr = device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(&frames[i].allocator)
        );
        if (FAILED(hr)) {
            Logger::Log(LogLevel::Error, "❌ ERROR: Failed to create CommandAllocator for buffer " + std::to_string(i), "[DX12]");
            return;
        }
    }

    // Set to false if you want to skip log issues
    SafeReleaseComPtr("commandQueue", commandQueue, true);
    SafeReleaseComPtr("commandAllocator", commandAllocator, true);
    SafeReleaseComPtr("commandList", commandList, true);
    SafeReleaseComPtr("fence", fence, true);

    // Dedicated upload context
    SafeReleaseComPtr("uploadAllocator", uploadAllocator, true);
    SafeReleaseComPtr("uploadCommandList", uploadCommandList, true);

    // ✅ Create Command Queue
    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;

    HRESULT hr = device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&commandQueue));
    if (FAILED(hr) || !commandQueue) {
        Logger::Log(LogLevel::Error, "❌ ERROR: Failed to create Command Queue! HRESULT: " + std::to_string(hr), "[DX12]");
        throw std::runtime_error("Command Queue Creation Failed!");
    }

    Logger::Log(LogLevel::Info, std::format("✅ Command Queue Created Successfully! Address: {}", reinterpret_cast<uintptr_t>(commandQueue.Get())), "[DX12]");

    // ✅ Validate Command Queue
    if (!commandQueue) {
        Logger::Log(LogLevel::Error, "❌ ERROR: Command Queue is NULL after creation!", "[DX12]");
        throw std::runtime_error("Command Queue is NULL after creation!");
    }

    // ✅ Create Command Allocator
    hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&commandAllocator));
    if (FAILED(hr) || !commandAllocator) {
        Logger::Log(LogLevel::Error, "❌ ERROR: Failed to create Command Allocator! HRESULT: " + std::to_string(hr), "[DX12]");
        throw std::runtime_error("Command Allocator Creation Failed!");
    }

    // ✅ Create Fence
    hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (FAILED(hr)) {
        Logger::Log(LogLevel::Error, "❌ ERROR: Failed to create Fence! HRESULT: " + std::to_string(hr), "[DX12]");
        throw std::runtime_error("Fence Creation Failed!");
    }
    fenceValue = 1;
    Logger::Log(LogLevel::Info, "✅ Fence Created Successfully.", "[DX12]");

    // GPU timing query heap + readback buffer
    {
        timestampQueryHeap.Reset();
        timestampReadbackBuffer.Reset();
        gpuTimestampFrequency = 0;
        lastGpuFrameTimeMS = 0.0;
        gpuTimingQueryIssued = false;
        gpuTimingDataReady = false;

        D3D12_QUERY_HEAP_DESC queryDesc{};
        queryDesc.Count = TimestampCount;
        queryDesc.NodeMask = 0;
        queryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;

        const HRESULT hrQ = device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&timestampQueryHeap));
        if (FAILED(hrQ) || !timestampQueryHeap)
        {
            Logger::Log(LogLevel::Warning, std::format("⚠️ GPU timing disabled: CreateQueryHeap failed HR=0x{:08X}", (UINT)hrQ), "[DX12]");
        }
        else
        {
            const UINT64 bufferSize = sizeof(UINT64) * UINT64(TimestampCount);
            D3D12_HEAP_PROPERTIES heapProps{};
            heapProps.Type = D3D12_HEAP_TYPE_READBACK;

            D3D12_RESOURCE_DESC bufferDesc{};
            bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bufferDesc.Width = bufferSize;
            bufferDesc.Height = 1;
            bufferDesc.DepthOrArraySize = 1;
            bufferDesc.MipLevels = 1;
            bufferDesc.SampleDesc.Count = 1;
            bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

            const HRESULT hrB = device->CreateCommittedResource(
                &heapProps,
                D3D12_HEAP_FLAG_NONE,
                &bufferDesc,
                D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr,
                IID_PPV_ARGS(&timestampReadbackBuffer));

            if (FAILED(hrB) || !timestampReadbackBuffer)
            {
                Logger::Log(LogLevel::Warning, std::format("⚠️ GPU timing disabled: readback buffer create failed HR=0x{:08X}", (UINT)hrB), "[DX12]");
                timestampQueryHeap.Reset();
            }
            else if (commandQueue)
            {
                const HRESULT hrF = commandQueue->GetTimestampFrequency(&gpuTimestampFrequency);
                if (FAILED(hrF) || gpuTimestampFrequency == 0)
                {
                    Logger::Log(LogLevel::Warning, std::format("⚠️ GPU timing disabled: GetTimestampFrequency failed HR=0x{:08X}", (UINT)hrF), "[DX12]");
                    timestampQueryHeap.Reset();
                    timestampReadbackBuffer.Reset();
                    gpuTimestampFrequency = 0;
                }
                else
                {
                    Logger::Log(LogLevel::Info, std::format("GPU timestamp frequency: {}", gpuTimestampFrequency), "[DX12]");
                }
            }
        }
    }

    // ✅ Create Command List
    hr = device->CreateCommandList(
        0,
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        commandAllocator.Get(),
        nullptr,
        IID_PPV_ARGS(&commandList)
    );
    if (FAILED(hr) || !commandList) {
        Logger::Log(LogLevel::Error, "❌ ERROR: Failed to create Command List! HRESULT: " + std::to_string(hr), "[DX12]");
        throw std::runtime_error("Command List Creation Failed!");
    }

    // Close it immediately for reuse later
    commandList->Close();
    Logger::Log(LogLevel::Info, std::format("✅ Command List Created Successfully! Address: {}", reinterpret_cast<uintptr_t>(commandList.Get())), "[DX12]");

    // ✅ Create dedicated upload allocator + command list (closed when idle)
    hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&uploadAllocator));
    if (FAILED(hr) || !uploadAllocator)
    {
        Logger::Log(LogLevel::Error, "❌ ERROR: Failed to create Upload Command Allocator!", "[DX12]");
        throw std::runtime_error("Upload Command Allocator Creation Failed!");
    }

    hr = device->CreateCommandList(
        0,
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        uploadAllocator.Get(),
        nullptr,
        IID_PPV_ARGS(&uploadCommandList)
    );
    if (FAILED(hr) || !uploadCommandList)
    {
        Logger::Log(LogLevel::Error, "❌ ERROR: Failed to create Upload Command List!", "[DX12]");
        throw std::runtime_error("Upload Command List Creation Failed!");
    }
    uploadCommandList->Close();

    Logger::Log(LogLevel::Info, "✅ Command Interfaces Successfully Created.", "[DX12]");
}

//===============================================================================//
//                        ImGui Frame Life Cycle (Corrected)                     //
//===============================================================================4

//---------------------------------
// Begin Dock Space Function
//---------------------------------
void Graphics::BeginDockSpace()
{
    // DockSpace is now owned by UI (UI::BeginDockSpace).
    // Keeping this method as a no-op to avoid breaking existing call sites.
}

//---------------------------------
// Begin Frame Function            
//---------------------------------
// Prepares one frame for command recording and ImGui work.
//
// Applies safe deferred work, retires fence-completed resources, waits for the
// current back buffer, resets only its completed allocator, resets the command
// list, binds the shared SRV heap, and starts the ImGui frame. It may invoke
// device-lost recovery on invalid synchronization or missing DX12 objects.
// The command list remains open and must be closed by EndFrame.
void Graphics::BeginFrame(HWND hWnd)
{
#ifndef NDEBUG
    DX12_ClearInfoQueue(device.Get());
#endif

    m_FrameCBOffset = 0;

    // New frame: allow exactly one Present() this frame (Engine-owned).
    g_PresentedThisFrame = false;

    // Apply deferred font reload at the very top (before allocator reset / command list open / ImGui NewFrame).
    ProcessPendingFontReload();

    // Frame counter is owned by Engine/Logger so logs and passes share the same frame number.
    const uint64_t frameNumber = Logger::GetFrameNumber();
    Logger::LogFrameBanner(frameNumber);

    // Phase 1A: release GPU resources whose fences have completed.
    ProcessDeferredReleases();

    // Enforce single ImGui frame ownership.
    if (ImGuiFrameStarted)
    {
        Logger::Log(LogLevel::Error, "❌ ImGui::NewFrame called twice in one engine frame!", "[ImGui]");
        AbortFrame("Double ImGui NewFrame");
        return;
    }

    // Apply pending main window swapchain resize.
    // IMPORTANT: DXGI swapchain resize is illegal before the first successful Present() on some drivers.
    if (hasPresentedOnce)
        ApplyPendingResize(hWnd);
    else if (pendingResize && !loggedDeferredResizeBeforeFirstPresent)
    {
        Logger::Log(LogLevel::Info, "⏳ Resize deferred — waiting for first Present()", "[DX12]");
        loggedDeferredResizeBeforeFirstPresent = true;
    }

    // Process any pending scene RT resize before we open/reset the command list for this frame.
    ProcessPendingSceneRenderTargetResize();
    ProcessPendingGameRenderTargetResize();

    // Scene GPU resources must be created outside the render phase.
    Scene::InitializeResources(device.Get());

    // Phase 3C: update engine-owned camera exactly once per frame, before any scene draw.
    // Use the scene render target dimensions for correct aspect (not the main window).
    const float aspect = (sceneRTHeight > 0) ? ((float)sceneRTWidth / (float)sceneRTHeight) : 1.0f;
    const CameraData camera = sceneCamera.GetCameraData(aspect);
    Scene::UpdateLastRenderCameraData(camera);

    // Phase 1B drift detector: per-buffer fence stamps must never exceed the last signaled fence.
    // Guard: skip until we have actually signaled at least once (Frame 0/1 bring-up).
    static bool s_LoggedSkipFenceCorruptionCheck_Once = false;
    if (currentBackBufferIndex < NUM_BACK_BUFFERS)
    {
        const UINT64 fv = frames[currentBackBufferIndex].fenceValue;
        if (lastSignaledFenceValue == 0)
        {
            if (!s_LoggedSkipFenceCorruptionCheck_Once)
            {
                s_LoggedSkipFenceCorruptionCheck_Once = true;
                Logger::Log(LogLevel::Debug,
                    std::format("Skipping fence corruption check (no signal yet) | bb={} frameFence={} lastSignaled={}",
                        currentBackBufferIndex, fv, lastSignaledFenceValue),
                    "[DX12]");
            }
        }
        else if (fv > lastSignaledFenceValue)
        {
            NotifyBlackFlameEngineEvent(EngineEventType::FenceSyncIssue);
            Logger::Log(LogLevel::Error, std::format(
                "🚨 Fence state corruption detected | bb={} frameFence={} lastSignaled={} ",
                currentBackBufferIndex, fv, lastSignaledFenceValue));
            HandleDeviceLost(hWnd);
            return;
        }
    }

    // ==========================
    // Guard: core DX12 objects must exist
    // ==========================
    if (!device || !commandQueue || !fence || !swapChain)
    {
        Logger::Log(LogLevel::Error, "❌ BeginFrame: missing DX12 core objects (device/queue/fence/swapchain). ", "[DX12]");
        HandleDeviceLost(hWnd);
        return;
    }

    // ==========================
    // Sync GPU for current backbuffer
    // ==========================
    currentBackBufferIndex = swapChain->GetCurrentBackBufferIndex();

#ifndef NDEBUG
    // Throttled frame lifecycle validation log.
    static std::chrono::steady_clock::time_point s_FrameDiagLast = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - s_FrameDiagLast >= std::chrono::milliseconds(1000))
    {
        s_FrameDiagLast = now;
        const UINT64 wantFence = (currentBackBufferIndex < NUM_BACK_BUFFERS) ? frames[currentBackBufferIndex].fenceValue : 0;
        const UINT64 completedFence = fence->GetCompletedValue();
        Logger::Log(LogLevel::Debug, std::format(
            "[FrameDiag] BeginFrame bb={} waitForFence={} completedFence={} lastSignaled={}",
            currentBackBufferIndex, wantFence, completedFence, lastSignaledFenceValue));
    }
#endif

#ifndef NDEBUG
    // Phase 1B drift detector: per-buffer fence stamps must never exceed the last signaled fence.
    // Guard: skip until we have actually signaled at least once (Frame 0/1 bring-up).
    if (currentBackBufferIndex < NUM_BACK_BUFFERS)
    {
        const UINT64 fv = frames[currentBackBufferIndex].fenceValue;
        if (lastSignaledFenceValue != 0 && fv > lastSignaledFenceValue)
        {
            NotifyBlackFlameEngineEvent(EngineEventType::FenceSyncIssue);
            Logger::Log(LogLevel::Error, std::format(
                "🚨 Fence state corruption detected | bb={} frameFence={} lastSignaled={} ",
                currentBackBufferIndex, fv, lastSignaledFenceValue));
            HandleDeviceLost(hWnd);
            return;
        }
    }
#endif

    auto& fc = frames[currentBackBufferIndex];

    UINT64 fenceToWaitFor = fc.fenceValue;
    UINT64 completedValue = fence->GetCompletedValue();

    // ==========================
    // Detect dead device sentinel
    // ==========================
    if (completedValue == UINT64_MAX)
    {
        NotifyBlackFlameEngineEvent(EngineEventType::GPUCrash);
        Logger::Log(LogLevel::Error, std::format(
            "🚨 Fence->GetCompletedValue() == UINT64_MAX (device lost sentinel) on Present()",
            currentBackBufferIndex, fenceToWaitFor), "[DX12]");

        if (device)
        {
            const HRESULT removed = device->GetDeviceRemovedReason();
            Logger::Log(LogLevel::Error, std::format(
                "🚨 DeviceRemovedReason=0x{:08X}", (UINT)removed), "[DX12]");
        }

        HandleDeviceLost(hWnd);
        return;
    }

    if (completedValue < fenceToWaitFor)
    {
        Logger::Log(LogLevel::Debug, std::format(
            "⏳ Waiting on GPU | BackBuffer={} Fence={} (Completed={})",
            currentBackBufferIndex, fenceToWaitFor, completedValue));

        WaitForFenceValue(fenceToWaitFor);

        // Refresh for accurate diagnostics
        completedValue = fence->GetCompletedValue();

        // UINT64_MAX is the documented sentinel for device removal.
        if (completedValue == UINT64_MAX)
        {
            NotifyBlackFlameEngineEvent(EngineEventType::GPUCrash);
            Logger::Log(LogLevel::Error, std::format(
                "🚨 GPU wait aborted: Fence->GetCompletedValue()==UINT64_MAX after waiting | BackBuffer={} FenceToWaitFor={}",
                currentBackBufferIndex, fenceToWaitFor), "[DX12]");

            if (device)
            {
                const HRESULT removed = device->GetDeviceRemovedReason();
                Logger::Log(LogLevel::Error, std::format(
                    "🚨 DeviceRemovedReason=0x{:08X}", (UINT)removed), "[DX12]");
            }

            HandleDeviceLost(hWnd);
            return;
        }

        Logger::Log(LogLevel::Debug, std::format(
            "✅ GPU wait complete | BackBuffer={} Fence={} (Completed now={})",
            currentBackBufferIndex, fenceToWaitFor, completedValue));
    }
    else
    {
        Logger::Log(LogLevel::Debug, std::format(
            "✅ No GPU wait needed | BackBuffer={} Fence={} (Completed={})",
            currentBackBufferIndex, fenceToWaitFor, completedValue));
    }

    // ==========================
    // Reset command allocator + list
    // ==========================
#ifndef NDEBUG
    // Guard against future regressions (resetting allocator while still in-flight).
    if (fence->GetCompletedValue() < fc.fenceValue)
    {
        NotifyBlackFlameEngineEvent(EngineEventType::AllocatorResetWarning);
        Logger::Log(LogLevel::Error, std::format(
            "🚨 FrameContext allocator reset while GPU in-flight | bb={} fence={} completed={} ",
            currentBackBufferIndex, fc.fenceValue, fence->GetCompletedValue()));
        HandleDeviceLost(hWnd);
        return;
    }
#endif

    if (!fc.allocator)
    {
        NotifyBlackFlameEngineEvent(EngineEventType::AllocatorResetWarning);
        Logger::Log(LogLevel::Error, std::format("❌ BeginFrame(): frames[{}].allocator is NULL", currentBackBufferIndex));
        HandleDeviceLost(hWnd);
        return;
    }

    HRESULT hr = fc.allocator->Reset();
    if (FAILED(hr))
    {
        NotifyBlackFlameEngineEvent(EngineEventType::AllocatorResetWarning);
        Logger::Log(LogLevel::Error,
            std::format("❌ Failed to reset allocator[{}] HR=0x{:08X}",
                currentBackBufferIndex, (UINT)hr));
        HandleDeviceLost(hWnd);
        return;
    }

    hr = commandList->Reset(fc.allocator.Get(), nullptr);
    if (FAILED(hr))
    {
        NotifyBlackFlameEngineEvent(EngineEventType::AllocatorResetWarning);
        Logger::Log(LogLevel::Error,
            std::format("❌ Failed to reset command list HR=0x{:08X}", (UINT)hr));
        HandleDeviceLost(hWnd);
        return;
    }

    if (diagnosticText.IsInitialized() && !diagnosticText.IsInitializedFor(device.Get()))
    {
        FlushGPU();
        diagnosticText.Release();
        diagnosticTextEnabled = false;
        diagnosticWorldTextEnabled = false;
        diagnosticTextInitializationRequested = false;
        diagnosticTextInitializationAutomatic = false;
        diagnosticTextInitializedAutomatically = false;
        diagnosticTextInitializationFailed = false;
    }

    if (!diagnosticText.IsInitializedFor(device.Get()) && !diagnosticTextInitializationRequested &&
        !diagnosticTextInitializationFailed && HasRenderableWorldLabels())
    {
        diagnosticTextInitializationRequested = true;
        diagnosticTextInitializationAutomatic = true;
    }

    if (diagnosticTextInitializationRequested)
    {
        const bool automaticInitialization = diagnosticTextInitializationAutomatic;
        diagnosticTextInitializationRequested = false;
        diagnosticTextInitializationAutomatic = false;
        const bool initialized = diagnosticText.Initialize(device.Get(), "Assets/Fonts/Roboto-Medium.ttf", 32.0f);
        if (!automaticInitialization)
        {
            diagnosticTextEnabled = false;
            diagnosticWorldTextEnabled = false;
        }
        if (initialized && !automaticInitialization)
            diagnosticText.SetWorldText("WORLD TEXT TEST", { 0.35f, 0.90f, 1.0f, 1.0f });
        if (!initialized)
        {
            diagnosticTextInitializationFailed = true;
            Logger::Log(LogLevel::Error,
                std::format("{} text-renderer initialization failed: {}",
                    automaticInitialization ? "Automatic world-label" : "Manual diagnostics",
                    diagnosticText.GetLastError()), "TextRenderer");
        }
        else
        {
            diagnosticTextInitializationFailed = false;
            diagnosticTextInitializedAutomatically = automaticInitialization;
            Logger::Log(LogLevel::Info,
                automaticInitialization ? "World-label text renderer initialized automatically." : "Diagnostic text renderer initialized manually.",
                "TextRenderer");
        }
    }
    // The current back-buffer fence was waited before this point; prepare both viewport allocations here so neither render pass grows buffers.
    if (diagnosticText.IsInitializedFor(device.Get()))
        PrepareWorldLabels();
    if (diagnosticText.IsInitializedFor(device.Get()) && !diagnosticText.Prepare(currentBackBufferIndex))
        Logger::Log(LogLevel::Error, diagnosticText.GetLastError(), "TextRenderer");

    commandListOpen = true;

    // PIX: frame scope marker
    PIXBeginEvent(commandList.Get(), 0, "Frame");

    // GPU timing: write begin timestamp as early as possible in the frame command list.
    if (timestampQueryHeap)
    {
        commandList->EndQuery(timestampQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        gpuTimingQueryIssued = true;
    }

    // ==========================
    // Descriptor heap binding
    // ==========================
    ID3D12DescriptorHeap* srvHeap = ImGui_ImplDX12_GetSrvHeap();
    if (!srvHeap)
        srvHeap = imguiHeap.Get();

    ID3D12DescriptorHeap* heaps[] = { srvHeap };
    commandList->SetDescriptorHeaps(_countof(heaps), heaps);

    // ==========================
    // ImGui new frame
    // ==========================
    ImGui_ImplDX12_NewFrame();

    // One-time font upload, deferred until a valid command list is recording.
    // Must happen after allocator+command list reset and SRV heap binding.
    if (g_ImGuiFontsNeedUpload)
    {
        Logger::Log(LogLevel::Info, "[FontDiag] Uploading ImGui font texture on first frame", "[ImGui]");
        if (ImGui_ImplDX12_CreateFontsTexture(device.Get(), commandList.Get()))
        {
            g_ImGuiFontsNeedUpload = false;
        }
        else
        {
            Logger::Log(LogLevel::Error, "[FontDiag] Failed to upload ImGui font texture on first frame", "[ImGui]");
        }
    }

    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    Logger::Log(LogLevel::Debug, "🆕 ImGui New Frame Started", "[ImGui]");

    // Ensure most UI stays in the main OS viewport unless explicitly moved.
    // (Prevents accidental extra platform windows for small tool/overlay windows)
    ImGui::GetIO().ConfigViewportsNoAutoMerge = true;

    // ---- Splash FIRST ----
    SplashScreen::Update((float)ImGui::GetIO().DeltaTime);

    if (!SplashScreen::IsFinished())
    {
        ScopedGpuEvent splashEv(commandList.Get(), "Splash");
#ifndef NDEBUG
        // Ensure the splash texture is uploaded only if allowed.
        // This is the highest-risk path (upload + SRV allocation) when isolating DEVICE_HUNG.
        if (!g_r_skipSplashUpload)
            SplashScreen::EnsureGPUTexture();
#endif

        // Render ONLY the splash while booting.
        // This avoids editor chrome (dockspace/menu/toolbar) appearing behind it.
        SplashScreen::Render();
    }
    else
    {
        // ---- Editor UI (immutable order) ----
        UI::DrawEditorShell();
    }

    frameStarted = true;
    ImGuiFrameStarted = true;
}

//==============================
// End Frame Function
//=================================
// Completes recording for the current frame, submits the command list, and
// signals/stamps its fence value. The allocator must not be reset again until
// BeginFrame observes that fence as completed. This function leaves Present to
// the engine-owned Present call and closes the command-list recording phase.
void Graphics::EndFrame(HWND hWnd)
{
    (void)hWnd;

    // Always allow ImGui frame to start fresh next tick.
    ImGuiFrameStarted = false;

    if (!commandListOpen)
    {
        Logger::Log(LogLevel::Error, "❌ EndFrame() called with closed command list.", "[Core]");
        frameStarted = false;
        return;
    }

    if (!commandList || !commandQueue || !fence)
    {
        Logger::Log(LogLevel::Error, "❌ EndFrame(): missing commandList/commandQueue/fence.", "[DX12]");
        commandListOpen = false;
        frameStarted = false;
        return;
    }

    // GPU timing: write end timestamp + resolve into readback buffer.
    if (timestampQueryHeap && timestampReadbackBuffer && gpuTimestampFrequency != 0 && gpuTimingQueryIssued)
    {
        commandList->EndQuery(timestampQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        commandList->ResolveQueryData(
            timestampQueryHeap.Get(),
            D3D12_QUERY_TYPE_TIMESTAMP,
            0,
            TimestampCount,
            timestampReadbackBuffer.Get(),
            0);
        gpuTimingDataReady = true;
        gpuTimingQueryIssued = false;
    }

    // PIX: end frame scope marker (must be recorded before Close)
    PIXEndEvent(commandList.Get());

    const HRESULT hrClose = commandList->Close();
    if (FAILED(hrClose))
    {
        Logger::Log(LogLevel::Error, std::format("❌ EndFrame(): commandList->Close failed HR=0x{:08X}", (UINT)hrClose), "[DX12]");
        commandListOpen = false;
        frameStarted = false;
        return;
    }

    ID3D12CommandList* lists[] = { commandList.Get() };
    commandQueue->ExecuteCommandLists(1, lists);

#ifndef NDEBUG
    // Optional tripwire: prove a hang occurred in submitted GPU work *before* Present().
    // This does not change engine semantics (still signals/stamps the real per-frame fence below);
    // it adds an extra signal+wait to localize the crash.
    if (g_r_postExecuteFenceWait && fence)
    {
        if (!fenceEvent)
            fenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);

        const UINT64 tripValue = ++fenceValue;
        const HRESULT hrTrip = commandQueue->Signal(fence.Get(), tripValue);
        if (SUCCEEDED(hrTrip))
        {
            (void)fence->SetEventOnCompletion(tripValue, fenceEvent);
            const DWORD waitRes = WaitForSingleObject(fenceEvent, 2000);
            if (waitRes == WAIT_TIMEOUT)
            {
                Logger::Log(LogLevel::Error, "[Tripwire] GPU did not complete within 2000ms after ExecuteCommandLists (hung before Present)", "[DX12]");
            }
        }
    }
#endif

    // Signal and stamp fence for the current backbuffer.
    const UINT64 signalValue = ++fenceValue;

    const HRESULT hrSignal = commandQueue->Signal(fence.Get(), signalValue);
    if (FAILED(hrSignal))
    {
        NotifyBlackFlameEngineEvent(EngineEventType::FenceSyncIssue);
        Logger::Log(LogLevel::Error, std::format("❌ EndFrame(): commandQueue->Signal failed HR=0x{:08X}", (UINT)hrSignal), "[DX12]");
    }
    else
    {
        lastSignaledFenceValue = signalValue;

#ifndef NDEBUG
        static bool s_loggedFirstUploadSignal = false;
        if (!s_loggedFirstUploadSignal)
        {
            s_loggedFirstUploadSignal = true;
            Logger::Log(LogLevel::Debug, std::format(
                "[DX12] First fence signal | bb={} value={}",
                currentBackBufferIndex, signalValue));
        }
#endif

        if (currentBackBufferIndex < NUM_BACK_BUFFERS)
            frames[currentBackBufferIndex].fenceValue = signalValue;

#ifndef NDEBUG
        // Throttled frame lifecycle validation log.
        static std::chrono::steady_clock::time_point s_endDiag_last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - s_endDiag_last >= std::chrono::milliseconds(1000))
        {
            s_endDiag_last = now;
            Logger::Log(LogLevel::Debug, std::format(
                "[FrameDiag] EndFrame bb={} signaledFence={} lastSignaled={}",
                currentBackBufferIndex, signalValue, lastSignaledFenceValue));
        }
#endif
    }

    commandListOpen = false;
    frameStarted = false;
}

//===============================================================================//
// Present Function                                                              //
//===============================================================================//
// Presents the already submitted swap-chain frame exactly once.
// VSync and tearing determine Present flags. A failed Present is diagnosed for
// device removal/DRED data and can enter HandleDeviceLost; successful Present
// marks the first-present gate used by deferred resize and font operations.
void Graphics::Present(HWND hWnd)
{
    (void)hWnd;

    if (commandListOpen)
    {
        Logger::Log(LogLevel::Error, "❌ Present() called while command list is still open.", "[DX12]");
        return;
    }

    if (g_PresentedThisFrame)
    {
        Logger::Log(LogLevel::Error, "❌ Present() called more than once in a single frame.", "[DX12]");
        return;
    }

    if (!swapChain)
    {
        Logger::Log(LogLevel::Error, "❌ Present() called with null swapChain.", "[DX12]");
        return;
    }

#ifndef NDEBUG
    // Throttled frame lifecycle validation log.
    static std::chrono::steady_clock::time_point s_PresentDiagLast = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (fence && now - s_PresentDiagLast >= std::chrono::milliseconds(1000))
    {
        s_PresentDiagLast = now;
        const UINT64 completedFence = fence->GetCompletedValue();
        Logger::Log(LogLevel::Debug, std::format(
            "[FrameDiag] Present bb={} completedFence={} lastSignaled={} ",
            currentBackBufferIndex, completedFence, lastSignaledFenceValue));
    }
#endif

    const UINT syncInterval = vsyncEnabled ? 1u : 0u;
    const UINT presentFlags = (!vsyncEnabled && allowTearing) ? DXGI_PRESENT_ALLOW_TEARING : 0u;

    const HRESULT hr = swapChain->Present(syncInterval, presentFlags);
    if (FAILED(hr))
    {
        Logger::Log(LogLevel::Error, std::format("❌ Present failed HR=0x{:08X}", (UINT)hr), "[DX12]");

#ifndef NDEBUG
        DX12_DumpInfoQueue(device.Get(), "Present() failed");
#endif

        // Engine Debug Layer: capture device removal reason and DRED data when present fails.
        if (device)
        {
            const HRESULT removed = device->GetDeviceRemovedReason();
            if (removed != S_OK)
            {
                Logger::Log(LogLevel::Error, std::format(
                    "🚨 DeviceRemovedReason=0x{:08X}", (UINT)removed), "[DX12]");

                Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
                if (SUCCEEDED(device.As(&dred)) && dred)
                {
                    auto HrMeaning = [](HRESULT h) -> const char*
                        {
                            switch ((UINT)h)
                            {
                            case (UINT)S_OK: return "S_OK";
                            case (UINT)DXGI_ERROR_UNSUPPORTED: return "DXGI_ERROR_UNSUPPORTED";
                            case (UINT)DXGI_ERROR_DEVICE_HUNG: return "DXGI_ERROR_DEVICE_HUNG";
                            case (UINT)DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
                            case (UINT)DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
                            case (UINT)DXGI_ERROR_INVALID_CALL: return "DXGI_ERROR_INVALID_CALL";
                            case (UINT)E_INVALIDARG: return "E_INVALIDARG";
                            case (UINT)E_OUTOFMEMORY: return "E_OUTOFMEMORY";
                            default: return "(unknown)";
                            }
                        };

                    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 bc{};
                    D3D12_DRED_PAGE_FAULT_OUTPUT1 pf{};
                    const HRESULT hrDred = dred->GetAutoBreadcrumbsOutput1(&bc);
                    const HRESULT hrPf = dred->GetPageFaultAllocationOutput1(&pf);

                    Logger::Log(LogLevel::Error, std::format(
                        "[DRED] GetAutoBreadcrumbsOutput1 HR=0x{:08X} ({}) GetPageFaultAllocationOutput1 HR=0x{:08X} ({})",
                        (UINT)hrDred, HrMeaning(hrDred),
                        (UINT)hrPf, HrMeaning(hrPf)), "[DX12]");

                    if (FAILED(hrDred))
                    {
                        Logger::Log(LogLevel::Error, std::format(
                            "[DRED] AutoBreadcrumbs unavailable (HRESULT=0x{:08X} {})",
                            (UINT)hrDred, HrMeaning(hrDred)), "[DX12]");
                    }

                    if (FAILED(hrPf))
                    {
                        Logger::Log(LogLevel::Error, std::format(
                            "[DRED] PageFault info unavailable (HRESULT=0x{:08X} {})",
                            (UINT)hrPf, HrMeaning(hrPf)), "[DX12]");
                    }

                    if (SUCCEEDED(hrDred) && bc.pHeadAutoBreadcrumbNode)
                    {
                        const auto* node = bc.pHeadAutoBreadcrumbNode;
                        const char* name = node->pCommandListDebugNameA ? node->pCommandListDebugNameA : "<unnamed>";
                        Logger::Log(LogLevel::Error, std::format(
                            "[DRED] Breadcrumb head | CL='{}' lastOp={} ",
                            name,
                            (UINT)(node->BreadcrumbCount > 0 ? node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0 : 0)), "[DX12]");
                    }

                    if (SUCCEEDED(hrPf) && pf.PageFaultVA != 0)
                    {
                        Logger::Log(LogLevel::Error, std::format(
                            "[DRED] PageFaultVA=0x{:X}", (UINT64)pf.PageFaultVA), "[DX12]");
                    }
                }
            }
        }

        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
        {
            // Reset frame lifecycle gates so the next initialization starts from a clean bring-up state.
            hasPresentedOnce = false;
            loggedDeferredResizeBeforeFirstPresent = false;
            loggedDeferredFontBeforeFirstPresent = false;
            pendingResize = false;
            pendingSceneRTResize = false;
            g_PresentedThisFrame = false;

            HandleDeviceLost(hWnd);
        }
        return;
    }

    hasPresentedOnce = true;
    g_PresentedThisFrame = true;

    m_FrameActive = false;
}

// Scene RT clear color presets (Phase 4A)
namespace
{
    enum class SceneClearPreset : uint8_t
    {
        EngineNeutral = 0,
        TrueNeutral,
        VoidReaper,
        Count
    };

    static SceneClearPreset g_SceneClearPreset = SceneClearPreset::EngineNeutral;
}

// Returns the active scene clear-color preset. The returned pointer refers to
// immutable function-local storage and remains valid for the process lifetime.
static const float* GetSceneClearColorRGBA()
{
    static const float kEngineNeutral[4] = { 0.07f, 0.09f, 0.13f, 1.0f };
    static const float kTrueNeutral[4] = { 0.08f, 0.08f, 0.08f, 1.0f };
    static const float kVoidReaper[4] = { 0.02f, 0.02f, 0.05f, 1.0f };

    switch (g_SceneClearPreset)
    {
    case SceneClearPreset::TrueNeutral: return kTrueNeutral;
    case SceneClearPreset::VoidReaper:  return kVoidReaper;
    case SceneClearPreset::EngineNeutral:
    default: return kEngineNeutral;
    }
}

// Advances the diagnostic scene clear-color preset cyclically.
static void AdvanceSceneClearPreset()
{
    const uint8_t next = (uint8_t(g_SceneClearPreset) + 1u) % uint8_t(SceneClearPreset::Count);
    g_SceneClearPreset = static_cast<SceneClearPreset>(next);
}

// Phase 3D helpers
namespace
{
    // Converts a resize-source enum to a stable diagnostic label.
    static const char* ResizeSourceToString(ResizeSource s)
    {
        switch (s)
        {
        case ResizeSource::Window: return "Window";
        case ResizeSource::DPI: return "DPI";
        case ResizeSource::User: return "User";
        case ResizeSource::Engine: return "Engine";
        case ResizeSource::Unknown:
        default: return "Unknown";
        }
    }

    // Returns true at most once per interval and updates the diagnostic timer.
    static bool Resize_ShouldLog(std::chrono::milliseconds interval = std::chrono::milliseconds(250))
    {
        static auto last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - last >= interval)
        {
            last = now;
            return true;
        }
        return false;
    }
}

//====================================
// Get Device Function
//====================================
// Returns the non-owning device pointer currently owned by Graphics.
ID3D12Device* Graphics::GetDevice() const
{
    return device.Get();
}

//====================================
// Get ImGui SRV Heap Function
//====================================
// Returns the non-owning shader-visible CBV/SRV/UAV heap shared with ImGui and
// engine-owned SRV users. The heap remains owned by Graphics.
ID3D12DescriptorHeap* Graphics::GetImGuiSrvHeap() const
{
    return imguiHeap.Get();
}

// Allocates one shared SRV slot and returns its CPU handle for legacy callers.
// The paired GPU handle is allocated at the same index by AllocateSRVPair.
D3D12_CPU_DESCRIPTOR_HANDLE Graphics::AllocateSRV()
{
    return AllocateSRVPair().cpu;
}

// Returns a CPU/GPU handle pair from the monotonic shared SRV allocator.
// Slots begin after fixed engine/ImGui entries and are not recycled while live
// resources may reference them. An empty allocation indicates missing device/
// heap state or allocator exhaustion.
DescriptorAllocation Graphics::AllocateSRVPair()
{
    static DescriptorAllocator allocator;
    static ID3D12DescriptorHeap* initializedHeap = nullptr;

    auto& gfx = Graphics::GetInstance();
    ID3D12DescriptorHeap* heap = gfx.GetImGuiSrvHeap();
    ID3D12Device* device = gfx.GetDevice();
    if (!heap || !device)
    {
        allocator.Reset();
        initializedHeap = nullptr;
        return {};
    }

    if (initializedHeap != heap)
    {
        if (!allocator.Initialize(device, heap, 4))
        {
            Logger::Log(LogLevel::Error, "[DX12] Failed to initialize shared SRV descriptor allocator.", "[DX12]");
            initializedHeap = nullptr;
            return {};
        }
        initializedHeap = heap;
        Logger::Log(LogLevel::Info, std::format(
            "[DX12] Shared SRV allocator initialized: first={} capacity={}",
            allocator.GetFirstIndex(), allocator.GetCapacity()), "[DX12]");
    }

    const DescriptorAllocation allocation = allocator.Allocate();
    if (!allocation)
        Logger::Log(LogLevel::Error, "[DX12] Shared SRV descriptor allocator exhausted.", "[DX12]");
    return allocation;
}

//===============================================
// Implementation of per-frame constant buffer helpers
//===============================================

// GPU buffer allocation:   256B aligned, based on requested size.
namespace
{
    // Rounds a constant-buffer allocation up to the D3D12-required 256-byte
    // alignment without changing the caller's requested payload size.
    static size_t Align256Size(size_t size)
    {
        return (size + 255u) & ~size_t(255u);
    }
}

// Allocates a slice from the persistently mapped per-frame upload buffer.
// Returns both the CPU address used to write constants and the corresponding
// GPU virtual address. The buffer must have been created by Initialize, and
// the caller must remain within the current frame's capacity.
Graphics::CBAllocation Graphics::AllocateFrameCB(size_t size)
{
    size = Align256Size(size);

#ifdef _DEBUG
    if (!m_FrameCB || !m_FrameCBMapped)
    {
        OutputDebugStringA("❌ AllocateFrameCB called but FrameCB is not initialized/mapped.\n");
        __debugbreak();
    }
    if (m_FrameCBOffset + size > m_FrameCBSize)
    {
        OutputDebugStringA("❌ FrameCB overflow\n");
               __debugbreak();
    }
#endif

    CBAllocation alloc;
    alloc.CpuPtr = m_FrameCBMapped + m_FrameCBOffset;
    alloc.GpuAddress = m_FrameCB->GetGPUVirtualAddress() + m_FrameCBOffset;

    m_FrameCBOffset += size;
    return alloc;
}

// Writes material constants into the current frame upload buffer and binds the
// material's texture SRVs, falling back to the built-in white/normal textures.
// The command list must be recording; the material pointer is read-only and is
// not owned or retained by Graphics.
void Graphics::BindMaterial(Material* material)
{
    if (!commandList)
        return;

    MaterialCB materialContract{};
    if (material)
    {
        materialContract.SetBaseColor(material->baseColor);
        materialContract.SetMetallic(material->metallic);
        materialContract.SetRoughness(material->roughness);
        materialContract.SetUseAlbedoTexture(material->albedo != nullptr);
        materialContract.SetUseNormalTexture(material->normal != nullptr);
        materialContract.SetUseMetallicTexture(material->metallicMap != nullptr);
        materialContract.SetUseRoughnessTexture(material->roughnessMap != nullptr);
    }
    materialContract.SetFlipNormalGreen(flipNormalGreenChannel);

    const auto alloc = AllocateFrameCB(sizeof(MaterialCB));
    std::memcpy(alloc.CpuPtr, &materialContract, sizeof(materialContract));
    commandList->SetGraphicsRootConstantBufferView(SceneRootParamMaterialCB, alloc.GpuAddress);

    TextureManager& textureManager = TextureManager::GetInstance();

    Texture* boundAlbedo = (material && material->albedo) ? material->albedo : textureManager.GetWhiteTexture();
    if (boundAlbedo && boundAlbedo->srvGPU.ptr != 0)
        commandList->SetGraphicsRootDescriptorTable(SceneRootParamMaterialAlbedoSRV, boundAlbedo->srvGPU);

    Texture* boundNormal = (material && material->normal) ? material->normal : textureManager.GetDefaultNormalTexture();
    if (boundNormal && boundNormal->srvGPU.ptr != 0)
        commandList->SetGraphicsRootDescriptorTable(SceneRootParamMaterialNormalSRV, boundNormal->srvGPU);

    Texture* boundMetallic = (material && material->metallicMap) ? material->metallicMap : textureManager.GetWhiteTexture();
    if (boundMetallic && boundMetallic->srvGPU.ptr != 0)
        commandList->SetGraphicsRootDescriptorTable(SceneRootParamMaterialMetallicSRV, boundMetallic->srvGPU);

    Texture* boundRoughness = (material && material->roughnessMap) ? material->roughnessMap : textureManager.GetWhiteTexture();
    if (boundRoughness && boundRoughness->srvGPU.ptr != 0)
        commandList->SetGraphicsRootDescriptorTable(SceneRootParamMaterialRoughnessSRV, boundRoughness->srvGPU);
}

// Returns the process-wide Graphics singleton, constructing it on first use.
Graphics& Graphics::GetInstance()
{
    static Graphics instance;
    return instance;
}

// Initializes ImGui's Win32/DX12 backends against Graphics-owned descriptor
// heaps and command interfaces. It creates the shader-visible SRV heap before
// backend initialization, reserves fixed font/engine slots, and performs a
// synchronized font upload when the dedicated upload context is available.
// Returns false on invalid window, device, heap, backend, or upload setup.
bool Graphics::InitializeImGui(HWND inHwnd)
{
    if (!inHwnd)
    {
        Logger::Log(LogLevel::Error, "❌ InitializeImGui: HWND is null.");
        return false;
    }

    hWnd = inHwnd;

    // ----------------------------------------------
    // 1) If already fully initialized, only publish
    // ----------------------------------------------
    if (ImGui::GetCurrentContext() && imguiPlatformInitialized && imguiInitialized)
    {
        if (!imguiDevice || !imguiSrvHeap)
        {
            if (!device || !imguiHeap)
            {
                Logger::Log(LogLevel::Error, "❌ InitializeImGui: cannot publish resources (device or ImGui heap is null).");
                return false;
            }

            CacheImGuiResources(device.Get(), imguiHeap.Get());
            OnImGuiReady();
        }

        return true;
    }

    // ----------------------------------------------
    // 2) Create context if needed
    // ----------------------------------------------
    if (!ImGui::GetCurrentContext())
    {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();

        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;

        // Keep multi-viewport off for now (engine currently runs single swapchain path).
        io.ConfigFlags &= ~ImGuiConfigFlags_ViewportsEnable;
        io.ConfigViewportsNoAutoMerge = true;
        io.ConfigViewportsNoTaskBarIcon = false;

        (void)BuildEditorFontAtlas(18.0f);
    }

    // ----------------------------------------------
    // 3) Init Win32 backend once
    // ----------------------------------------------
    if (!imguiPlatformInitialized)
    {
        if (!ImGui_ImplWin32_Init(inHwnd))
        {
            Logger::Log(LogLevel::Error, "❌ InitializeImGui: ImGui_ImplWin32_Init failed.");
            return false;
        }
        imguiPlatformInitialized = true;
    }

    // ----------------------------------------------
    // 4) Ensure engine-owned SRV heap exists BEFORE DX12 init
    // ----------------------------------------------
    if (!imguiHeap)
    {
        if (!device)
        {
            Logger::Log(LogLevel::Error, "❌ InitializeImGui: cannot create SRV heap (device is null).");
            return false;
        }

        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        desc.NumDescriptors = 2048;
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

        const HRESULT hr = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&imguiHeap));
        if (FAILED(hr) || !imguiHeap)
        {
            Logger::Log(LogLevel::Error, std::format("❌ InitializeImGui: CreateDescriptorHeap(SRV) failed HR=0x{:08X}", (UINT)hr));
            return false;
        }

        Logger::Log(LogLevel::Info, std::format(
            "✅ ImGui SRV heap created | Heap=0x{:X} CPUStart=0x{:X} GPUStart=0x{:X} Count={} ShaderVisible=true",
            (uintptr_t)imguiHeap.Get(),
            (uintptr_t)imguiHeap->GetCPUDescriptorHandleForHeapStart().ptr,
            (uintptr_t)imguiHeap->GetGPUDescriptorHandleForHeapStart().ptr,
            desc.NumDescriptors));
    }

    // Assert heap is valid before init.
    IM_ASSERT(imguiHeap.Get() != nullptr);

    // Allow other systems to locate the SRV heap.
    g_SRVHeap = imguiHeap.Get();

    // ----------------------------------------------
    // 5) Init DX12 backend once
    // ----------------------------------------------
    if (!imguiInitialized)
    {
        if (!device || !commandQueue)
        {
            Logger::Log(LogLevel::Error, "❌ InitializeImGui: cannot init DX12 backend (device or commandQueue is null).");
            return false;
        }

        // Pre-allocate a deterministic font SRV handle pair (slot 0) so the backend never starts with 0/0.
        const D3D12_CPU_DESCRIPTOR_HANDLE fontCpu = imguiHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE fontGpu = imguiHeap->GetGPUDescriptorHandleForHeapStart();

        Logger::Log(LogLevel::Info, std::format(
            "[FontDiag] Init font SRV reserved | CPU=0x{:X} GPU=0x{:X} (heapStart slot 0)",
            (uintptr_t)fontCpu.ptr, (uintptr_t)fontGpu.ptr));

        ImGui_ImplDX12_InitInfo info{};
        info.Device = device.Get();
        info.CommandQueue = commandQueue.Get();
        info.DxgiFactory = dxgiFactory.Get();
        info.SwapChain = swapChain.Get();
        info.NumFramesInFlight = IMGUI_NUM_FRAMES_IN_FLIGHT;
        info.RenderTargetFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

        // Provide engine-owned heaps.
        info.SrvDescriptorHeap = imguiHeap.Get();
        info.RTVDescriptorHeap = rtvHeap.Get();
        info.RTVDescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        // Wire allocator callbacks BEFORE init.
        info.SrvDescriptorAllocFn = ImGui_SrvDescriptorAlloc;
        info.SrvDescriptorFreeFn = ImGui_SrvDescriptorFree;

        // Provide deterministic font descriptors at init time.
        info.FontSrvCpuDescHandle = fontCpu;
        info.FontSrvGpuDescHandle = fontGpu;

        Logger::Log(LogLevel::Info, std::format(
            "ℹ️ ImGui_ImplDX12_InitInfo | SrvHeap=0x{:X} RTVHeap=0x{:X} FontCPU=0x{:X} FontGPU=0x{:X} AllocFn=0x{:X} FreeFn=0x{:X}",
            (uintptr_t)info.SrvDescriptorHeap,
            (uintptr_t)info.RTVDescriptorHeap,
            (uintptr_t)info.FontSrvCpuDescHandle.ptr,
            (uintptr_t)info.FontSrvGpuDescHandle.ptr,
            (uintptr_t)info.SrvDescriptorAllocFn,
            (uintptr_t)info.SrvDescriptorFreeFn));

        if (!ImGui_ImplDX12_Init(&info))
        {
            Logger::Log(LogLevel::Error, "❌ InitializeImGui: ImGui_ImplDX12_Init failed.");
            return false;
        }

        // Force backend device objects creation now (RootSignature/PSO) instead of lazily during the first draw.
        (void)ImGui_ImplDX12_CreateDeviceObjects();
        Logger::Log(LogLevel::Info, "[ImGuiDX12] Device objects pre-created during initialization", "[ImGui]");

        // Prefer uploading the font texture during initialization using the dedicated upload command list.
        // Keep the BeginFrame() path as a fallback.
        if (g_ImGuiFontsNeedUpload && device && commandQueue && fence && uploadAllocator && uploadCommandList)
        {
            HRESULT hr = uploadAllocator->Reset();
            if (SUCCEEDED(hr))
                hr = uploadCommandList->Reset(uploadAllocator.Get(), nullptr);

            if (SUCCEEDED(hr))
            {
                ID3D12DescriptorHeap* heaps[] = { imguiHeap.Get() };
                uploadCommandList->SetDescriptorHeaps(1, heaps);

                Logger::Log(LogLevel::Info, "[FontDiag] Uploading ImGui font texture during initialization", "[ImGui]");
                if (ImGui_ImplDX12_CreateFontsTexture(device.Get(), uploadCommandList.Get()))
                {
                    DX_CHECK(uploadCommandList->Close());
                    ID3D12CommandList* lists[] = { uploadCommandList.Get() };
                    commandQueue->ExecuteCommandLists(1, lists);

                    const UINT64 signalValue = ++fenceValue;
                    lastSignaledFenceValue = signalValue;
                    (void)commandQueue->Signal(fence.Get(), signalValue);
                    WaitForFenceValue(signalValue);

                    g_ImGuiFontsNeedUpload = false;
                    Logger::Log(LogLevel::Info, "[FontDiag] ImGui font texture uploaded during initialization", "[ImGui]");
                }
                else
                {
                    Logger::Log(LogLevel::Error, "[FontDiag] Failed to upload ImGui font texture during initialization", "[ImGui]");
                }
            }
            else
            {
                Logger::Log(LogLevel::Warning, std::format(
                    "[FontDiag] Skipping init font upload (upload CL reset failed HR=0x{:08X})", (UINT)hr), "[ImGui]");
            }
        }

        imguiInitialized = true;
    }

    // ----------------------------------------------
    // 6) Publish cached pointers only when valid
    // ----------------------------------------------
    if (!imguiReadyPublished || !imguiDevice || !imguiSrvHeap)
    {
        if (!device || !imguiHeap)
        {
            Logger::Log(LogLevel::Error, "❌ InitializeImGui: publishing blocked (device or heap is null).");
            return false;
        }

        CacheImGuiResources(device.Get(), imguiHeap.Get());
        OnImGuiReady();
        imguiReadyPublished = true;
    }

    // NOTE:
    // Do NOT upload fonts here. Font upload is owned by the normal frame lifecycle (BeginFrame -> backend NewFrame).

    return true;
}

// SRV allocator callbacks (custom ImGui DX12 backend signatures)
// Supplies ImGui with a paired CPU/GPU SRV allocation from Graphics' shared
// shader-visible heap. Invalid output pointers or allocator exhaustion produce
// zero handles; the heap remains owned by Graphics.
static void ImGui_SrvDescriptorAlloc(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* out_cpu_handle, D3D12_GPU_DESCRIPTOR_HANDLE* out_gpu_handle)
{
    if (!out_cpu_handle || !out_gpu_handle)
        return;

    *out_cpu_handle = {};
    *out_gpu_handle = {};

    (void)info;
    const DescriptorAllocation allocation = Graphics::AllocateSRVPair();
    if (!allocation)
        return;

    *out_cpu_handle = allocation.cpu;
    *out_gpu_handle = allocation.gpu;
}

// Receives ImGui descriptor-release callbacks. The current allocator is
// monotonic, so live slots are intentionally not recycled.
static void ImGui_SrvDescriptorFree(ImGui_ImplDX12_InitInfo* /*info*/, D3D12_CPU_DESCRIPTOR_HANDLE /*cpu_handle*/, D3D12_GPU_DESCRIPTOR_HANDLE /*gpu_handle*/)
{
    // No-op: descriptor slots are currently monotonically allocated.
}

// Caches non-owning device and SRV-heap pointers for backend consumers.
// Both objects must outlive the cached pointers; Graphics retains ownership.
void Graphics::CacheImGuiResources(ID3D12Device* inDevice, ID3D12DescriptorHeap* inHeap)
{
    if (!inDevice || !inHeap)
    {
        Logger::Log(LogLevel::Error, "❌ CacheImGuiResources called with null ImGui device or heap!");
        return;
    }

    imguiDevice = inDevice;
    imguiSrvHeap = inHeap;
}

// Publishes that the ImGui backend resources are ready without starting a
// frame. This ordering keeps frame ownership in BeginFrame.
void Graphics::OnImGuiReady()
{
    // Mark readiness for any systems that poll the backend.
    // This function intentionally does not call ImGui::NewFrame or backend NewFrame.
    imguiReadyPublished = true;
}

// ========================================
// Setup ImGui Fonts and Scaling
// ========================================
// Updates ImGui's global font scale from the window DPI once per scale value.
// It changes CPU-side ImGui state only; rebuilding/uploading the atlas is a
// separate deferred operation.
void Graphics::SetupImGuiFontsAndScaling(HWND inHwnd)
{
    if (!inHwnd)
        return;

    if (!ImGui::GetCurrentContext())
        return;

    const UINT dpi = GetDpiForWindow(inHwnd);
    const float scale = (dpi > 0) ? (float)dpi / 96.0f : 1.0f;

    static float s_lastScale = -1.0f;
    if (fabsf(s_lastScale - scale) < 1e-6f)
        return;

    ImGuiIO& io = ImGui::GetIO();
    io.FontGlobalScale = scale;

    s_lastScale = scale;
}

// Reload ImGui font texture atlas (safe version)
// Requests an ImGui font-atlas rebuild using the supplied pixel-size value.
// The implementation defers unsafe requests until after the first Present and
// outside an active command list/frame.
void Graphics::ReloadImGuiFont(float dpiScale)
{
    ReloadImGuiFontImpl(dpiScale, "<unknown>", 0);
}

// Rebuilds the ImGui font atlas and uploads it through the backend at a safe
// frame boundary. The upload command list and SRV heap must remain valid until
// the backend's submitted work is fenced; this function rejects mid-frame
// calls and does not take ownership of caller metadata.
void Graphics::ReloadImGuiFontImpl(float dpiScale, const char* callerFile, int callerLine)
{
    Logger::Log(LogLevel::Info, std::format(
        "[FontDiag] ReloadImGuiFont requested size={:.3f} frame={} hasPresentedOnce={} commandListOpen={} frameStarted={} ImGuiFrameStarted={} caller={}:{}",
        dpiScale,
        (unsigned)ImGui::GetFrameCount(),
        hasPresentedOnce ? "true" : "false",
        commandListOpen ? "true" : "false",
        frameStarted ? "true" : "false",
        ImGuiFrameStarted ? "true" : "false",
        callerFile ? callerFile : "<null>",
        callerLine));

    // Hard gate: never mutate fonts before first Present.
    if (!hasPresentedOnce)
    {
        pendingFontReload = true;
        pendingFontPixelSize = dpiScale;

        if (!loggedDeferredFontBeforeFirstPresent)
        {
            loggedDeferredFontBeforeFirstPresent = true;
            Logger::Log(LogLevel::Info, "[FontDiag] ReloadImGuiFont deferred — waiting for first Present");
        }
        return;
    }

    if (commandListOpen || frameStarted || ImGuiFrameStarted)
    {
        Logger::Log(LogLevel::Error, "❌ ReloadImGuiFont() called mid-frame. Ignoring.");
        return;
    }

    if (!device || !imguiHeap)
    {
        Logger::Log(LogLevel::Error, "❌ ReloadImGuiFont() missing device or imguiHeap.");
        return;
    }

    dpiScale = (std::max)(0.5f, dpiScale);

    ImGuiIO& io = ImGui::GetIO();
    if (!io.Fonts)
        return;

    // Clear then rebuild deterministically.
    io.Fonts->Clear();

    // Treat param as a pixel size (UI calls pass 14/16/18/20).
    const float sizePx = dpiScale;
    if (!BuildEditorFontAtlas(sizePx))
    {
        Logger::Log(LogLevel::Error, "🚨 ReloadImGuiFont() failed: editor font atlas build failed.");
        return;
    }

#ifndef NDEBUG
    if (!io.Fonts->IsBuilt())
    {
        Logger::Log(LogLevel::Error,
            "🚨 ReloadImGuiFont() failed: Fonts atlas not built after Build().");
        return;
    }
#endif

    // Upload to GPU using the backend helper.
    // Use the engine's dedicated upload command list if available and idle.
    ID3D12GraphicsCommandList* uploadCL = nullptr;
    if (uploadCommandList)
        uploadCL = uploadCommandList.Get();
    else if (commandList)
        uploadCL = commandList.Get();

    if (!uploadCL)
    {
        Logger::Log(LogLevel::Error, "❌ ReloadImGuiFont() no command list available for font upload.");
        return;
    }

    // Ensure SRV heap is bound for the upload operations.
    {
        ID3D12DescriptorHeap* heaps[] = { imguiHeap.Get() };
        uploadCL->SetDescriptorHeaps(1, heaps);
    }

    if (!ImGui_ImplDX12_CreateFontsTexture(device.Get(), uploadCL))
    {
        Logger::Log(LogLevel::Error, "❌ ReloadImGuiFont() failed to upload font texture.");
        return;
    }

#ifndef NDEBUG
    if (!io.Fonts->IsBuilt() || io.Fonts->TexID == 0)
    {
        Logger::Log(LogLevel::Error,
            "🚨 [FontDiag] Font upload completed but TexID is null or atlas not built");
    }
#endif

    CacheImGuiResources(device.Get(), imguiHeap.Get());
    OnImGuiReady();

    fontUploaded = true;

    Logger::Log(LogLevel::Info, std::format("✅ ReloadImGuiFont() completed (sizePx={:.1f})", sizePx));
}

// Creates or replaces the Scene View color/depth targets and their RTV/DSV/SRV
// descriptors. Old resources are queued for fence-based deferred release;
// newly created color resources start in PIXEL_SHADER_RESOURCE state so the UI
// can sample them after the scene pass transitions them back from rendering.
void Graphics::EnsureSceneRenderTarget(UINT width, UINT height)
{
    if (!device)
        return;

    width = (std::max)(1u, width);
    height = (std::max)(1u, height);

    if (sceneRenderTarget && sceneRtvHeap && sceneSrvCpu.ptr != 0 && sceneSrvGpu.ptr != 0 &&
        sceneRTWidth == width && sceneRTHeight == height)
        return;

    // Release old resources safely.
    EnqueueDeferredRelease(sceneRenderTarget);
    EnqueueDeferredRelease(sceneDepth);
    sceneRtvHeap.Reset();
    sceneDsvHeap.Reset();

    sceneRTWidth = width;
    sceneRTHeight = height;

    // ---------------------------------------------------------------------------------
    // Create scene color target
    // ---------------------------------------------------------------------------------
    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        const float* sceneClearColor = GetSceneClearColorRGBA();
        D3D12_CLEAR_VALUE clear{};
        clear.Format = desc.Format;
        clear.Color[0] = sceneClearColor[0];
        clear.Color[1] = sceneClearColor[1];
        clear.Color[2] = sceneClearColor[2];
        clear.Color[3] = sceneClearColor[3];

        CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_DEFAULT);
        const HRESULT hr = device->CreateCommittedResource(
            &heapProps,
            D3D12_HEAP_FLAG_NONE,
            &desc,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            &clear,
            IID_PPV_ARGS(&sceneRenderTarget));

        if (FAILED(hr) || !sceneRenderTarget)
        {
            Logger::Log(LogLevel::Error, std::format("❌ EnsureSceneRenderTarget: failed to create scene RT HR=0x{:08X}", (UINT)hr));
            sceneRTWidth = sceneRTHeight = 0;
            return;
        }

        sceneRTState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }

    // ---------------------------------------------------------------------------------
    // Create RTV heap + RTV
    // ---------------------------------------------------------------------------------
    {
        D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
        rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvDesc.NumDescriptors = 1;
        rtvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

        const HRESULT hr = device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&sceneRtvHeap));
        if (FAILED(hr) || !sceneRtvHeap)
        {
            Logger::Log(LogLevel::Error, std::format("❌ EnsureSceneRenderTarget: failed to create scene RTV heap HR=0x{:08X}", (UINT)hr));
            sceneRTWidth = sceneRTHeight = 0;
            sceneRenderTarget.Reset();
            return;
        }

        sceneRtvHandle = sceneRtvHeap->GetCPUDescriptorHandleForHeapStart();
        device->CreateRenderTargetView(sceneRenderTarget.Get(), nullptr, sceneRtvHandle);
    }

    // ---------------------------------------------------------------------------------
    // Create depth buffer + DSV
    // ---------------------------------------------------------------------------------
    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_D32_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE clear{};
        clear.Format = DXGI_FORMAT_D32_FLOAT;
        clear.DepthStencil.Depth = 1.0f;
        clear.DepthStencil.Stencil = 0;

        CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_DEFAULT);
        const HRESULT hr = device->CreateCommittedResource(
            &heapProps,
            D3D12_HEAP_FLAG_NONE,
            &desc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE,
            &clear,
            IID_PPV_ARGS(&sceneDepth));

        if (FAILED(hr) || !sceneDepth)
        {
            Logger::Log(LogLevel::Error, std::format("❌ EnsureSceneRenderTarget: failed to create scene depth HR=0x{:08X}", (UINT)hr));
            // Depth is optional for the placeholder pass; keep color RT alive.
            sceneDsvHeap.Reset();
            sceneDsvHandle = {};
            sceneDepthState = D3D12_RESOURCE_STATE_COMMON;
        }
        else
        {
            sceneDepthState = D3D12_RESOURCE_STATE_DEPTH_WRITE;

            D3D12_DESCRIPTOR_HEAP_DESC dsvDesc{};
            dsvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
            dsvDesc.NumDescriptors = 1;
            dsvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

            const HRESULT hrH = device->CreateDescriptorHeap(&dsvDesc, IID_PPV_ARGS(&sceneDsvHeap));
            if (FAILED(hrH) || !sceneDsvHeap)
            {
                Logger::Log(LogLevel::Error, std::format("❌ EnsureSceneRenderTarget: failed to create scene DSV heap HR=0x{:08X}", (UINT)hrH));
                EnqueueDeferredRelease(sceneDepth);
                sceneDsvHandle = {};
                sceneDepthState = D3D12_RESOURCE_STATE_COMMON;
            }
            else
            {
                sceneDsvHandle = sceneDsvHeap->GetCPUDescriptorHandleForHeapStart();
                D3D12_DEPTH_STENCIL_VIEW_DESC view{};
                view.Format = DXGI_FORMAT_D32_FLOAT;
                view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                view.Flags = D3D12_DSV_FLAG_NONE;
                device->CreateDepthStencilView(sceneDepth.Get(), &view, sceneDsvHandle);
            }
        }
    }

    // ---------------------------------------------------------------------------------
    // Create SRV in the engine ImGui heap for ImGui::Image
    // ---------------------------------------------------------------------------------
    {
        sceneSrvCpu = {};
        sceneSrvGpu = {};
        sceneImGuiTextureID = (ImTextureID)0;

        if (imguiHeap)
        {
            const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = imguiHeap->GetCPUDescriptorHandleForHeapStart();
            const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = imguiHeap->GetGPUDescriptorHandleForHeapStart();
            sceneSrvCpu.ptr = cpuStart.ptr + (SIZE_T)kSceneSrvDescriptorIndex * (SIZE_T)inc;
            sceneSrvGpu.ptr = gpuStart.ptr + (UINT64)kSceneSrvDescriptorIndex * (UINT64)inc;
            sceneImGuiTextureID = (ImTextureID)sceneSrvGpu.ptr;
            if (g_SRVDescriptorIndex <= kSceneSrvDescriptorIndex)
                g_SRVDescriptorIndex = kFirstDynamicSrvDescriptorIndex;

            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(sceneRenderTarget.Get(), &srvDesc, sceneSrvCpu);
        }
    }
}

// Records the Scene View pass into the offscreen target, including state
// transitions, clears, camera setup, and Scene::Render. The target is returned
// to PIXEL_SHADER_RESOURCE state before the command list is submitted.
void Graphics::RenderSceneToTarget()
{
    if (!sceneRenderTarget || sceneRtvHandle.ptr == 0 || sceneRTWidth == 0 || sceneRTHeight == 0)
    {
        const UINT w = (UINT)(std::max)(1, screenWidth);
        const UINT h = (UINT)(std::max)(1, screenHeight);
        EnsureSceneRenderTarget(w, h);
    }

    if (!sceneRenderTarget || sceneRtvHandle.ptr == 0 || sceneRTWidth == 0 || sceneRTHeight == 0)
        return;

    ScopedRenderPass pass(commandList.Get(), "ScenePass");

    auto transitionResource = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES& currentState, D3D12_RESOURCE_STATES targetState)
    {
        if (!resource || currentState == targetState)
            return;

        const CD3DX12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(
            resource,
            currentState,
            targetState);
        commandList->ResourceBarrier(1, &barrier);
        currentState = targetState;
    };

    transitionResource(sceneRenderTarget.Get(), sceneRTState, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (sceneDepth)
        transitionResource(sceneDepth.Get(), sceneDepthState, D3D12_RESOURCE_STATE_DEPTH_WRITE);

    commandList->OMSetRenderTargets(
        1,
        &sceneRtvHandle,
        FALSE,
        sceneDsvHandle.ptr != 0 ? &sceneDsvHandle : nullptr);

    const float* clearColor = GetSceneClearColorRGBA();
    commandList->ClearRenderTargetView(sceneRtvHandle, clearColor, 0, nullptr);
    if (sceneDsvHandle.ptr != 0)
        commandList->ClearDepthStencilView(sceneDsvHandle, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

    const float aspect = (sceneRTHeight > 0) ? ((float)sceneRTWidth / (float)sceneRTHeight) : 1.0f;
    const CameraData camera = sceneCamera.GetCameraData(aspect);

    SceneRenderContext sceneCtx{};
    sceneCtx.device = device.Get();
    sceneCtx.commandList = commandList.Get();
    sceneCtx.viewportWidth = sceneRTWidth;
    sceneCtx.viewportHeight = sceneRTHeight;
    sceneCtx.frameIndex = Logger::GetFrameNumber();
    sceneCtx.camera = &camera;

    Scene::Render(sceneCtx);

    if (diagnosticTextEnabled && diagnosticText.IsInitializedFor(device.Get()))
        diagnosticText.Draw(commandList.Get(), currentBackBufferIndex, sceneRTWidth, sceneRTHeight);
    if (diagnosticText.IsInitializedFor(device.Get()))
    {
        RefreshWorldLabelTransforms();
        diagnosticText.DrawWorldLabels(commandList.Get(), currentBackBufferIndex, camera, TextRenderer::WorldTextViewport::Scene);
    }

    transitionResource(sceneRenderTarget.Get(), sceneRTState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

// Records the runtime Game View geometry and persistent world labels into its offscreen color/depth targets.
// The main gameplay camera (including runtime First/Third-Person and Tactical transforms) is rebuilt for the Game View aspect;
// geometry and labels share that camera, viewport, scissor, RTV, and DSV, then the color target returns to shader-resource state.
void Graphics::RenderGameViewToTarget()
{
    if (Engine::GetState() == Engine::State::Editing)
        return;

    if (!gameRenderTarget || gameRtvHandle.ptr == 0 || gameRTWidth == 0 || gameRTHeight == 0)
    {
        const UINT w = (UINT)(std::max)(1, screenWidth);
        const UINT h = (UINT)(std::max)(1, screenHeight);
        EnsureGameRenderTarget(w, h);
    }

    if (!gameRenderTarget || gameRtvHandle.ptr == 0 || gameRTWidth == 0 || gameRTHeight == 0)
        return;

    ScopedRenderPass pass(commandList.Get(), "GameViewPass");

    auto transitionResource = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES& currentState, D3D12_RESOURCE_STATES targetState)
    {
        if (!resource || currentState == targetState)
            return;

        const CD3DX12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(resource, currentState, targetState);
        commandList->ResourceBarrier(1, &barrier);
        currentState = targetState;
    };

    transitionResource(gameRenderTarget.Get(), gameRTState, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (gameDepth)
        transitionResource(gameDepth.Get(), gameDepthState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    commandList->OMSetRenderTargets(1, &gameRtvHandle, FALSE, gameDsvHandle.ptr != 0 ? &gameDsvHandle : nullptr);

    const bool paused = (Engine::GetState() == Engine::State::Paused);
    const float clearColor[4] = {
        paused ? 0.16f : 0.08f,
        paused ? 0.11f : 0.12f,
        paused ? 0.08f : 0.18f,
        1.0f };
    commandList->ClearRenderTargetView(gameRtvHandle, clearColor, 0, nullptr);
    if (gameDsvHandle.ptr != 0)
        commandList->ClearDepthStencilView(gameDsvHandle, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

    const float aspect = (gameRTHeight > 0) ? ((float)gameRTWidth / (float)gameRTHeight) : 1.0f;
    CameraData camera{};
    if (!Scene::TryBuildMainCameraData(aspect, camera))
    {
        gameCamera.SetPerspective(DirectX::XMConvertToRadians(60.0f), aspect, 0.1f, 100.0f);
        camera = gameCamera.BuildDataLH();
    }

    SceneRenderContext sceneCtx{};
    sceneCtx.device = device.Get();
    sceneCtx.commandList = commandList.Get();
    sceneCtx.viewportWidth = gameRTWidth;
    sceneCtx.viewportHeight = gameRTHeight;
    sceneCtx.frameIndex = Logger::GetFrameNumber();
    sceneCtx.camera = &camera;

    Scene::Render(sceneCtx);

    if (diagnosticText.IsInitializedFor(device.Get()))
    {
        RefreshWorldLabelTransforms();
        const D3D12_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(gameRTWidth), static_cast<float>(gameRTHeight), 0.0f, 1.0f };
        const D3D12_RECT scissor{ 0, 0, static_cast<LONG>(gameRTWidth), static_cast<LONG>(gameRTHeight) };
        commandList->RSSetViewports(1, &viewport);
        commandList->RSSetScissorRects(1, &scissor);
        diagnosticText.DrawWorldLabels(commandList.Get(), currentBackBufferIndex, camera, TextRenderer::WorldTextViewport::Game);
    }

    transitionResource(gameRenderTarget.Get(), gameRTState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

// Records scene/game offscreen rendering, effects, and ImGui into the current
// swap-chain back buffer. It owns the render-phase guard, transitions the back
// buffer PRESENT -> RENDER_TARGET -> PRESENT, and leaves submission/fencing to
// EndFrame. GPU resource creation is forbidden while this method is active.
void Graphics::Render(HWND hWnd)
{
    (void)hWnd;

    m_InsideRender = true;

    extern Engine* g_engineInstance;
    const CameraNavMode navMode = g_engineInstance ? g_engineInstance->GetEditorState().cameraNavMode : CameraNavMode::TFZ_RMB;
    if (g_engineInstance)
    {
        const EditorState& editor = g_engineInstance->GetEditorState();
        sceneCamera.SetNavigationTuning(
            editor.invertLookX,
            editor.invertLookY,
            editor.smoothLook,
            editor.lookSmoothing,
            editor.flyLookSpeed,
            editor.orbitLookSpeed,
            editor.flyMoveSpeed,
            editor.gamepadStickDeadzone,
            editor.gamepadLookSensitivity,
            editor.gamepadMoveSensitivity,
            editor.gamepadZoomSensitivity);
        Scene::SetGridSettings({
            editor.gridFadeEnabled,
            editor.gridMajorLinesEnabled,
            editor.gridFadeDistance,
            editor.gridVisibility,
            editor.gridMajorLineBoost,
            editor.gridAxisEmphasis,
            editor.gridExtent,
            editor.gridDivisions });
    }
    sceneCamera.UpdateEditorNavigation(ImGui::GetIO().DeltaTime, sceneViewportAllowCameraInput, navMode);

#ifndef NDEBUG
    if (!g_r_skipScene)
    {
        RenderGameViewToTarget();
        RenderSceneToTarget();
    }
#else
    RenderGameViewToTarget();
    RenderSceneToTarget();
#endif

    RenderBlackFlamePanelEffect();

    ImDrawData* drawData = nullptr;
    {
        ScopedRenderPass imguiPass(commandList.Get(), "ImGuiPass");
        ImGui::Render();
        g_ImGuiRenderedThisFrame = true;

        drawData = ImGui::GetDrawData();
        if (!drawData)
        {
            m_InsideRender = false;
            return;
        }

        CD3DX12_RESOURCE_BARRIER toRT = CD3DX12_RESOURCE_BARRIER::Transition(
            backBuffers[currentBackBufferIndex].Get(),
            D3D12_RESOURCE_STATE_PRESENT,
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        commandList->ResourceBarrier(1, &toRT);

        CD3DX12_CPU_DESCRIPTOR_HANDLE rtvHandle(
            rtvHeap->GetCPUDescriptorHandleForHeapStart(),
            currentBackBufferIndex,
            device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV));

        commandList->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);

        const ImVec4 clear = UI::GetClearColor();
        const float clearColor[4] = { clear.x, clear.y, clear.z, clear.w };
        commandList->ClearRenderTargetView(rtvHandle, clearColor, 0, nullptr);

#ifndef NDEBUG
        if (!g_r_skipImGui)
        {
            ImGui_ImplDX12_RenderDrawData(drawData, commandList.Get());
        }
#else
        {
            ImGui_ImplDX12_RenderDrawData(drawData, commandList.Get());
        }
#endif
    }

    {
        ScopedRenderPass presentPrepPass(commandList.Get(), "PresentPrep");
        CD3DX12_RESOURCE_BARRIER toPresent = CD3DX12_RESOURCE_BARRIER::Transition(
            backBuffers[currentBackBufferIndex].Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_PRESENT);
        commandList->ResourceBarrier(1, &toPresent);
    }

    m_FrameActive = false;
    m_InsideRender = false;
}

// Lazily creates the BlackFlame offscreen target, fixed SRV/RTV descriptors,
// root signature, shaders, and PSOs. Creation is restricted to outside Render;
// resources remain Graphics-owned and are reused across frames.
void Graphics::EnsureBlackFlamePanelEffect()
{
    AssertNotInRender("Graphics::EnsureBlackFlamePanelEffect");

    if (!device || !imguiHeap)
        return;

    if (!blackFlameRenderTarget)
    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = blackFlameRTWidth;
        desc.Height = blackFlameRTHeight;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        D3D12_CLEAR_VALUE clear{};
        clear.Format = desc.Format;
        clear.Color[0] = 0.03f;
        clear.Color[1] = 0.01f;
        clear.Color[2] = 0.04f;
        clear.Color[3] = 1.0f;

        CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_DEFAULT);
        const HRESULT hr = device->CreateCommittedResource(
            &heapProps,
            D3D12_HEAP_FLAG_NONE,
            &desc,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            &clear,
            IID_PPV_ARGS(&blackFlameRenderTarget));
        if (FAILED(hr) || !blackFlameRenderTarget)
            return;

        blackFlameRTState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

        D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
        rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvDesc.NumDescriptors = 1;
        rtvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&blackFlameRtvHeap))) || !blackFlameRtvHeap)
        {
            blackFlameRenderTarget.Reset();
            return;
        }

        blackFlameRtvHandle = blackFlameRtvHeap->GetCPUDescriptorHandleForHeapStart();
        device->CreateRenderTargetView(blackFlameRenderTarget.Get(), nullptr, blackFlameRtvHandle);

        const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = imguiHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = imguiHeap->GetGPUDescriptorHandleForHeapStart();
        blackFlameSrvCpu.ptr = cpuStart.ptr + (SIZE_T)kBlackFlameSrvDescriptorIndex * (SIZE_T)inc;
        blackFlameSrvGpu.ptr = gpuStart.ptr + (UINT64)kBlackFlameSrvDescriptorIndex * (UINT64)inc;
        blackFlameImGuiTextureID = (ImTextureID)blackFlameSrvGpu.ptr;
        if (g_SRVDescriptorIndex <= kBlackFlameSrvDescriptorIndex)
            g_SRVDescriptorIndex = kFirstDynamicSrvDescriptorIndex;

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(blackFlameRenderTarget.Get(), &srv, blackFlameSrvCpu);
    }

    if (!blackFlameRootSignature)
    {
        CD3DX12_DESCRIPTOR_RANGE srvRange;
        srvRange.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);

        CD3DX12_ROOT_PARAMETER params[2];
        params[0].InitAsConstantBufferView(0);
        params[1].InitAsDescriptorTable(1, &srvRange, D3D12_SHADER_VISIBILITY_PIXEL);

        CD3DX12_STATIC_SAMPLER_DESC samplerDesc(
            0,
            D3D12_FILTER_MIN_MAG_MIP_LINEAR,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            0.0f,
            1,
            D3D12_COMPARISON_FUNC_ALWAYS,
            D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK,
            0.0f,
            D3D12_FLOAT32_MAX,
            D3D12_SHADER_VISIBILITY_PIXEL);

        CD3DX12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.Init(_countof(params), params, 1, &samplerDesc,
            D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS);

        Microsoft::WRL::ComPtr<ID3DBlob> sigBlob;
        Microsoft::WRL::ComPtr<ID3DBlob> errBlob;
        if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)) || !sigBlob)
            return;
        if (FAILED(device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&blackFlameRootSignature))) || !blackFlameRootSignature)
            return;
    }

    if (!blackFlamePSO || !blackFlameHaloPSO)
    {
        Microsoft::WRL::ComPtr<ID3DBlob> vs;
        Microsoft::WRL::ComPtr<ID3DBlob> ps;
        Microsoft::WRL::ComPtr<ID3DBlob> haloPs;
        try
        {
            static constexpr const char* kBlackFlameFxVS = R"(
struct VSOutput
{
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOutput main(uint vertexId : SV_VertexID)
{
    VSOutput o;
    float2 pos;
    if (vertexId == 0) pos = float2(-1.0f, -1.0f);
    else if (vertexId == 1) pos = float2(-1.0f, 3.0f);
    else pos = float2(3.0f, -1.0f);
    o.pos = float4(pos, 0.0f, 1.0f);
    o.uv = float2(pos.x * 0.5f + 0.5f, 1.0f - (pos.y * 0.5f + 0.5f));
    return o;
})";

            static constexpr const char* kBlackFlameFxPS = R"(
cbuffer BlackFlameFxCB : register(b0)
{
    float gTime;
    float gState;
    float gPulse;
    float gVisualProfile;
    float2 gResolution;
    float gExecPulse;
    float gDenyPulse;
    float gAdminPulse;
    float3 gColorBias;
    float gLightInfluence;
    float gFocusPulse;
    float gGlitchIntensity;
    float gStability;
    float gPadRest[48];
};
Texture2D gFlameCard : register(t0);
SamplerState gLinearSampler : register(s0);
struct PSInput { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float Hash21(float2 p) { p = frac(p * float2(123.34, 456.21)); p += dot(p, p + 45.32); return frac(p.x * p.y); }
float Noise2D(float2 p) { float2 i = floor(p); float2 f = frac(p); float a = Hash21(i); float b = Hash21(i + float2(1.0, 0.0)); float c = Hash21(i + float2(0.0, 1.0)); float d = Hash21(i + float2(1.0, 1.0)); float2 u = f * f * (3.0 - 2.0 * f); return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y); }
float FBM(float2 p) { float value = 0.0; float amplitude = 0.5; for (int i = 0; i < 4; ++i) { value += Noise2D(p) * amplitude; p = p * 2.03 + float2(17.2, 9.4); amplitude *= 0.5; } return value; }
float4 main(PSInput input) : SV_Target
{
    float2 uv = input.uv;
    float2 center = float2(0.5f, 0.5f);
    float2 p = uv - center;
    p.x *= gResolution.x / max(gResolution.y, 1.0f);
    float radial = length(p);
    float glitch = saturate(gGlitchIntensity);
    float stability = saturate(gStability);
    float2 duv = uv + (FBM(uv * (18.0f + glitch * 10.0f) + float2(gTime * (5.0f + glitch * 18.0f), -gTime * (3.0f + glitch * 11.0f))) - 0.5f) * (1.0f - stability) * float2(0.030f, 0.018f);
    float2 aberrationOffset = float2(0.0025f + gDenyPulse * 0.0075f + glitch * 0.0065f, 0.0f) * (0.5f + 0.5f * sin(gTime * (40.0f + glitch * 35.0f)));
    float3 cardColor = float3(gFlameCard.Sample(gLinearSampler, saturate(duv + aberrationOffset)).r, gFlameCard.Sample(gLinearSampler, saturate(duv)).g, gFlameCard.Sample(gLinearSampler, saturate(duv - aberrationOffset)).b);
    float pulse = 0.5f + 0.5f * sin(gTime * (2.0f + gPulse * 10.0f));
    float aura = saturate(1.0f - radial * (1.65f - FBM(uv * 4.0f + float2(0.0f, -gTime * 0.45f)) * 0.12f));
    float3 stateColor = (gVisualProfile == 1.0f) ? float3(0.92f, 0.26f, 1.0f) : ((gVisualProfile == 2.0f) ? float3(0.85f, 0.05f, 0.12f) : float3(0.95f, 0.42f, 0.16f));
    float3 emissive = stateColor * (0.18f + aura * (0.55f + pulse * 0.26f + gExecPulse * 0.18f));
    float3 color = cardColor * lerp(float3(0.60f, 0.28f, 0.18f), stateColor, 0.58f) + emissive;
    float glitchBand = step(0.76f, frac(uv.y * (20.0f + glitch * 24.0f) + gTime * (7.0f + glitch * 28.0f)));
    color += glitch * (FBM(uv * (18.0f + glitch * 10.0f)) - 0.5f) * float3(0.45f, 0.10f, 0.14f);
    color += glitchBand * glitch * float3(0.18f, 0.03f, 0.04f);
    color *= 1.0f + sin(gTime * (40.0f + glitch * 30.0f) + radial * 25.0f) * glitch * 0.18f;
    color *= saturate(0.35f + stability * 0.65f);
    return float4(saturate(color), 1.0f);
})";

            static constexpr const char* kBlackFlameHaloPS = R"(
cbuffer BlackFlameFxCB : register(b0)
{
    float gTime;
    float gState;
    float gPulse;
    float gVisualProfile;
    float2 gResolution;
    float gExecPulse;
    float gDenyPulse;
    float gAdminPulse;
    float3 gColorBias;
    float gLightInfluence;
    float gFocusPulse;
    float gGlitchIntensity;
    float gStability;
    float gPadRest[48];
};
struct PSInput { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PSInput input) : SV_Target
{
    float2 p = input.uv - float2(0.5f, 0.5f);
    p.x *= gResolution.x / max(gResolution.y, 1.0f);
    float radial = length(p);
    float glitch = saturate(gGlitchIntensity);
    float stability = saturate(gStability);
    float halo = pow(saturate(1.0f - radial * 1.35f), 2.2f);
    float3 haloColor = (gVisualProfile == 1.0f) ? float3(0.92f, 0.26f, 1.0f) : ((gVisualProfile == 2.0f) ? float3(0.85f, 0.05f, 0.12f) : float3(1.0f, 0.38f, 0.12f));
    haloColor = lerp(haloColor, float3(1.0f, 0.08f, 0.08f), glitch * 0.35f);
    float intensity = halo * (0.22f + 0.15f * sin(gTime * (4.0f + glitch * 12.0f) + radial * 18.0f));
    intensity *= (0.55f + stability * 0.45f) * (1.0f + glitch * 0.20f);
    return float4(haloColor * intensity, saturate(intensity));
})";

            vs = CompileShader(kBlackFlameFxVS, "vs_5_1");
            ps = CompileShader(kBlackFlameFxPS, "ps_5_1");
            haloPs = CompileShader(kBlackFlameHaloPS, "ps_5_1");
        }
        catch (const std::exception&)
        {
            return;
        }

        D3D12_BLEND_DESC blend{};
        blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        D3D12_BLEND_DESC additiveBlend = blend;
        additiveBlend.RenderTarget[0].BlendEnable = TRUE;
        additiveBlend.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
        additiveBlend.RenderTarget[0].DestBlend = D3D12_BLEND_ONE;
        additiveBlend.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        additiveBlend.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        additiveBlend.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ONE;
        additiveBlend.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        additiveBlend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

        D3D12_RASTERIZER_DESC rast{};
        rast.FillMode = D3D12_FILL_MODE_SOLID;
        rast.CullMode = D3D12_CULL_MODE_NONE;
        rast.DepthClipEnable = TRUE;

        D3D12_DEPTH_STENCIL_DESC ds{};
        ds.DepthEnable = FALSE;
        ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = blackFlameRootSignature.Get();
        psoDesc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        psoDesc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        psoDesc.BlendState = blend;
        psoDesc.SampleMask = UINT_MAX;
        psoDesc.RasterizerState = rast;
        psoDesc.DepthStencilState = ds;
        psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        psoDesc.NumRenderTargets = 1;
        psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        psoDesc.SampleDesc.Count = 1;
        if (FAILED(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&blackFlamePSO))) || !blackFlamePSO)
            return;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC haloDesc = psoDesc;
        haloDesc.PS = { haloPs->GetBufferPointer(), haloPs->GetBufferSize() };
        haloDesc.BlendState = additiveBlend;
        if (FAILED(device->CreateGraphicsPipelineState(&haloDesc, IID_PPV_ARGS(&blackFlameHaloPSO))) || !blackFlameHaloPSO)
            return;
    }
}

// Records the BlackFlame effect into its offscreen target using a per-frame
// constant-buffer slice and two fullscreen-triangle PSOs. The target is
// transitioned back to PIXEL_SHADER_RESOURCE for subsequent UI sampling.
void Graphics::RenderBlackFlamePanelEffect()
{
    if (!commandList || !blackFlameRenderTarget || !blackFlameRtvHandle.ptr || !blackFlamePSO || !blackFlameHaloPSO || !blackFlameRootSignature)
        return;

    Texture* flameCardTexture = blackFlameCardTexture;
    if (!flameCardTexture || flameCardTexture->srvGPU.ptr == 0)
        return;

    extern Engine* g_engineInstance;
    const BlackFlameState state = g_engineInstance ? g_engineInstance->GetEditorState().blackFlameAI.GetState() : BlackFlameState::Idle;
    const BlackFlameVisualProfile visualProfile = g_engineInstance ? g_engineInstance->GetEditorState().blackFlameAI.GetVisualProfile() : BlackFlameVisualProfile::Normal;
    const BlackFlameVisualState visualState = g_engineInstance ? g_engineInstance->GetEditorState().blackFlameAI.GetVisualState() : BlackFlameVisualState{};
    const float time = (float)ImGui::GetTime();
    const float pulseSpeed = (state == BlackFlameState::Thinking) ? 5.0f : ((state == BlackFlameState::Executing) ? 10.0f : 2.0f);
    const float pulse = 0.5f + 0.5f * std::sin(time * pulseSpeed);

    BlackFlameFxCBData cb{};
    cb.time = time;
    cb.state = (float)(int)state;
    cb.pulse = pulse;
    cb.visualProfile = (float)(int)visualProfile;
    cb.resolution[0] = (float)blackFlameRTWidth;
    cb.resolution[1] = (float)blackFlameRTHeight;
    cb.execPulse = visualState.ExecPulse;
    cb.denyPulse = visualState.DenyPulse;
    cb.adminPulse = visualState.AdminPulse;
    cb.colorBias[0] = visualState.ColorBias.x;
    cb.colorBias[1] = visualState.ColorBias.y;
    cb.colorBias[2] = visualState.ColorBias.z;
    cb.lightInfluence = visualState.LightInfluence;
    cb.focusPulse = visualState.FocusPulse;
    cb.glitchIntensity = visualState.GlitchIntensity;
    cb.stability = visualState.Stability;

    const auto alloc = AllocateFrameCB(sizeof(BlackFlameFxCBData));
    std::memcpy(alloc.CpuPtr, &cb, sizeof(cb));

    auto transitionResource = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES& currentState, D3D12_RESOURCE_STATES targetState)
    {
        if (!resource || currentState == targetState)
            return;
        const CD3DX12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(resource, currentState, targetState);
        commandList->ResourceBarrier(1, &barrier);
        currentState = targetState;
    };

    transitionResource(blackFlameRenderTarget.Get(), blackFlameRTState, D3D12_RESOURCE_STATE_RENDER_TARGET);
    commandList->OMSetRenderTargets(1, &blackFlameRtvHandle, FALSE, nullptr);
    const float clearColor[4] = { 0.03f, 0.01f, 0.04f, 1.0f };
    commandList->ClearRenderTargetView(blackFlameRtvHandle, clearColor, 0, nullptr);

    D3D12_VIEWPORT vp{ 0.0f, 0.0f, (float)blackFlameRTWidth, (float)blackFlameRTHeight, 0.0f, 1.0f };
    D3D12_RECT sr{ 0, 0, (LONG)blackFlameRTWidth, (LONG)blackFlameRTHeight };
    commandList->RSSetViewports(1, &vp);
    commandList->RSSetScissorRects(1, &sr);
    commandList->SetGraphicsRootSignature(blackFlameRootSignature.Get());
    commandList->SetGraphicsRootConstantBufferView(0, alloc.GpuAddress);
    commandList->SetGraphicsRootDescriptorTable(1, flameCardTexture->srvGPU);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    commandList->SetPipelineState(blackFlamePSO.Get());
    commandList->DrawInstanced(3, 1, 0, 0);
    commandList->SetPipelineState(blackFlameHaloPSO.Get());
    commandList->DrawInstanced(3, 1, 0, 0);

    transitionResource(blackFlameRenderTarget.Get(), blackFlameRTState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}
