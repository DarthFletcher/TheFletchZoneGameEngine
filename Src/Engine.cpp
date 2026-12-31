#include "Engine.h" // Main engine header
#define IMGUI_IMPL_WIN32_LOADER // ✅ Use custom Win32 loader for ImGui
#include "imgui.h" // Dear ImGui core
#include "imgui_impl_win32_custom.h" // Custom Win32 backend
#include "imgui_impl_dx12_custom.h" // Custom DirectX 12 backend
#include <algorithm> // ✅ For std::max and std::min
#include <psapi.h> // For memory usage
#include <dxgi1_6.h> // ✅ For DXGI interfaces
#pragma comment(lib, "dxgi.lib") // Link against DXGI library
#include <ShellScalingApi.h> // For DPI awareness
#include <SplashScreen.h> // Splash screen header
#include <BootDiagnostics.h> // Boot diagnostics header
#include <BootProgress.h> // Boot progress tracking
#include <EngineVersion.h>
#include "UI.h"
#include "TextureManager.h"
#include "MaterialManager.h"
#pragma comment(lib, "Shcore.lib") // Link against Shcore for DPI functions
#include "resource.h"

extern Engine* g_engineInstance;


extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// ==========================================
// ✅ Window Procedure (Handles Messages)
// ==========================================
// Processes Win32 messages, giving ImGui first refusal and forwarding resize/DPI/close events.
static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    
    // ✅ Let ImGui handle the message first
    if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    switch (msg) {
    case WM_GETMINMAXINFO:
    {
        // Ensure maximize uses the monitor work area (no weird top-right offset)
        MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        if (mmi)
        {
            HMONITOR monitor = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (monitor && GetMonitorInfo(monitor, &mi))
            {
                const RECT& rcWork = mi.rcWork;
                const RECT& rcMonitor = mi.rcMonitor;

                mmi->ptMaxPosition.x = rcWork.left - rcMonitor.left;
                mmi->ptMaxPosition.y = rcWork.top - rcMonitor.top;
                mmi->ptMaxSize.x = rcWork.right - rcWork.left;
                mmi->ptMaxSize.y = rcWork.bottom - rcWork.top;

                // Reasonable minimum track size
                mmi->ptMinTrackSize.x = (std::max)(mmi->ptMinTrackSize.x, 640L);
                mmi->ptMinTrackSize.y = (std::max)(mmi->ptMinTrackSize.y, 480L);
            }
        }
        return 0;
    }

    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            RECT rc{};
            if (GetClientRect(hWnd, &rc))
            {
                const UINT clientW = (UINT)(std::max)(0L, rc.right - rc.left);
                const UINT clientH = (UINT)(std::max)(0L, rc.bottom - rc.top);

                // Contract: never request swapchain resize for 0x0.
                if (clientW == 0 || clientH == 0)
                    break;

                static UINT lastW = 0, lastH = 0;
                if (clientW != lastW || clientH != lastH)
                {
                    lastW = clientW;
                    lastH = clientH;

                    Logger::Log(LogLevel::Info, std::format("🔄 WM_SIZE client={:}x{:}", clientW, clientH));
                    Graphics::GetInstance().RequestResize(clientW, clientH, ResizeSource::Window);
                }
            }
        }
        break;

    case WM_SIZING:
        // Phase 0: disable interactive aspect-ratio enforcement. It causes excessive WM_SIZING churn
        // and fights the deferred swapchain resize path.
        return TRUE;

    case WM_DPICHANGED:
    {
        const UINT dpiX = HIWORD(wParam);
        const RECT* const suggestedRect = reinterpret_cast<RECT*>(lParam);

        // Resize window to suggested bounds (high-DPI monitors may report new bounds)
        SetWindowPos(hWnd,
            nullptr,
            suggestedRect->left,
            suggestedRect->top,
            suggestedRect->right - suggestedRect->left,
            suggestedRect->bottom - suggestedRect->top,
            SWP_NOZORDER | SWP_NOACTIVATE);

        // ✅ Trigger ImGui DPI + font rescaling
        Graphics::GetInstance().SetupImGuiFontsAndScaling(hWnd);
        Logger::Log(LogLevel::Info, std::format("🔁 DPI Changed: {} | ImGui scale updated.", dpiX));
        return 0;
    }

    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) {
            Logger::Log(LogLevel::Warning, "⚠️ ALT Key Menu Activation Blocked");
            return 0;
        }
        break;

    case WM_CLOSE:
        if (MessageBox(hWnd, L"Are you sure you want to quit?", L"Exit Confirmation", MB_YESNO | MB_ICONQUESTION) == IDYES) {
            Logger::Log(LogLevel::Info, "🛑 Window Close Confirmed");
            DestroyWindow(hWnd);
        }
        return 0;

    case WM_DESTROY:
        Logger::Log(LogLevel::Info, "🚪 WM_DESTROY: Exiting Application...");
        PostQuitMessage(0);
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            Logger::Log(LogLevel::Info, "🔴 Escape Key Pressed - Requesting Application Close");
            if (hWnd)
                PostMessage(hWnd, WM_CLOSE, 0, 0);
            return 0;
        }
        break;

    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) {
            Logger::Log(LogLevel::Warning, "⚠️ Window Deactivated");
        }
        else {
            Logger::Log(LogLevel::Info, "✅ Window Activated");
        }
        break;

    default:
        break;
    }

    return DefWindowProc(hWnd, msg, wParam, lParam);
}

// ==========================================
// ✅ DPI Awareness to String Helper
// ==========================================
// Converts a Windows DPI-awareness enum to a diagnostic label.
static const char* DpiAwarenessToString(DPI_AWARENESS awareness) {
    switch (awareness) {
    case DPI_AWARENESS_INVALID: return "INVALID";
    case DPI_AWARENESS_UNAWARE: return "UNAWARE";
    case DPI_AWARENESS_SYSTEM_AWARE: return "SYSTEM_AWARE";
    case DPI_AWARENESS_PER_MONITOR_AWARE: return "PER_MONITOR_AWARE";
    default: return "UNKNOWN";
    }
}

// Reports whether ImGui currently owns mouse input for the active frame.
bool Engine::IsMouseCapturedByUI()
{
    if (!ImGui::GetCurrentContext())
        return false;

    ImGuiIO& io = ImGui::GetIO();
    return io.WantCaptureMouse || SplashScreen::IsPreviewActive();
}

// Reports whether ImGui currently owns keyboard input for the active frame.
bool Engine::IsKeyboardCapturedByUI()
{
    if (!ImGui::GetCurrentContext())
        return false;

    ImGuiIO& io = ImGui::GetIO();
    return io.WantCaptureKeyboard || SplashScreen::IsPreviewActive();
}

// ==========================================
// ✅ Log Startup Banner
// ==========================================
// Logs DPI, memory, GPU, display, ImGui, and build information during startup.
static void LogStartupBanner() {
    // 🧠 DPI awareness
    DPI_AWARENESS_CONTEXT context = GetThreadDpiAwarenessContext();
    DPI_AWARENESS awareness = GetAwarenessFromDpiAwarenessContext(context);

    PROCESS_DPI_AWARENESS procAwareness = PROCESS_DPI_UNAWARE;
    GetProcessDpiAwareness(nullptr, &procAwareness);

    HWND desktop = GetDesktopWindow();
    UINT dpi = GetDpiForWindow(desktop);
    float scale = dpi > 0 ? dpi / 96.0f : 1.0f;

    // 💾 Memory usage
    PROCESS_MEMORY_COUNTERS memInfo;
    GetProcessMemoryInfo(GetCurrentProcess(), &memInfo, sizeof(memInfo));

    // 🎮 GPU name
    std::string gpuName = "Unknown GPU";
    IDXGIFactory6* dxgiFactory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&dxgiFactory)))) {
        IDXGIAdapter1* adapter = nullptr;
        if (SUCCEEDED(dxgiFactory->EnumAdapters1(0, &adapter))) {
            DXGI_ADAPTER_DESC1 desc;
            if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                char buffer[128];
                size_t converted = 0;
                wcstombs_s(&converted, buffer, desc.Description, sizeof(buffer));
                // Ensure buffer is zero-terminated before assigning to gpuName
                buffer[sizeof(buffer) - 1] = '\0'; // Guarantee null-termination
                gpuName = buffer;
            }
            adapter->Release();
        }
        dxgiFactory->Release();
    }

    // 🖥️ Monitor resolution
    int screenWidth = GetSystemMetrics(SM_CXSCREEN);
    int screenHeight = GetSystemMetrics(SM_CYSCREEN);

    // 📜 Print the boot banner
    Logger::Log(LogLevel::Info, " ");
    Logger::Log(LogLevel::Info, "============================================");
    Logger::Log(LogLevel::Info, std::format("🚀  Engine: {} ({})", EngineVersion::ProductName, EngineVersion::FullName));
    Logger::Log(LogLevel::Info, std::format("📦  Version: {}", EngineVersion::GetVersionString()));
    Logger::Log(LogLevel::Info, std::format("🧪  Development Stage: {}", EngineVersion::DevelopmentStage));
    Logger::Log(LogLevel::Info, std::format("⚙️  Build Configuration: {}", EngineVersion::GetBuildConfiguration()));
    Logger::Log(LogLevel::Info, std::format("🖥️  Architecture: {}", EngineVersion::GetArchitecture()));
    Logger::Log(LogLevel::Info, std::format("🧠  DPI Awareness: Context={}, Process={}",
        DpiAwarenessToString(awareness),
        DpiAwarenessToString((DPI_AWARENESS)procAwareness)
    ));
    Logger::Log(LogLevel::Info, std::format("🧮  Desktop DPI: {} (Scale: {:.2f}x)", dpi, scale));
    Logger::Log(LogLevel::Info, std::format("💾  Memory: Used={} KB, Peak={} KB",
        memInfo.WorkingSetSize / 1024, memInfo.PeakWorkingSetSize / 1024
    ));
    Logger::Log(LogLevel::Info, std::format("🎮  GPU: {}", gpuName));
    Logger::Log(LogLevel::Info, std::format("🖥️  Resolution: {} x {}", screenWidth, screenHeight));
    Logger::Log(LogLevel::Info, std::format("📦  ImGui Version: {}", IMGUI_VERSION));
    Logger::Log(LogLevel::Info, std::format("📅  Compilation Date/Time: {} {}", EngineVersion::GetCompilationDate(), EngineVersion::GetCompilationTime()));
    Logger::Log(LogLevel::Info, "============================================");
    Logger::Log(LogLevel::Info, " ");
}

// ==========================================
// ✅ Engine Initialization With Splash Screen
// ==========================================
// Returns a monotonic boot timestamp used by splash progress diagnostics.
static float GetBootNowSeconds()
{
    return (float)(GetTickCount64() / 1000.0);
}

// Initializes logging, editor state, windowing, graphics, splash, and input in boot stages.
bool Engine::Initialize(HINSTANCE hInstance, int nCmdShow)
{
    Logger::Initialize("engine.log");
    Logger::Log(LogLevel::Info, "🛠 Engine initialization started...");
    LogStartupBanner();

    editorState.blackFlameAI.Initialize();
    editorState.sceneEvents.Callback = [this](const SceneEvent& evt)
    {
        editorState.blackFlameAI.OnSceneEvent(evt);
    };

    Boot::Reset(5);
    Boot::SetStage("Window", 0);
    Boot::SetStageProgress(0.0f, "Creating application window...");
    Boot::PushLine("Waking the Black Flame...", GetBootNowSeconds());

    // 1. Create Window
    if (!InitializeWindow(hInstance, nCmdShow))
        return false;
    Boot::SetStageProgress(1.0f, "Window ready");

    // 2. Initialize GPU
    Boot::SetStage("Graphics", 1);
    Boot::SetStageProgress(0.1f, "Initializing D3D12...");
    Boot::PushLine("Spinning up the command queue...", GetBootNowSeconds());
    if (!graphics.Initialize(hWnd))
        return false;
    Boot::SetStageProgress(1.0f, "Graphics ready");

    // 3. Initialize ImGui
    // NOTE: ImGui is initialized inside `Graphics::Initialize()` once the swapchain/RTV heap is valid.
    // Calling it again here can re-initialize backends and break frame ownership.
    Boot::SetStage("ImGui", 2);
    Boot::SetStageProgress(1.0f, "ImGui ready");

    // Load persisted docking/layout (no-op if missing)
    UI::LoadLayoutFromDisk("imgui.ini");

    // ---------------------------------------------------------
    // 4. Load splash image (CPU decode only here)
    // ---------------------------------------------------------
    Boot::SetStage("Splash", 3);
    Boot::SetStageProgress(0.1f, "Decoding splash...");
    Logger::Log(LogLevel::Info, "🖼️ Splash: initializing image + showing until engine is ready...");
    const bool splashImageReady = SplashScreen::Initialize("Assets/Splash/TheFletchZone_Splash.png");
    if (!splashImageReady)
        Logger::Log(LogLevel::Warning, "⚠️ Splash image unavailable; startup will use recovery presentation.");
    SplashScreen::SetStatusText("Waking the Black Flame...");
    SplashScreen::Show();
    Boot::PushLine("Binding render sigils...", GetBootNowSeconds());
    Boot::SetStageProgress(1.0f, "Splash ready (CPU)"
    );

    // ---------------------------------------------------------
    // Boot-time render helper: draw a few frames so splash is visible
    // (keeps window responsive and uploads the splash texture as soon as DX12 is ready)
    // ---------------------------------------------------------
    auto PumpBootFrame = [&](float sleepMs)
        {
            MSG msg = {};
            while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
            {
                if (msg.message == WM_QUIT || msg.message == WM_DESTROY)
                {
                    isRunning = false;
                    return;
                }
                TranslateMessage(&msg);
                DispatchMessage(&msg);
            }

            if (!IsWindow(hWnd) || IsIconic(hWnd))
                return;

            graphics.BeginFrame(hWnd);
            graphics.Render(hWnd);
            graphics.EndFrame(hWnd);
            graphics.Present(hWnd);

            if (sleepMs > 0.0f)
                std::this_thread::sleep_for(std::chrono::milliseconds((int)sleepMs));
        };

    // Give the user an immediate splash frame
    for (int i = 0; i < 2 && isRunning; ++i)
        PumpBootFrame(8.0f);

    // 5. Initialize Input
    Boot::SetStage("Input", 4);
    Boot::SetStageProgress(0.1f, "Initializing input...");
    SplashScreen::SetStatusText("Forging control bindings...");
    for (int i = 0; i < 2 && isRunning; ++i)
        PumpBootFrame(8.0f);
    if (!input.Initialize(hWnd)) return false;
    Boot::SetStageProgress(1.0f, "Input ready");

    SplashScreen::SetStatusText("Black Flame ignition complete.");
    Boot::SetStageProgress(1.0f, "Ready");
    for (int i = 0; i < 2 && isRunning; ++i)
        PumpBootFrame(8.0f);

    // Tell splash to fade out now that boot is complete.
    SplashScreen::RequestFinish();
    Logger::Log(LogLevel::Info, "🖼️ Splash: finish requested (engine ready)." );

    Logger::Log(LogLevel::Info, "✅ Engine initialized successfully.");
    return true;
}

// ==========================================
// ✅ Main Run Loop (Optimized)
// ==========================================
// Runs the message, input, update, render, present, and frame-timing loop until shutdown.
void Engine::Run() {
    Logger::Log(LogLevel::Info, "🎮 Starting Engine Run Loop...");

    MSG msg = {};
    auto lastFrameTime = std::chrono::high_resolution_clock::now();
    uint64_t engineFrameNumber = Logger::GetFrameNumber();

    while (isRunning) {
        // ✅ Handle Windows Messages
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT || msg.message == WM_DESTROY) {
                Logger::Log(LogLevel::Warning, "🛑 WM_QUIT or WM_DESTROY received — exiting run loop.");
                isRunning = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }

        // ✅ Stop loop if window has been destroyed
        if (!IsWindow(hWnd)) {
            Logger::Log(LogLevel::Warning, "⚠️ HWND invalid — breaking render loop.");
            break;
        }

        // ✅ Skip rendering if minimized (reduces CPU/GPU load)
        if (IsIconic(hWnd)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        // ✅ Frame Timing
        auto currentFrameTime = std::chrono::high_resolution_clock::now();
        std::chrono::duration<float> deltaTime = currentFrameTime - lastFrameTime;
        lastFrameTime = currentFrameTime;

        MaterialManager::GetInstance().ProcessPendingTextureLoads();

        // ✅ Begin Frame
        Logger::SetFrameNumber(++engineFrameNumber);
        Logger::Log(LogLevel::Debug, "===== BeginFrame =====", "Core");
        graphics.BeginFrame(hWnd);

        // ✅ Input Handling // Process Input
        Logger::Log(LogLevel::Debug, "ProcessInput()", "Core");
        ProcessInput();

        // ✅ Game Logic & Rendering
        Logger::Log(LogLevel::Debug, "GameLoop()", "Core");
        GameLoop(hWnd);

        // ✅ End Frame
        Logger::Log(LogLevel::Debug, "===== EndFrame =====", "Core");
        graphics.EndFrame(hWnd);

        // ✅ Present Frame
        Logger::Log(LogLevel::Debug, "===== Present =====", "Present");
        graphics.Present(hWnd);

        // ✅ Frame Time Logging for Profiling
        float frameTimeMs = deltaTime.count() * 1000.0f;
        float fps = (frameTimeMs > 0.0f) ? 1000.0f / frameTimeMs : 0.0f;
        Logger::Log(LogLevel::Verbose, std::format("FrameTime: {:.3f}ms ({:.1f} FPS)", frameTimeMs, fps));
    }

    Logger::Log(LogLevel::Info, "🏁 Engine Run loop ended.");
}


// ==========================================
// ✅ Graceful Shutdown
// ==========================================
// Shuts down gameplay, input, splash, material/texture, graphics, and logging systems in dependency order.
void Engine::Shutdown() {
    Logger::Log(LogLevel::Info, "💤 Shutting down engine...");

    editorState.blackFlameAI.Shutdown();

    // Persist docking/layout on exit
    UI::SaveLayoutToDisk("imgui.ini");

	game.Shutdown(); // Shutdown game logic
	input.Shutdown(); // Shutdown input system
	SplashScreen::Shutdown(); // Shutdown splash screen
    MaterialManager::GetInstance().Shutdown();
    TextureManager::GetInstance().Shutdown();
    graphics.Shutdown(); // Graphics will handle ImGui shutdown internally
	Logger::Shutdown(); // Shutdown logger last
}

// ==========================================
// ✅ Window Initialization
// ==========================================
// Registers the Win32 class, creates the main window, applies DPI awareness, and shows it.
bool Engine::InitializeWindow(HINSTANCE hInstance, int nCmdShow) {
    Logger::Log(LogLevel::Info, "📐 Creating application window...");

    // ✅ Register the window class
    RegisterWindowClass(hInstance);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    const std::string windowTitle = EngineVersion::GetWindowTitle();
    const std::wstring wideWindowTitle(windowTitle.begin(), windowTitle.end());

    // ✅ Create the window
    hWnd = CreateWindowEx(
        0,
        L"3DGameEngine",
        wideWindowTitle.c_str(),
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        1280, 720,
        nullptr,
        nullptr,
        hInstance,
        nullptr
    );

    // ✅ First Error Check — With Return Value
    if (!hWnd || !IsWindow(hWnd)) {
        DWORD error = GetLastError();
        Logger::Log(LogLevel::Error, "❌ ERROR: Failed to create HWND in ImGui_ImplWin32_CreateWindow. Error code: " + std::to_string(error));
        return false;  // ✅ Return a boolean
    }

    Logger::Log(LogLevel::Info, "✅ Successfully created HWND: " + std::to_string((uintptr_t)hWnd));

    // ✅ Redundant check — can be removed or kept for safety
    if (!hWnd || !IsWindow(hWnd)) {
        Logger::Log(LogLevel::Error, "❌ Failed to create or validate window.");
        MessageBox(nullptr, L"Failed to create the window!", L"Error", MB_OK | MB_ICONERROR);
        return false;
    }

    HICON bigIcon = (HICON)LoadImage(hInstance, MAKEINTRESOURCE(IDI_THEFLETCHZONEGAMEENGINE), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE);
    HICON smallIcon = (HICON)LoadImage(hInstance, MAKEINTRESOURCE(IDI_THEFLETCHZONEGAMEENGINE), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (bigIcon)
        SendMessage(hWnd, WM_SETICON, ICON_BIG, (LPARAM)bigIcon);
    if (smallIcon)
        SendMessage(hWnd, WM_SETICON, ICON_SMALL, (LPARAM)smallIcon);

    // ✅ Show and Update Window
    ShowWindow(hWnd, nCmdShow);
    UpdateWindow(hWnd);

    Logger::Log(LogLevel::Info, "✅ Window created and displayed successfully.");
    return true;  // ✅ Return true for success
}

// ==========================================
// ✅ Register Window Class
// ==========================================
// Registers the application window class and terminates startup if registration fails.
void Engine::RegisterWindowClass(HINSTANCE hInstance) {
    WNDCLASSEX wc = {};
    wc.cbSize = sizeof(WNDCLASSEX);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"3DGameEngine";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC; // ✅ CS_OWNDC added here
    wc.hIcon = (HICON)LoadImage(hInstance, MAKEINTRESOURCE(IDI_THEFLETCHZONEGAMEENGINE), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE);
    wc.hIconSm = (HICON)LoadImage(hInstance, MAKEINTRESOURCE(IDI_THEFLETCHZONEGAMEENGINE), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);

    if (!RegisterClassEx(&wc)) {
        Logger::Log(LogLevel::Error, "❌ Failed to register window class.");
        MessageBox(nullptr, L"Failed to register window class.", L"Error", MB_OK | MB_ICONERROR);
        exit(EXIT_FAILURE);
    }

    Logger::Log(LogLevel::Info, "✅ Window class registered successfully.");
}

// ==========================================
// ✅ Input Handling
// ==========================================
// Samples input and stops the engine on Escape unless keyboard input belongs to the UI.
void Engine::ProcessInput() {
    input.Update();

    if (Engine::IsKeyboardCapturedByUI())
        return;

    if (input.IsKeyPressed(VK_ESCAPE)) {
        Logger::Log(LogLevel::Info, "🚪 ESC pressed — exiting...");
        isRunning = false;
    }
}

// ==========================================
// ✅ Game Update Logic
// ==========================================
// Advances timers/editor AI and updates gameplay only while the engine is Playing.
void Engine::Update() {
    timer.Tick();
    editorState.blackFlameAI.Update();
    if (Engine::GetState() == State::Playing)
        game.Update(timer.GetDeltaTime());
}

// ==========================================
// ✅ Rendering Frame
// ==========================================
// Delegates the current frame's rendering to Graphics; the parameter is retained for the engine API.
void Engine::Render(HWND hWnd) {
    (void)hWnd;
    Logger::Log(LogLevel::Debug, "🎮 Render()");
    graphics.Render(this->hWnd);
}

// ==========================================
// ✅ Message Handling (Unused in current window class)
// ==========================================
// Fallback window procedure retained for the Engine class interface; dispatches to DefWindowProc.
LRESULT CALLBACK Engine::WindowProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    return DefWindowProc(hWnd, message, wParam, lParam);
}

// ==========================================
// ✅ Engine Game Loop Wrapper
// ==========================================
// Ticks time, updates the splash/game state, and renders one frame while the splash is complete.
void Engine::GameLoop(HWND hWnd)
{
    timer.Tick();

    // Keep splash responsive/animated until it finishes.
    SplashScreen::Update(timer.GetDeltaTime());

    if (!SplashScreen::IsVisible())
    {
        editorState.blackFlameAI.Update();
        game.Update(timer.GetDeltaTime());
    }

    graphics.Render(hWnd);
}

// ==========================================
// ✅ Engine State
// ==========================================
namespace
{
    static Engine::State g_engineState = Engine::State::Editing;

    struct PlayModeSnapshot
    {
        std::string sceneSnapshot;
        uint32_t activeSelectedInstanceId = 0;
        std::vector<uint32_t> selectedInstanceIds;
        std::string sceneAssetPath;
        int focusedMaterialIndex = -1;
        bool valid = false;
    };

    static PlayModeSnapshot g_playModeSnapshot{};
}

// Returns the process-wide editor/play/pause state.
Engine::State Engine::GetState()
{
    return g_engineState;
}

// Changes the process-wide engine state and logs transitions.
void Engine::SetState(State s)
{
    if (g_engineState == s)
        return;

    g_engineState = s;
    Logger::Log(LogLevel::Info, std::format("Engine state -> {}",
        (s == State::Editing) ? "Editing" : (s == State::Playing) ? "Playing" : "Paused"));
}

// Captures editor state, clones the scene into RuntimeWorld, and enters Playing; Paused resumes directly.
bool Engine::StartPlayMode()
{
    if (g_engineState == State::Playing)
        return true;

    if (g_engineState == State::Paused)
    {
        g_engineState = State::Playing;
        Logger::Log(LogLevel::Info, "Engine state -> Playing", "[Engine]");
        return true;
    }

    g_playModeSnapshot.sceneSnapshot = Scene::SerializeToString();
    g_playModeSnapshot.activeSelectedInstanceId = Scene::GetSelectedInstanceId();
    g_playModeSnapshot.selectedInstanceIds = Scene::GetSelectedInstanceIds();
    g_playModeSnapshot.sceneAssetPath = UI::GetCurrentSceneAssetPath();
    g_playModeSnapshot.focusedMaterialIndex = g_engineInstance ? g_engineInstance->GetEditorState().focusedMaterialIndex : -1;
    g_playModeSnapshot.valid = true;

    if (!Scene::LoadFromString(g_playModeSnapshot.sceneSnapshot))
    {
        Logger::Log(LogLevel::Error, "Failed to create runtime snapshot for Play mode.", "[Engine]");
        g_playModeSnapshot = {};
        return false;
    }

    if (g_engineInstance)
    {
        RuntimeWorld& runtimeWorld = g_engineInstance->GetRuntimeWorld();
        if (!runtimeWorld.CloneFromScene())
        {
            Logger::Log(LogLevel::Error, "Failed to clone scene into RuntimeWorld for Play mode.", "[Engine]");
            g_playModeSnapshot = {};
            return false;
        }

        const RuntimeWorldStats stats = runtimeWorld.GetStats();
        Logger::Log(LogLevel::Info,
            std::format("RuntimeWorld cloned {} entities from editor scene. cameras={} meshRenderers={} players={} vaultNodes={} vaultCores={} vaultRings={} vaultExits={} vaultLords={}",
                stats.entities,
                stats.cameras,
                stats.meshRenderers,
                stats.playerControllers,
                stats.vaultNodes,
                stats.vaultCores,
                stats.vaultRings,
                stats.vaultExits,
                stats.vaultLords),
            "[Engine]");
    }

    Scene::RestoreSelectionState(g_playModeSnapshot.activeSelectedInstanceId, g_playModeSnapshot.selectedInstanceIds);
    g_engineState = State::Playing;
    Logger::Log(LogLevel::Info, "Engine state -> Playing", "[Engine]");
    return true;
}

// Toggles Playing and Paused, rejecting pause changes while Editing.
bool Engine::TogglePauseMode()
{
    if (g_engineState == State::Editing)
        return false;

    g_engineState = (g_engineState == State::Paused) ? State::Playing : State::Paused;
    Logger::Log(LogLevel::Info, std::format("Engine state -> {}", g_engineState == State::Paused ? "Paused" : "Playing"), "[Engine]");
    return true;
}

// Restores the editor snapshot and selection, clears RuntimeWorld, and returns to Editing.
bool Engine::StopPlayMode()
{
    if (g_engineState == State::Editing)
        return true;

    if (g_playModeSnapshot.valid)
    {
        if (!Scene::LoadFromString(g_playModeSnapshot.sceneSnapshot))
        {
            Logger::Log(LogLevel::Error, "Failed to restore editor scene snapshot when leaving Play mode.", "[Engine]");
            return false;
        }

        Scene::RestoreSelectionState(g_playModeSnapshot.activeSelectedInstanceId, g_playModeSnapshot.selectedInstanceIds);
        UI::SetCurrentSceneAssetPath(g_playModeSnapshot.sceneAssetPath);
        if (g_engineInstance)
            g_engineInstance->GetEditorState().focusedMaterialIndex = g_playModeSnapshot.focusedMaterialIndex;
    }

    if (g_engineInstance)
    {
        RuntimeWorld& runtimeWorld = g_engineInstance->GetRuntimeWorld();
        const size_t entityCount = runtimeWorld.GetEntityCount();
        runtimeWorld.Clear();
        if (entityCount > 0)
        {
            Logger::Log(LogLevel::Info,
                std::format("RuntimeWorld cleared on Stop Play ({} entities)", entityCount),
                "[RuntimeWorld]");
        }
    }

    g_playModeSnapshot = {};
    g_engineState = State::Editing;
    Logger::Log(LogLevel::Info, "Engine state -> Editing", "[Engine]");
    return true;
}

// Creates a new editor scene and clears runtime/editor selection state when not playing.
void Engine::NewScene()
{
    Scene::NewScene();
    UI::SetCurrentSceneAssetPath("");
    if (g_engineInstance)
    {
        if (g_engineState == State::Editing)
        {
            RuntimeWorld& runtimeWorld = g_engineInstance->GetRuntimeWorld();
            const size_t entityCount = runtimeWorld.GetEntityCount();
            runtimeWorld.Clear();
            if (entityCount > 0)
            {
                Logger::Log(LogLevel::Info,
                    std::format("RuntimeWorld cleared while editing: engine new scene ({} entities)", entityCount),
                    "[RuntimeWorld]");
            }
        }

        EditorState& editor = g_engineInstance->GetEditorState();
        editor.selection.Clear();
        editor.focusedMaterialIndex = -1;
    }
    Logger::Log(LogLevel::Info, "New scene created.", "[Engine]");
}

// Delegates saving the current scene asset to the UI scene service.
void Engine::SaveScene()
{
    if (UI::SaveCurrentSceneAsset())
        Logger::Log(LogLevel::Info, "Scene saved.", "[Engine]");
}

// Reloads the current scene asset through the UI scene service.
void Engine::LoadScene()
{
    if (UI::LoadSceneAssetFromPath(UI::GetCurrentSceneAssetPath()))
        Logger::Log(LogLevel::Info, "Scene loaded.", "[Engine]");
}
