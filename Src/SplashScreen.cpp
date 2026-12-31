#include "SplashScreen.h"
#include "Logger.h"
#include "imgui.h"
#include "ImGuiUtils.h"
#include <vector>
#include <format>
#include <algorithm>
#include <cmath>
#include <array>
#include "imgui_impl_dx12_custom.h"
#include "Graphics.h"
#include "BootProgress.h"
#include "SplashPreferences.h"
#include "Engine.h"
#include <Windows.h>
#include <commdlg.h>
#include <filesystem>
#include <fstream>
#include <locale>
#include <random>
#include <cctype>
#include <unordered_map>

// --------------------------------------------------------------
// Internal CPU-side storage
// --------------------------------------------------------------
namespace SplashScreen
{
    static Splash::Preferences s_bootPreferences;

    // Keep startup preferences outside scene files and the engine installation.
    static std::filesystem::path PreferencesPath()
    {
        wchar_t root[32768]{};
        const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", root, 32768);
        if (!length || length >= 32768)
            return {};
        return std::filesystem::path(root) / L"TFZ Engine" / L"Splash.cfg";
    }

    // Returns the engine-owned LocalAppData folder used for imported splash images.
    static std::filesystem::path CustomArtworkDirectory()
    {
        const auto preferencesPath = PreferencesPath();
        return preferencesPath.empty() ? std::filesystem::path{} : preferencesPath.parent_path() / L"SplashArtwork";
    }

    // Resolves only a validated imported filename inside the engine-owned artwork folder.
    static std::filesystem::path CustomArtworkPath(const std::string& filename)
    {
        return filename.empty() ? std::filesystem::path{} : CustomArtworkDirectory() / std::filesystem::path(filename);
    }

    // Checks PNG signature and extension, encoded file size, successful decode, and safe dimensions before import.
    static bool ValidateCustomArtwork(const std::filesystem::path& path, int& width, int& height)
    {
        width = 0;
        height = 0;
        std::string extension = path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c)
        {
            return static_cast<char>(std::tolower(c));
        });
        std::error_code ec;
        const auto fileSize = std::filesystem::file_size(path, ec);
        if (extension != ".png" || ec || fileSize == 0 || fileSize > 128ULL * 1024ULL * 1024ULL)
            return false;
        static constexpr unsigned char pngSignature[] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
        unsigned char signature[sizeof(pngSignature)]{};
        std::ifstream input(path, std::ios::binary);
        if (!input.read(reinterpret_cast<char*>(signature), sizeof(signature)) ||
            !std::equal(signature, signature + sizeof(signature), pngSignature))
            return false;

        int channels = 0;
        unsigned char* pixels = ImGuiUtils::LoadImageCPU(path.string().c_str(), width, height, channels);
        const bool valid = pixels && width > 0 && height > 0 && width <= 16384 && height <= 16384 &&
            static_cast<long long>(width) * height <= 100000000LL && channels > 0;
        if (pixels)
            ImGuiUtils::FreeCPUImage(pixels);
        if (!valid)
        {
            width = 0;
            height = 0;
        }
        return valid;
    }

    // Imports a validated PNG to LocalAppData so subsequent launches do not depend on its source location.
    static bool ImportCustomArtwork(const std::filesystem::path& source, std::string& filename, int& width, int& height)
    {
        if (!ValidateCustomArtwork(source, width, height))
            return false;
        try
        {
            const auto directory = CustomArtworkDirectory();
            if (directory.empty())
                return false;
            std::filesystem::create_directories(directory);
            const std::string importedFilename = source.filename().string();
            if (importedFilename.empty() || importedFilename.size() > 255 ||
                importedFilename.find_first_of("/\\:") != std::string::npos)
                return false;
            std::string storedFilename = importedFilename;
            auto destination = directory / std::filesystem::path(storedFilename);
            for (unsigned int suffix = 2; std::filesystem::exists(destination); ++suffix)
            {
                const std::string extension = source.extension().string();
                const std::string suffixText = " (" + std::to_string(suffix) + ")";
                const std::string stem = source.stem().string();
                const std::size_t maxStemLength = 255 - extension.size() - suffixText.size();
                storedFilename = stem.substr(0, maxStemLength) + suffixText + extension;
                destination = directory / std::filesystem::path(storedFilename);
            }
            auto temporary = destination;
            temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
            std::error_code ec;
            std::filesystem::copy_file(source, temporary, std::filesystem::copy_options::none, ec);
            if (ec || !MoveFileExW(temporary.c_str(), destination.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            {
                DeleteFileW(temporary.c_str());
                return false;
            }
            filename = storedFilename;
            return true;
        }
        catch (...) { return false; }
    }

    // Opens the existing Windows common-file dialog with a PNG-only filter and imports the chosen file.
    static bool BrowseCustomArtwork(std::string& filename, int& width, int& height, bool& fileChosen)
    {
        fileChosen = false;
        std::array<char, 32768> selectedPath{};
        const std::string initialDirectory = CustomArtworkDirectory().string();
        static constexpr char filter[] = "PNG images (*.png)\0*.png\0\0";
        OPENFILENAMEA dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = Graphics::GetInstance().GetHWND();
        dialog.lpstrFilter = filter;
        dialog.lpstrFile = selectedPath.data();
        dialog.nMaxFile = static_cast<DWORD>(selectedPath.size());
        dialog.lpstrInitialDir = initialDirectory.empty() ? nullptr : initialDirectory.c_str();
        dialog.lpstrDefExt = "png";
        dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
        if (!GetOpenFileNameA(&dialog))
            return false;
        fileChosen = true;
        std::string importedFilename;
        int importedWidth = 0;
        int importedHeight = 0;
        if (!ImportCustomArtwork(std::filesystem::path(selectedPath.data()), importedFilename,
            importedWidth, importedHeight))
            return false;
        filename = std::move(importedFilename);
        width = importedWidth;
        height = importedHeight;
        return true;
    }

    // Missing or unreadable settings should never prevent editor startup.
    static Splash::Preferences LoadPreferences()
    {
        try
        {
            std::ifstream input(PreferencesPath());
            input.imbue(std::locale::classic());
            return Splash::Preferences::Read(input);
        }
        catch (...) { return {}; }
    }

    // Replace the old file only after the new record has been written and closed.
    static bool SavePreferences(const Splash::Preferences& p)
    {
        try
        {
            const auto path = PreferencesPath();
            if (path.empty() || !p.Valid())
                return false;
            std::filesystem::create_directories(path.parent_path());
            auto temp = path;
            temp += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
            std::ofstream output(temp, std::ios::trunc);
            output.imbue(std::locale::classic());
            p.Write(output);
            output.close();
            if (output && MoveFileExW(temp.c_str(), path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                return true;
            DeleteFileW(temp.c_str());
        }
        catch (...) {}
        return false;
    }

    struct SplashPreviewRecord
    {
        ImTextureID texture = 0;
        int width = 0;
        int height = 0;
        bool unavailable = false;
    };

    static std::unordered_map<std::string, SplashPreviewRecord> s_splashPreviews;
    static ID3D12Device* s_splashPreviewDevice = nullptr;
    static ID3D12DescriptorHeap* s_splashPreviewHeap = nullptr;

    struct LiveSplashPreview
    {
        Splash::Preferences preferences;
        std::vector<std::string> paths;
        double elapsed = 0.0;
        float progress = 0.0f;
        float alpha = 1.0f;
        bool active = false;
    };

    static LiveSplashPreview s_livePreview;

    // Releases cached preview resources after the graphics queue has been fenced during renderer shutdown.
    void ReleasePreviewResources()
    {
        for (const auto& [key, preview] : s_splashPreviews)
        {
            (void)key;
            if (preview.texture)
                ImGuiUtils::ReleaseTexture(preview.texture);
        }
        s_splashPreviews.clear();
        s_splashPreviewDevice = nullptr;
        s_splashPreviewHeap = nullptr;
    }

    // Draws a cached artwork preview, decoding and uploading only when a new source is selected.
    static void DrawSplashPreview(const Splash::Preferences& preferences)
    {
        auto& graphics = Graphics::GetInstance();
        ID3D12Device* device = graphics.GetDevice();
        ID3D12DescriptorHeap* heap = graphics.GetImGuiSrvHeap();
        if (s_splashPreviewDevice != device || s_splashPreviewHeap != heap)
        {
            ReleasePreviewResources();
            s_splashPreviewDevice = device;
            s_splashPreviewHeap = heap;
        }

        const char* filename = "";
        std::string path;
        switch (preferences.selectedSplash)
        {
        case Splash::Preferences::DigitalForgeSplash:
            filename = "TFZ_Second.png";
            path = "Assets/Splash/TFZ_Second.png";
            break;
        case Splash::Preferences::CustomSplash:
            filename = preferences.customImageFilename.empty() ? "Custom artwork" : preferences.customImageFilename.c_str();
            path = CustomArtworkPath(preferences.customImageFilename).string();
            break;
        case Splash::Preferences::BlackFlameSplash:
        default:
            filename = "TheFletchZone_Splash.png";
            path = "Assets/Splash/TheFletchZone_Splash.png";
            break;
        }

        ImGui::Separator();
        ImGui::TextDisabled("Artwork preview");
        SplashPreviewRecord* preview = nullptr;
        if (device && heap && !path.empty())
        {
            auto [entry, inserted] = s_splashPreviews.try_emplace(path);
            preview = &entry->second;
            if (inserted)
            {
                int width = 0;
                int height = 0;
                int channels = 0;
                unsigned char* pixels = ImGuiUtils::LoadImageCPU(path.c_str(), width, height, channels);
                if (pixels)
                {
                    preview->texture = ImGuiUtils::CreateTextureFromMemory(pixels, width, height, channels);
                    ImGuiUtils::FreeCPUImage(pixels);
                    preview->width = width;
                    preview->height = height;
                }
                preview->unavailable = !preview->texture;
            }
        }

        const UINT dpi = graphics.GetHWND() ? GetDpiForWindow(graphics.GetHWND()) : 96;
        const float dpiScale = dpi ? static_cast<float>(dpi) / 96.0f : 1.0f;
        const ImVec2 available = ImGui::GetContentRegionAvail();
        const float maxWidth = (std::min)(320.0f * dpiScale, available.x);
        const float maxHeight = 180.0f * dpiScale;
        if (preview && preview->texture && preview->width > 0 && preview->height > 0 && maxWidth > 0.0f)
        {
            const float scale = (std::min)(maxWidth / static_cast<float>(preview->width),
                maxHeight / static_cast<float>(preview->height));
            const ImVec2 size(static_cast<float>(preview->width) * scale,
                static_cast<float>(preview->height) * scale);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (std::max)(0.0f, (available.x - size.x) * 0.5f));
            ImGui::Image(preview->texture, size);
            ImGui::TextDisabled("%s — %d x %d", filename, preview->width, preview->height);
        }
        else
        {
            const char* placeholder = device && heap ?
                (preview && preview->unavailable ? "Preview unavailable for this image" : "Preview unavailable") :
                "Preview unavailable while graphics is initializing";
            ImGui::TextDisabled("%s", placeholder);
            if (preview && preview->width > 0 && preview->height > 0)
                ImGui::TextDisabled("%s — %d x %d", filename, preview->width, preview->height);
            else
                ImGui::TextDisabled("%s", filename);
        }
    }

    static bool StartLivePreview(const Splash::Preferences& preferences);

    static bool DrawSplashTimingControl(const char* label, float& value, float minValue, float maxValue, float step)
    {
        bool changed = false;
        ImGui::PushID(label);
        ImGui::TextUnformatted(label);
        ImGui::SameLine();
        if (ImGui::SmallButton("-"))
        {
            value = (std::max)(minValue, value - step);
            changed = true;
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(96.0f);
        const float previousValue = value;
        const bool inputChanged = ImGui::InputFloat("##value", &value, 0.0f, 0.0f, "%.2f s");
        if (!std::isfinite(value))
            value = previousValue;
        else
        {
            value = std::clamp(value, minValue, maxValue);
            changed = inputChanged || changed;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("+"))
        {
            value = (std::min)(maxValue, value + step);
            changed = true;
        }
        ImGui::PopID();
        return changed;
    }

    // Edit next-launch settings independently from the currently presented splash.
    void DrawStartupMenu()
    {
        if (!ImGui::BeginMenu("Startup"))
            return;
        if (ImGui::BeginMenu("Splash Screen"))
        {
            static auto draft = s_bootPreferences;
            static const char* result = "";
            ImGui::TextDisabled("Changes apply on next launch");
            bool changed = ImGui::Checkbox("Enable splash screen", &draft.enabled);
            ImGui::BeginDisabled(!draft.enabled);
            const char* modes[] = { "Single", "Sequential", "Random (one image)" };
            const int previousMode = draft.mode;
            changed |= ImGui::Combo("Playback", &draft.mode, modes, 3);
            if (previousMode != draft.mode && draft.mode != Splash::Preferences::Single &&
                draft.selectedSplash == Splash::Preferences::CustomSplash)
            {
                draft.selectedSplash = Splash::Preferences::BlackFlameSplash;
                changed = true;
            }
            const char* splashChoices[] = {
                "Black Flame (TheFletchZone_Splash.png)",
                "Digital Forge (TFZ_Second.png)",
                "Custom"
            };
            ImGui::BeginDisabled(draft.mode != Splash::Preferences::Single);
            changed |= ImGui::Combo("Selected Splash", &draft.selectedSplash, splashChoices, 3);
            if (ImGui::Button("Browse PNG..."))
            {
                bool fileChosen = false;
                if (BrowseCustomArtwork(draft.customImageFilename, draft.customImageWidth, draft.customImageHeight, fileChosen))
                {
                    draft.selectedSplash = Splash::Preferences::CustomSplash;
                    draft.mode = Splash::Preferences::Single;
                    changed = true;
                    result = "Custom PNG imported; save settings to apply";
                }
                else if (fileChosen || CommDlgExtendedError() != 0)
                    result = "PNG selection or import failed";
            }
            ImGui::SameLine();
            if (ImGui::Button("Clear") &&
                (!draft.customImageFilename.empty() || draft.selectedSplash == Splash::Preferences::CustomSplash))
            {
                draft.customImageFilename.clear();
                draft.customImageWidth = 0;
                draft.customImageHeight = 0;
                if (draft.selectedSplash == Splash::Preferences::CustomSplash)
                    draft.selectedSplash = Splash::Preferences::BlackFlameSplash;
                changed = true;
            }
            ImGui::EndDisabled();
            DrawSplashPreview(draft);
            ImGui::BeginDisabled(Engine::GetState() != Engine::State::Editing || s_livePreview.active);
            if (ImGui::Button("Preview Splash"))
                result = StartLivePreview(draft) ? "Preview running; press Escape to close" : "Preview could not be started";
            ImGui::EndDisabled();
            const char* loadingBarThemes[] = { "Automatic", "Black Flame", "Digital Forge" };
            changed |= ImGui::Combo("Loading Bar Theme", &draft.loadingBarTheme, loadingBarThemes, 3);
            ImGui::BeginDisabled(draft.mode != Splash::Preferences::Sequential);
            const char* transitionEffects[] = { "None", "Crossfade", "Fade Through Black" };
            changed |= ImGui::Combo("Transition", &draft.transitionEffect, transitionEffects, 3);
            changed |= DrawSplashTimingControl("Transition duration", draft.transitionDuration, 0.10f, 3.00f, 0.05f);
            ImGui::EndDisabled();
            if (ImGui::BeginMenu("Presentation Style"))
            {
                const char* styles[] = { "Classic", "Minimal", "Cinematic", "Artwork Only" };
                for (int i = 0; i < 4; ++i)
                {
                    if (ImGui::MenuItem(styles[i], nullptr, draft.presentationStyle == i))
                    {
                        draft.presentationStyle = i;
                        changed = true;
                    }
                }
                ImGui::EndMenu();
            }
            changed |= DrawSplashTimingControl("Minimum display", draft.minimum, 0.25f, 15.0f, 0.25f);
            changed |= DrawSplashTimingControl("Fade duration", draft.fade, 0.1f, 5.0f, 0.05f);
            changed |= ImGui::Checkbox("Loading bar", &draft.progress);
            changed |= ImGui::Checkbox("Status messages", &draft.status);
            ImGui::EndDisabled();
            if (ImGui::Button("Reset to defaults"))
            {
                draft = {};
                changed = true;
            }
            if (changed)
                result = "Unsaved changes";
            ImGui::SameLine();
            if (ImGui::Button("Save settings"))
                result = SavePreferences(draft) ? "Saved for next launch" : "Save failed";
            ImGui::TextUnformatted(result);
            ImGui::EndMenu();
        }
        ImGui::EndMenu();
    }

    struct SplashImageRecord
    {
        std::string path;
        unsigned char* pixels = nullptr;
        int width = 0;
        int height = 0;
        int channels = 0;
        ImTextureID texture = 0;
        bool uploaded = false;
    };

    static Splash::SplashSequence s_sequence;
    static std::vector<SplashImageRecord> s_images;
    static std::size_t s_currentImage = 0;
    static std::size_t s_transitionFromImage = 0;
    static double s_transitionStart = 0.0;
    static float s_activeTransitionDuration = 0.0f;
    static bool s_transitionActive = false;
    static std::string statusMessage;         // Status text below splash
    static float splashRemaining = 0.0f; // For future fade-out effect

    enum class SplashState
    {
        ImageLoadingPending,
        ImageDecoded,
        GPUUploadPending,
        ImageReady,
        PermanentlyUnavailable,
        ProceduralFallback,
        FadingOut,
        Completed
    };

    static constexpr float kProgressCatchUpRate = 2.5f;
    static SplashState s_state = SplashState::ImageLoadingPending;
    static float s_fadeAlpha = 1.0f;
    static float s_displayedProgress = 0.0f;
    static double s_flameAnimationTime = 0.0;
    static float s_completionGlowRemaining = 0.0f;
    static bool s_completionGlowTriggered = false;

    static float s_minShowTime = 0.0f;
    static double s_elapsedSinceShow = 0.0;

    static bool s_statusExplicit = false;    // Track explicit status text
    static bool s_showRequested = false;
    static bool s_finishRequested = false;
    static bool s_failureLogged = false;
    static bool s_fallbackLogged = false;
    static bool s_completionLogged = false;
    static bool s_renderUnavailableLogged = false;
    static int s_lastUpdatedImGuiFrame = -1;
    static int s_lastUploadAttemptImGuiFrame = -1;

    static void AdvanceDisplayedProgress(float dt)
    {
        const float actualProgress = std::clamp(Boot::GetProgress().overall, 0.0f, 1.0f);
        s_displayedProgress = std::clamp(s_displayedProgress, 0.0f, actualProgress);

        const float elapsed = (std::max)(dt, 0.0f);
        const float blend = 1.0f - std::exp(-kProgressCatchUpRate * elapsed);
        s_displayedProgress += (actualProgress - s_displayedProgress) * blend;
        s_displayedProgress = std::clamp(s_displayedProgress, 0.0f, actualProgress);
    }

    // Synchronizes the active stable sequence slot with its independently owned CPU/GPU image record.
    static bool SyncCurrentImage()
    {
        const auto slot = s_sequence.CurrentSlot();
        if (!slot || *slot >= s_images.size())
            return false;
        s_currentImage = *slot;
        return true;
    }

    // Returns the normalized, frame-rate-independent progress of the active artwork transition.
    static float SplashTransitionProgress()
    {
        if (!s_transitionActive || s_activeTransitionDuration <= 0.0f)
            return 1.0f;
        const float progress = std::clamp(static_cast<float>((s_elapsedSinceShow - s_transitionStart) /
            s_activeTransitionDuration), 0.0f, 1.0f);
        if (progress >= 1.0f)
            s_transitionActive = false;
        return progress;
    }

    // Moves the displayed image only after its texture is ready and starts an appropriately time-clamped sequential transition.
    static void UpdateDisplayedSplashSelection()
    {
        const auto slot = s_sequence.CurrentSlot();
        if (!slot || *slot >= s_images.size() || !s_images[*slot].uploaded)
            return;
        const std::size_t target = *slot;
        if (target == s_currentImage)
            return;

        s_transitionActive = false;
        if (s_bootPreferences.mode == Splash::Preferences::Sequential &&
            s_bootPreferences.transitionEffect != Splash::Preferences::NoTransition)
        {
            const float availableTime = (std::max)(0.0f,
                s_minShowTime - static_cast<float>(s_elapsedSinceShow));
            const float duration = (std::min)(s_bootPreferences.transitionDuration, availableTime);
            if (duration > 0.0f)
            {
                s_transitionFromImage = s_currentImage;
                s_transitionStart = s_elapsedSinceShow;
                s_activeTransitionDuration = duration;
                s_transitionActive = true;
            }
        }
        s_currentImage = target;
    }

    static void DrawCenteredSplashImage(ImGuiViewport* vp, float alpha);
    static void DrawRecommendedSplashLayout(ImGuiViewport* vp, float alpha);
    static void DrawFallbackSplash(ImGuiViewport* vp, float alpha);
    static void DrawMinimalSplashLayout(ImGuiViewport* vp, float alpha);
    static void DrawCinematicSplashLayout(ImGuiViewport* vp, float alpha);
    static void DrawArtworkOnlySplash(ImGuiViewport* vp, float alpha);
    static std::string CurrentSplashStatus();

    static void ActivateFallback(const char* reason)
    {
        if (s_state == SplashState::ProceduralFallback)
            return;

        s_state = SplashState::ProceduralFallback;
        if (!s_fallbackLogged)
        {
            Logger::Log(LogLevel::Warning, std::format("⚠️ Splash: procedural fallback activated ({})", reason));
            s_fallbackLogged = true;
        }
    }

    // Decodes one ordered splash slot into caller-owned CPU memory and marks the slot available only when decoding succeeds.
    static bool LoadSplashImage(const char* imagePath)
    {
        SplashImageRecord image;
        image.path = imagePath ? imagePath : "";
        const std::size_t slot = s_sequence.AddImage(image.path);
        image.pixels = image.path.empty() ? nullptr : ImGuiUtils::LoadImageCPU(
            image.path.c_str(), image.width, image.height, image.channels);

        const bool valid = image.pixels && image.width > 0 && image.height > 0 && image.channels > 0;
        if (valid)
        {
            s_sequence.MarkAvailable(slot);
            Logger::Log(LogLevel::Info, std::format("✅ Splash image decoded: '{}' {}x{} ({} channels)",
                image.path, image.width, image.height, image.channels));
        }
        else
        {
            if (image.pixels)
                ImGuiUtils::FreeCPUImage(image.pixels);
            image.pixels = nullptr;
            s_sequence.MarkUnavailable(slot);
            Logger::Log(LogLevel::Warning, std::format("⚠️ Splash image unavailable or corrupted: '{}'", image.path));
        }

        s_images.push_back(std::move(image));
        return valid;
    }

    // Maps the persisted artwork choice to its path, keeping artwork selection independent from sequence slots.
    static const char* SelectedSplashPath(int selection, const char* blackFlamePath, const char* digitalForgePath,
        const char* customPath)
    {
        switch (selection)
        {
        case Splash::Preferences::DigitalForgeSplash:
            return digitalForgePath;
        case Splash::Preferences::CustomSplash:
            return customPath;
        case Splash::Preferences::BlackFlameSplash:
        default:
            return blackFlamePath;
        }
    }

    // --------------------------------------------------------------
    // 1. CPU-ONLY load (safe during early engine init)
    // --------------------------------------------------------------
    bool Initialize(const char* imagePath)
    {
        Logger::Log(LogLevel::Info, "🖼 SplashScreen::Initialize (CPU decode only)");

        if (std::any_of(s_images.begin(), s_images.end(), [](const SplashImageRecord& image)
            { return image.texture != 0; }))
            Graphics::GetInstance().FlushGPU();
        for (SplashImageRecord& image : s_images)
        {
            if (image.pixels)
                ImGuiUtils::FreeCPUImage(image.pixels);
            if (image.texture)
                ImGuiUtils::ReleaseTexture(image.texture);
        }
        s_images.clear();
        s_sequence = Splash::SplashSequence{};
        s_currentImage = 0;
        s_transitionActive = false;
        s_activeTransitionDuration = 0.0f;

        s_bootPreferences = LoadPreferences();
        s_minShowTime = s_bootPreferences.minimum;
        if (!s_bootPreferences.enabled)
        {
            s_showRequested = false;
            s_state = SplashState::Completed;
            return true; // Intentionally skipped. No recovery presentation needed.
        }

        // Keep both stable artwork slots available so decode or upload failure can select the alternate.
        const char* primary = imagePath ? imagePath : "Assets/Splash/TheFletchZone_Splash.png";
        const char* secondary = "Assets/Splash/TFZ_Second.png";
        const std::string customPath = CustomArtworkPath(s_bootPreferences.customImageFilename).string();
        std::minstd_rand rng(static_cast<unsigned>(GetTickCount64() ^ GetCurrentProcessId()));
        const bool reverse = s_bootPreferences.mode == Splash::Preferences::RandomOne &&
            std::bernoulli_distribution{ 0.5 }(rng);
        bool firstReady = false;
        bool secondReady = false;
        if (s_bootPreferences.mode == Splash::Preferences::Single)
        {
            const int alternateSelection = s_bootPreferences.selectedSplash == Splash::Preferences::BlackFlameSplash
                ? Splash::Preferences::DigitalForgeSplash
                : Splash::Preferences::BlackFlameSplash;
            const char* selected = SelectedSplashPath(s_bootPreferences.selectedSplash, primary, secondary, customPath.c_str());
            const char* alternate = SelectedSplashPath(alternateSelection, primary, secondary, customPath.c_str());
            firstReady = LoadSplashImage(selected);
            secondReady = LoadSplashImage(alternate);
        }
        else
        {
            firstReady = LoadSplashImage(reverse ? secondary : primary);
            secondReady = LoadSplashImage(reverse ? primary : secondary);
        }
        if (!firstReady && !secondReady)
        {
            s_state = SplashState::PermanentlyUnavailable;
            s_failureLogged = true;
            ActivateFallback("all splash images are unavailable");
            return false;
        }

        s_sequence.SelectNextAvailable();
        SyncCurrentImage();
        s_state = SplashState::ImageDecoded;
        s_fadeAlpha = 1.0f;
        s_displayedProgress = 0.0f;
        s_flameAnimationTime = 0.0;
        s_completionGlowRemaining = 0.0f;
        s_completionGlowTriggered = false;
        s_transitionActive = false;
        s_activeTransitionDuration = 0.0f;
        s_failureLogged = false;
        s_fallbackLogged = false;
        s_completionLogged = false;
        s_renderUnavailableLogged = false;
        s_lastUpdatedImGuiFrame = -1;
        s_lastUploadAttemptImGuiFrame = -1;

        return true;
    }

    // --------------------------------------------------------------
    // Helper: upload GPU texture only when the render pipeline is ready
    // --------------------------------------------------------------
    void EnsureGPUTexture()
    {
        if (!s_showRequested || s_state == SplashState::FadingOut || s_sequence.IsFrozen())
            return;

        // A standby image only needs an upload if the selected image fails.
        if (s_bootPreferences.mode != Splash::Preferences::Sequential &&
            s_currentImage < s_images.size() && s_images[s_currentImage].uploaded)
            return;
        const auto candidate = s_sequence.NextUploadCandidate();
        if (!candidate)
        {
            if (s_sequence.AvailableCount() == 0)
                ActivateFallback("no decoded splash images remain");
            return;
        }
        SplashImageRecord& image = s_images[*candidate];

        if (ImGui::GetCurrentContext())
        {
            const int frame = ImGui::GetFrameCount();
            if (frame == s_lastUploadAttemptImGuiFrame)
                return;
            s_lastUploadAttemptImGuiFrame = frame;
        }

        ImTextureID fontTex = 0;
        if (ImGui::GetCurrentContext())
            fontTex = ImGui::GetIO().Fonts ? ImGui::GetIO().Fonts->TexID : 0;

         static double s_lastEnterLog = -1000.0;
         const double nowEnter = ImGui::GetCurrentContext() ? ImGui::GetTime() : 0.0;
         if (nowEnter - s_lastEnterLog > 1.0)
         {
             s_lastEnterLog = nowEnter;
             Logger::Log(LogLevel::Info, std::format(
                 "🧪 SplashScreen::EnsureGPUTexture() enter | gpuUploaded={} splashTex=0x{:016X} fontTex=0x{:016X} cpuPixels={} imguiCtx={}",
                  image.uploaded ? 1 : 0,
                  (uint64_t)image.texture,
                 (uint64_t)fontTex,
                  (void*)image.pixels,
                 (void*)ImGui::GetCurrentContext()));
         }

        if (!image.pixels)
         {
               s_sequence.MarkUnavailable(*candidate);
               if (s_sequence.AvailableCount() == 0)
                  ActivateFallback("all splash images are unavailable");
             return;
         }

        if (!s_sequence.BeginUploadAttempt(*candidate))
          {
               s_sequence.MarkUnavailable(*candidate);
               if (s_sequence.AvailableCount() == 0)
                   ActivateFallback("GPU texture upload retry limit reached");
              return;
          }

         // Do not hard-gate on IsUploadReady here. The upload path uses its own temporary
         // command allocator/list and CreateTextureFromMemory() validates DX12 objects.
         static double s_lastAttemptLog = -1000.0;
         const double now = ImGui::GetCurrentContext() ? ImGui::GetTime() : 0.0;
         if (now - s_lastAttemptLog > 1.0)
         {
             s_lastAttemptLog = now;
             Logger::Log(LogLevel::Info,
                 std::format("🔼 SplashScreen::EnsureGPUTexture() - attempting upload {}x{} (channels={})",
                      image.width, image.height, image.channels));
         }

         ImTextureID tex = ImGuiUtils::CreateTextureFromMemory(
              image.pixels,
              image.width,
              image.height,
              image.channels);

         Logger::Log(LogLevel::Info,
             std::format("🧪 SplashScreen::EnsureGPUTexture() - CreateTextureFromMemory returned 0x{:016X}", (uint64_t)tex));

         if (!tex)
         {
              if (!s_failureLogged)
              {
                  Logger::Log(LogLevel::Warning,
                      "⚠️ Splash: recoverable GPU texture upload failure");
                  s_failureLogged = true;
              }
                const auto* sequenceImage = s_sequence.GetImage(*candidate);
                if (sequenceImage && sequenceImage->uploadAttempts >= Splash::SplashSequence::MaxUploadAttempts)
               {
                    s_sequence.MarkUnavailable(*candidate);
                    if (s_sequence.AvailableCount() == 0)
                       ActivateFallback("GPU texture upload failed for all images");
               }
             return;
         }

         if (fontTex && tex == fontTex)
         {
              Logger::Log(LogLevel::Warning, std::format(
                  "⚠️ Splash: descriptor allocation returned FONT TexID (0x{:016X})",
                 (uint64_t)tex));
              image.texture = 0;
              const auto* sequenceImage = s_sequence.GetImage(*candidate);
              if (sequenceImage && sequenceImage->uploadAttempts >= Splash::SplashSequence::MaxUploadAttempts)
              {
                  s_sequence.MarkUnavailable(*candidate);
                  if (s_sequence.AvailableCount() == 0)
                      ActivateFallback("descriptor allocation failed for all images");
              }
             return;
         }

          image.texture = tex;
          image.uploaded = true;
          s_sequence.MarkReady(*candidate);
          if (s_sequence.CurrentSlot() == candidate)
              s_state = SplashState::ImageReady;

         Logger::Log(LogLevel::Info,
             std::format("✅ SplashScreen::EnsureGPUTexture() - Texture uploaded (TexID = 0x{:016X})",
                  (uint64_t)image.texture));
     }

    // --------------------------------------------------------------
    // 2. Set status text
    // --------------------------------------------------------------
    void SetStatusText(const char* text)
    {
        statusMessage = (text ? text : "");
        s_statusExplicit = true;
    }

    // --------------------------------------------------------------
    // 3. Render splash screen (GPU texture created here on first frame)
    // --------------------------------------------------------------
    void Render()
    {
        // --------------------------------------------------
        // 0. Respect splash lifetime
        // --------------------------------------------------
        if (!IsVisible())
            return;

        if (!ImGui::GetCurrentContext())
        {
            s_state = SplashState::Completed;
            if (!s_renderUnavailableLogged)
            {
                Logger::Log(LogLevel::Warning, "⚠️ Splash skipped: rendering infrastructure is unavailable.");
                s_renderUnavailableLogged = true;
            }
            return;
        }

        ImGuiViewport* vp = ImGui::GetMainViewport();
        if (!vp)
        {
            s_state = SplashState::Completed;
            if (!s_renderUnavailableLogged)
            {
                Logger::Log(LogLevel::Warning, "⚠️ Splash skipped: rendering infrastructure is unavailable.");
                s_renderUnavailableLogged = true;
            }
            return;
        }

        const float alpha = (s_state == SplashState::FadingOut) ? s_fadeAlpha : 1.0f;
        if (s_state == SplashState::ProceduralFallback || s_state == SplashState::PermanentlyUnavailable ||
            (s_state == SplashState::FadingOut &&
                (s_currentImage >= s_images.size() || !s_images[s_currentImage].uploaded)))
            DrawFallbackSplash(vp, alpha);
        else
        {
            switch (s_bootPreferences.presentationStyle)
            {
            case Splash::Preferences::Minimal:
                DrawMinimalSplashLayout(vp, alpha);
                break;
            case Splash::Preferences::Cinematic:
                DrawCinematicSplashLayout(vp, alpha);
                break;
            case Splash::Preferences::ArtworkOnly:
                DrawArtworkOnlySplash(vp, alpha);
                break;
            case Splash::Preferences::Classic:
            default:
                DrawRecommendedSplashLayout(vp, alpha);
                break;
            }
        }
    }

    static void DrawCenteredSplashImage(ImGuiViewport* vp, float alpha)
    {
        if (!vp || s_currentImage >= s_images.size() || !s_images[s_currentImage].texture)
            return;
        SplashImageRecord& image = s_images[s_currentImage];

        // Diagnostics: if we are drawing but see the font circle, the issue is likely shader/PSO sampling
        // or SRV contents being overwritten (not TexID equality). Log occasionally.
        {
            static double s_lastDrawLog = -1000.0;
            const double now = ImGui::GetCurrentContext() ? ImGui::GetTime() : 0.0;
            if (now - s_lastDrawLog > 1.0)
            {
                s_lastDrawLog = now;
                ImTextureID fontTex = 0;
                if (ImGui::GetCurrentContext() && ImGui::GetIO().Fonts)
                    fontTex = ImGui::GetIO().Fonts->TexID;

                Logger::Log(LogLevel::Info, std::format(
                    "🖼️ SplashDraw | splashTex=0x{:016X} fontTex=0x{:016X} cpuSize={}x{} vpSize=({:.0f},{:.0f}) alpha={:.2f}",
                    (uint64_t)image.texture,
                    (uint64_t)fontTex,
                    image.width,
                    image.height,
                    vp->Size.x,
                    vp->Size.y,
                    alpha));
            }
        }

        ImDrawList* draw = ImGui::GetForegroundDrawList(vp);
        if (!draw)
            return;

        const ImVec2 screen = vp->Size;
        if (screen.x <= 0 || screen.y <= 0)
            return;
        const auto drawImage = [&](const SplashImageRecord& artwork, float imageAlpha)
        {
            if (!artwork.texture || artwork.width <= 0 || artwork.height <= 0 || imageAlpha <= 0.0f)
                return;
            const float aspect = static_cast<float>(artwork.width) / static_cast<float>(artwork.height);
            const float targetHeight = (std::min)(screen.y * 0.70f, screen.x * 0.80f / aspect);
            const float targetWidth = targetHeight * aspect;
            const ImVec2 pos(vp->Pos.x + (screen.x - targetWidth) * 0.5f,
                vp->Pos.y + (screen.y - targetHeight) * 0.5f);
            draw->AddImage(artwork.texture, pos, ImVec2(pos.x + targetWidth, pos.y + targetHeight),
                ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255,
                    static_cast<int>(std::clamp(imageAlpha, 0.0f, 1.0f) * 255.0f)));
        };
        const float transition = SplashTransitionProgress();
        if (s_transitionActive && s_transitionFromImage < s_images.size() &&
            s_images[s_transitionFromImage].uploaded)
        {
            const bool throughBlack = s_bootPreferences.transitionEffect == Splash::Preferences::FadeThroughBlack;
            drawImage(s_images[s_transitionFromImage], alpha * (throughBlack ? 1.0f - (std::min)(transition * 2.0f, 1.0f) : 1.0f));
            if (throughBlack)
            {
                const float black = 1.0f - std::abs(transition * 2.0f - 1.0f);
                draw->AddRectFilled(vp->Pos, ImVec2(vp->Pos.x + screen.x, vp->Pos.y + screen.y),
                    IM_COL32(0, 0, 0, static_cast<int>(std::clamp(black * alpha, 0.0f, 1.0f) * 255.0f)));
            }
            drawImage(image, alpha * (throughBlack ? (std::max)(transition * 2.0f - 1.0f, 0.0f) : transition));
        }
        else
            drawImage(image, alpha);
    }

    // Resolves the latest visible boot message consistently across non-classic styles.
    static std::string CurrentSplashStatus()
    {
        if (!statusMessage.empty())
            return statusMessage;

        const BootProgress& progress = Boot::GetProgress();
        if (!progress.status.empty())
            return progress.status;

        const auto& lines = Boot::GetLines();
        return lines.empty() ? std::string{} : lines.back().text;
    }

    // Draws the active artwork edge-to-edge, optionally retaining Classic's dark overlay.
    static void DrawCoverSplashImage(ImGuiViewport* vp, float alpha, bool darken = true)
    {
        if (!vp || s_currentImage >= s_images.size() || !s_images[s_currentImage].texture)
            return;
        ImDrawList* draw = ImGui::GetBackgroundDrawList(vp);
        if (!draw)
            return;

        const ImVec2 screenPos = vp->Pos;
        const ImVec2 screenSize = vp->Size;
        if (screenSize.x <= 1.0f || screenSize.y <= 1.0f)
            return;

        const float clampedAlpha = std::clamp(alpha, 0.0f, 1.0f);
        const auto drawImage = [&](const SplashImageRecord& artwork, float imageAlpha)
        {
            if (!artwork.texture || artwork.width <= 0 || artwork.height <= 0 || imageAlpha <= 0.0f)
                return;
            const float imageAspect = static_cast<float>(artwork.width) / static_cast<float>(artwork.height);
            const float screenAspect = screenSize.x / screenSize.y;
            ImVec2 uvMin(0.0f, 0.0f);
            ImVec2 uvMax(1.0f, 1.0f);
            if (imageAspect > screenAspect)
            {
                const float crop = (1.0f - screenAspect / imageAspect) * 0.5f;
                uvMin.x = crop;
                uvMax.x = 1.0f - crop;
            }
            else if (imageAspect < screenAspect)
            {
                const float crop = (1.0f - imageAspect / screenAspect) * 0.5f;
                uvMin.y = crop;
                uvMax.y = 1.0f - crop;
            }
            draw->AddImage(artwork.texture, screenPos,
                ImVec2(screenPos.x + screenSize.x, screenPos.y + screenSize.y), uvMin, uvMax,
                IM_COL32(255, 255, 255, static_cast<int>(std::clamp(imageAlpha, 0.0f, 1.0f) * 255.0f)));
        };
        const float transition = SplashTransitionProgress();
        if (s_transitionActive && s_transitionFromImage < s_images.size() &&
            s_images[s_transitionFromImage].uploaded)
        {
            const bool throughBlack = s_bootPreferences.transitionEffect == Splash::Preferences::FadeThroughBlack;
            drawImage(s_images[s_transitionFromImage], clampedAlpha *
                (throughBlack ? 1.0f - (std::min)(transition * 2.0f, 1.0f) : 1.0f));
            if (throughBlack)
            {
                const float black = 1.0f - std::abs(transition * 2.0f - 1.0f);
                draw->AddRectFilled(screenPos, ImVec2(screenPos.x + screenSize.x, screenPos.y + screenSize.y),
                    IM_COL32(0, 0, 0, static_cast<int>(black * clampedAlpha * 255.0f)));
            }
            drawImage(s_images[s_currentImage], clampedAlpha *
                (throughBlack ? (std::max)(transition * 2.0f - 1.0f, 0.0f) : transition));
        }
        else
            drawImage(s_images[s_currentImage], clampedAlpha);

        if (darken)
        {
            const ImU32 overlayCol = IM_COL32(8, 10, 14, static_cast<int>(150.0f * clampedAlpha));
            draw->AddRectFilled(
                screenPos,
                ImVec2(screenPos.x + screenSize.x, screenPos.y + screenSize.y),
                overlayCol);
        }
    }

    // Presents artwork without a panel and keeps the compact loading controls below it.
    static void DrawMinimalSplashLayout(ImGuiViewport* vp, float alpha)
    {
        if (!vp)
            return;

        DrawCenteredSplashImage(vp, alpha);
        ImDrawList* draw = ImGui::GetForegroundDrawList(vp);
        if (!draw || vp->Size.x <= 1.0f || vp->Size.y <= 1.0f)
            return;

        const float scale = std::clamp(ImGui::GetFontSize() / 16.0f, 0.75f, 2.0f);
        const float pad = 28.0f * scale;
        const float width = (std::min)(420.0f * scale, vp->Size.x - pad * 2.0f);
        if (width <= 0.0f)
            return;

        const float left = vp->Pos.x + (vp->Size.x - width) * 0.5f;
        const float bottom = vp->Pos.y + vp->Size.y - 26.0f * scale;
        const float alphaScale = std::clamp(alpha, 0.0f, 1.0f);
        const std::string message = CurrentSplashStatus();
        const std::string percent = std::format("{}%", (int)std::round(s_displayedProgress * 100.0f));
        if (s_bootPreferences.status && !message.empty())
        {
            draw->AddText(ImVec2(left, bottom - 20.0f * scale),
                IM_COL32(255, 255, 255, (int)(210.0f * alphaScale)), message.c_str());
        }
        if (!s_bootPreferences.progress)
            return;

        const float barHeight = (std::max)(2.0f, 3.0f * scale);
        const ImU32 track = IM_COL32(255, 255, 255, (int)(70.0f * alphaScale));
        const ImU32 fill = IM_COL32(170, 125, 255, (int)(235.0f * alphaScale));
        draw->AddRectFilled(ImVec2(left, bottom), ImVec2(left + width, bottom + barHeight), track);
        draw->AddRectFilled(ImVec2(left, bottom), ImVec2(left + width * s_displayedProgress, bottom + barHeight), fill);
        const ImVec2 percentSize = ImGui::CalcTextSize(percent.c_str());
        draw->AddText(ImVec2(left + width - percentSize.x, bottom - 20.0f * scale),
            IM_COL32(255, 255, 255, (int)(225.0f * alphaScale)), percent.c_str());
    }

    // Draws a compact, time-animated black flame and layered glow around the displayed progress edge.
    static void DrawBlackFlameLoadingBar(ImDrawList* draw, ImVec2 barMin, float barWidth,
        float barHeight, float progress, float scale, float alpha, double animationTime)
    {
        if (!draw || barWidth <= 0.0f || barHeight <= 0.0f)
            return;

        const float clampedProgress = std::clamp(progress, 0.0f, 1.0f);
        const float fillWidth = barWidth * clampedProgress;
        const ImVec2 barMax(barMin.x + barWidth, barMin.y + barHeight);
        const ImU32 track = IM_COL32(5, 5, 9, static_cast<int>(235.0f * alpha));
        draw->AddRectFilled(barMin, barMax, track, 2.0f * scale);
        draw->AddRect(barMin, barMax, IM_COL32(105, 35, 75, static_cast<int>(145.0f * alpha)),
            2.0f * scale, 0, (std::max)(1.0f, scale));

        if (fillWidth > 0.0f)
        {
            const ImVec2 fillMax(barMin.x + fillWidth, barMax.y);
            draw->AddRectFilledMultiColor(barMin, fillMax,
                IM_COL32(112, 12, 38, static_cast<int>(245.0f * alpha)),
                IM_COL32(106, 34, 160, static_cast<int>(245.0f * alpha)),
                IM_COL32(73, 24, 126, static_cast<int>(245.0f * alpha)),
                IM_COL32(91, 8, 34, static_cast<int>(245.0f * alpha)));
        }

        const double phase = animationTime;
        const float flicker = 0.82f + 0.12f * std::sin(static_cast<float>(phase * 8.3)) +
            0.06f * std::sin(static_cast<float>(phase * 13.7 + 1.2));
        const float flameWidth = 27.0f * scale * flicker;
        const float flameHeight = 34.0f * scale * (0.94f + 0.08f * std::sin(static_cast<float>(phase * 5.1)));
        const float horizontalSway = (2.5f * std::sin(static_cast<float>(phase * 2.6)) +
            0.8f * std::sin(static_cast<float>(phase * 4.1 + 0.7))) * scale;
        const ImVec2 flameCenter(barMin.x + fillWidth + horizontalSway, barMin.y + barHeight * 0.5f);
        const float flameAlpha = std::clamp(alpha, 0.0f, 1.0f);
        const ImU32 crimsonGlow = IM_COL32(255, 24, 55, static_cast<int>(70.0f * flameAlpha * flicker));
        const ImU32 violetGlow = IM_COL32(145, 55, 255, static_cast<int>(62.0f * flameAlpha * flicker));
        draw->AddCircleFilled(flameCenter, 17.0f * scale, violetGlow, 16);
        draw->AddCircleFilled(flameCenter, 11.0f * scale, crimsonGlow, 12);
        if (clampedProgress >= 0.995f)
        {
            const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(phase * 4.0));
            draw->AddCircleFilled(flameCenter, (13.0f + 4.0f * pulse) * scale,
                IM_COL32(255, 65, 130, static_cast<int>(55.0f * pulse * flameAlpha)), 16);
        }

        const auto drawTongue = [&](const std::array<ImVec2, 3>& shape)
        {
            std::array<ImVec2, 3> tongue{};
            for (std::size_t i = 0; i < shape.size(); ++i)
            {
                const float sway = std::sin(static_cast<float>(phase * 8.0 + i * 1.9)) * 0.018f;
                tongue[i] = ImVec2(flameCenter.x + (shape[i].x + sway) * flameWidth,
                    flameCenter.y + shape[i].y * flameHeight);
            }
            draw->AddConvexPolyFilled(tongue.data(), static_cast<int>(tongue.size()),
                IM_COL32(7, 5, 10, static_cast<int>(250.0f * flameAlpha)));
            draw->AddPolyline(tongue.data(), static_cast<int>(tongue.size()),
                IM_COL32(255, 25, 55, static_cast<int>(150.0f * flameAlpha * flicker)),
                ImDrawFlags_Closed, 2.4f * scale);
            draw->AddPolyline(tongue.data(), static_cast<int>(tongue.size()),
                IM_COL32(160, 65, 255, static_cast<int>(175.0f * flameAlpha * flicker)),
                ImDrawFlags_Closed, 1.0f * scale);
        };
        static constexpr std::array<ImVec2, 3> leftTongue = {
            ImVec2(-0.25f, -0.10f), ImVec2(-0.38f, -0.55f), ImVec2(-0.04f, -0.25f)
        };
        static constexpr std::array<ImVec2, 3> rightTongue = {
            ImVec2(0.10f, -0.16f), ImVec2(0.43f, -0.47f), ImVec2(0.29f, -0.07f)
        };
        drawTongue(leftTongue);
        drawTongue(rightTongue);

        static constexpr std::array<ImVec2, 9> flameShape = {
            ImVec2(-0.34f, 0.42f), ImVec2(-0.43f, 0.14f), ImVec2(-0.31f, -0.12f),
            ImVec2(-0.18f, -0.34f), ImVec2(0.03f, -0.50f), ImVec2(0.19f, -0.31f),
            ImVec2(0.34f, -0.10f), ImVec2(0.43f, 0.16f), ImVec2(0.34f, 0.42f)
        };
        std::array<ImVec2, flameShape.size()> points{};
        for (std::size_t i = 0; i < flameShape.size(); ++i)
        {
            const float sway = std::sin(static_cast<float>(phase * 9.0 + i * 0.73)) * 0.025f;
            points[i] = ImVec2(flameCenter.x + (flameShape[i].x + sway) * flameWidth,
                flameCenter.y + flameShape[i].y * flameHeight);
        }

        draw->AddConvexPolyFilled(points.data(), static_cast<int>(points.size()),
            IM_COL32(7, 5, 10, static_cast<int>(250.0f * flameAlpha)));
        draw->AddPolyline(points.data(), static_cast<int>(points.size()),
            IM_COL32(255, 25, 55, static_cast<int>(175.0f * flameAlpha * flicker)),
            ImDrawFlags_Closed, 3.0f * scale);
        draw->AddPolyline(points.data(), static_cast<int>(points.size()),
            IM_COL32(160, 65, 255, static_cast<int>(210.0f * flameAlpha * flicker)),
            ImDrawFlags_Closed, 1.4f * scale);

    }

    // Draws the Digital Forge bar entirely with ImDrawList primitives and no additional GPU resources.
    static void DrawDigitalForgeLoadingBar(ImDrawList* draw, ImVec2 barMin, float barWidth,
        float barHeight, float progress, float scale, float alpha, double animationTime,
        float completionGlow)
    {
        if (!draw || barWidth <= 0.0f || barHeight <= 0.0f)
            return;

        const float clampedProgress = std::clamp(progress, 0.0f, 1.0f);
        const float fillWidth = barWidth * clampedProgress;
        const ImVec2 barMax(barMin.x + barWidth, barMin.y + barHeight);
        const float corner = 2.0f * scale;
        const ImU32 trackTop = IM_COL32(42, 48, 57, static_cast<int>(245.0f * alpha));
        const ImU32 trackBottom = IM_COL32(13, 17, 23, static_cast<int>(250.0f * alpha));

        if (completionGlow > 0.0f)
        {
            const int glowAlpha = static_cast<int>(75.0f * std::clamp(completionGlow, 0.0f, 1.0f) * alpha);
            draw->AddRect(ImVec2(barMin.x - 2.0f * scale, barMin.y - 2.0f * scale),
                ImVec2(barMax.x + 2.0f * scale, barMax.y + 2.0f * scale),
                IM_COL32(255, 112, 42, glowAlpha), corner + scale, 0, 2.0f * scale);
        }

        draw->AddRectFilledMultiColor(barMin, barMax, trackTop, trackTop, trackBottom, trackBottom);
        draw->AddRect(barMin, barMax, IM_COL32(116, 132, 147, static_cast<int>(120.0f * alpha)),
            corner, 0, (std::max)(1.0f, scale));
        for (int line = 1; line <= 3; ++line)
        {
            const float y = barMin.y + barHeight * static_cast<float>(line) / 4.0f;
            draw->AddLine(ImVec2(barMin.x + 3.0f * scale, y), ImVec2(barMax.x - 3.0f * scale, y),
                IM_COL32(160, 173, 184, static_cast<int>((line == 1 ? 18.0f : 9.0f) * alpha)),
                (std::max)(1.0f, scale * 0.5f));
        }

        if (fillWidth <= 0.0f)
            return;

        const ImVec2 fillMax(barMin.x + fillWidth, barMax.y);
        draw->AddRectFilledMultiColor(barMin, fillMax,
            IM_COL32(15, 91, 174, static_cast<int>(245.0f * alpha)),
            IM_COL32(35, 169, 255, static_cast<int>(250.0f * alpha)),
            IM_COL32(13, 102, 202, static_cast<int>(245.0f * alpha)),
            IM_COL32(8, 52, 118, static_cast<int>(245.0f * alpha)));

        draw->PushClipRect(barMin, fillMax, true);
        const double streakSpan = static_cast<double>(fillWidth + 26.0f * scale);
        for (int streak = 0; streak < 3; ++streak)
        {
            const float streakWidth = 12.0f * scale;
            float streakX = static_cast<float>(std::fmod(animationTime * 62.0 + streak * 83.0, streakSpan));
            streakX = barMin.x + streakX - streakWidth;
            draw->AddRectFilledMultiColor(ImVec2(streakX, barMin.y + scale),
                ImVec2(streakX + streakWidth, barMax.y - scale),
                IM_COL32(70, 190, 255, 0), IM_COL32(120, 220, 255, static_cast<int>(45.0f * alpha)),
                IM_COL32(70, 190, 255, 0), IM_COL32(70, 190, 255, 0));
        }

        std::array<ImVec2, 13> shimmer{};
        for (std::size_t i = 0; i < shimmer.size(); ++i)
        {
            const float x = barMin.x + fillWidth * static_cast<float>(i) / static_cast<float>(shimmer.size() - 1);
            const float wave = std::sin(static_cast<float>(animationTime * 4.2 + i * 0.82));
            shimmer[i] = ImVec2(x, barMin.y + barHeight * 0.24f + wave * barHeight * 0.08f);
        }
        draw->AddPolyline(shimmer.data(), static_cast<int>(shimmer.size()),
            IM_COL32(148, 224, 255, static_cast<int>(38.0f * alpha)),
            ImDrawFlags_None, (std::max)(1.0f, scale));
        draw->PopClipRect();

        const float edgeX = barMin.x + fillWidth;
        const float edgeCenterY = barMin.y + barHeight * 0.5f;
        const float glowStrength = std::clamp(0.82f + 0.12f *
            std::sin(static_cast<float>(animationTime * 5.0)), 0.0f, 1.0f);
        draw->AddCircleFilled(ImVec2(edgeX, edgeCenterY), 7.0f * scale,
            IM_COL32(255, 111, 35, static_cast<int>(48.0f * alpha * glowStrength)), 16);
        draw->AddRectFilled(ImVec2(edgeX - 1.0f * scale, barMin.y),
            ImVec2(edgeX + 1.0f * scale, barMax.y),
            IM_COL32(255, 139, 55, static_cast<int>(245.0f * alpha)));

        if (completionGlow > 0.0f)
        {
            const int glowAlpha = static_cast<int>(165.0f * std::clamp(completionGlow, 0.0f, 1.0f) * alpha);
            draw->AddRectFilled(barMin, barMax, IM_COL32(255, 119, 43, glowAlpha), corner);
        }
    }

    // Identifies Digital Forge artwork for a stable image slot, excluding imported custom filenames.
    static bool IsDigitalForgeSplashAt(std::size_t imageIndex)
    {
        if (imageIndex >= s_images.size())
            return false;
        const std::filesystem::path currentPath(s_images[imageIndex].path);
        if (!s_bootPreferences.customImageFilename.empty() &&
            currentPath.lexically_normal() == CustomArtworkPath(s_bootPreferences.customImageFilename).lexically_normal())
            return false;
        return currentPath.filename() == "TFZ_Second.png";
    }

    // Identifies the currently displayed artwork for automatic loading-bar theme selection.
    static bool IsDigitalForgeSplash()
    {
        return IsDigitalForgeSplashAt(s_currentImage);
    }

    // Resolves automatic or manual bar styling from the active artwork; callers restrict animated styles to Cinematic mode.
    static bool UseDigitalForgeLoadingBar()
    {
        if (s_bootPreferences.loadingBarTheme == Splash::Preferences::DigitalForgeBar)
            return true;
        if (s_bootPreferences.loadingBarTheme == Splash::Preferences::BlackFlameBar)
            return false;
        return IsDigitalForgeSplash();
    }

    // Presents full-screen artwork with the animated loading bar in the cinematic presentation only.
    static void DrawCinematicSplashLayout(ImGuiViewport* vp, float alpha)
    {
        if (!vp || vp->Size.x <= 1.0f || vp->Size.y <= 1.0f)
            return;

        DrawCoverSplashImage(vp, alpha, false);
        ImDrawList* draw = ImGui::GetForegroundDrawList(vp);
        if (!draw)
            return;

        const float scale = std::clamp(ImGui::GetFontSize() / 16.0f, 0.75f, 2.0f);
        const float alphaScale = std::clamp(alpha, 0.0f, 1.0f);
        const ImVec2 min = vp->Pos;
        const ImVec2 max(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y);
        const float gradientTop = max.y - vp->Size.y * 0.32f;
        const ImU32 clear = IM_COL32(8, 10, 18, 0);
        const ImU32 shade = IM_COL32(8, 10, 18, (int)(185.0f * alphaScale));
        draw->AddRectFilledMultiColor(ImVec2(min.x, gradientTop), max, clear, clear, shade, shade);

        const float pad = (std::min)(40.0f * scale, vp->Size.x * 0.08f);
        const float percentGap = 28.0f * scale;
        const ImVec2 percentMaxSize = ImGui::CalcTextSize("100%");
        const float percentColumnWidth = percentMaxSize.x;
        const float assemblyWidth = (std::min)(520.0f * scale,
            (std::max)(0.0f, vp->Size.x - pad * 2.0f));
        const float barWidth = assemblyWidth - percentGap - percentColumnWidth;
        if (barWidth <= 0.0f)
            return;

        const float assemblyLeft = min.x + (vp->Size.x - assemblyWidth) * 0.5f;
        const float left = assemblyLeft;
        const std::string message = CurrentSplashStatus();
        const std::string percent = std::format("{}%", (int)std::round(s_displayedProgress * 100.0f));
        const ImVec2 percentSize = ImGui::CalcTextSize(percent.c_str());
        const float barHeight = (std::max)(5.0f, 7.0f * scale);
        const float statusHeight = ImGui::GetTextLineHeight();
        const float desiredOffset = 22.0f * (vp->Size.y / 1080.0f) * scale;
        const float availableOffset = (std::max)(0.0f,
            66.0f * scale - barHeight - 14.0f * scale - statusHeight - 8.0f * scale);
        const float downwardOffset = (std::min)(desiredOffset, availableOffset);
        const float bottom = max.y - 66.0f * scale + downwardOffset;
        if (s_bootPreferences.progress)
        {
            const float transition = SplashTransitionProgress();
            const bool blendThemes = s_transitionActive &&
                s_bootPreferences.loadingBarTheme == Splash::Preferences::Automatic &&
                s_transitionFromImage < s_images.size() &&
                IsDigitalForgeSplashAt(s_transitionFromImage) != IsDigitalForgeSplashAt(s_currentImage);
            const auto drawTheme = [&](bool digitalForge, float themeAlpha)
            {
                if (digitalForge)
                    DrawDigitalForgeLoadingBar(draw, ImVec2(left, bottom), barWidth, barHeight,
                        s_displayedProgress, scale, themeAlpha, s_flameAnimationTime,
                        s_completionGlowRemaining / 0.75f);
                else
                    DrawBlackFlameLoadingBar(draw, ImVec2(left, bottom), barWidth, barHeight,
                        s_displayedProgress, scale, themeAlpha, s_flameAnimationTime);
            };
            if (blendThemes)
            {
                drawTheme(IsDigitalForgeSplashAt(s_transitionFromImage), alphaScale);
                drawTheme(IsDigitalForgeSplashAt(s_currentImage), alphaScale * transition);
            }
            else
                drawTheme(UseDigitalForgeLoadingBar(), alphaScale);
            draw->AddText(ImVec2(left + barWidth + percentGap,
                bottom + (barHeight - percentSize.y) * 0.5f),
                IM_COL32(255, 255, 255, (int)(255.0f * alphaScale)), percent.c_str());
        }
        if (s_bootPreferences.status && !message.empty())
        {
            draw->AddText(ImVec2(left, bottom + barHeight + 14.0f * scale),
                IM_COL32(255, 255, 255, (int)(220.0f * alphaScale)), message.c_str());
        }
    }

    // Shows only the full-screen splash artwork, with no loading or status overlays.
    static void DrawArtworkOnlySplash(ImGuiViewport* vp, float alpha)
    {
        DrawCoverSplashImage(vp, alpha, false);
    }

    // Resolves and caches artwork using the editor preview cache without borrowing startup image records.
    static SplashPreviewRecord* GetLivePreviewArtwork(const std::string& path)
    {
        if (path.empty())
            return nullptr;

        auto [entry, inserted] = s_splashPreviews.try_emplace(path);
        SplashPreviewRecord& preview = entry->second;
        if (inserted)
        {
            int channels = 0;
            unsigned char* pixels = ImGuiUtils::LoadImageCPU(path.c_str(), preview.width, preview.height, channels);
            if (pixels)
            {
                preview.texture = ImGuiUtils::CreateTextureFromMemory(pixels, preview.width, preview.height, channels);
                ImGuiUtils::FreeCPUImage(pixels);
            }
            preview.unavailable = !preview.texture;
            if (preview.unavailable)
            {
                preview.width = 0;
                preview.height = 0;
            }
        }
        return &preview;
    }

    // Starts a single preview transaction from the live draft, choosing a private playback order and timer.
    static bool StartLivePreview(const Splash::Preferences& preferences)
    {
        if (Engine::GetState() != Engine::State::Editing || s_livePreview.active)
            return false;

        LiveSplashPreview preview{};
        preview.preferences = preferences;
        const std::string blackFlame = "Assets/Splash/TheFletchZone_Splash.png";
        const std::string digitalForge = "Assets/Splash/TFZ_Second.png";
        const std::string custom = CustomArtworkPath(preferences.customImageFilename).string();
        if (preferences.mode == Splash::Preferences::Single)
        {
            switch (preferences.selectedSplash)
            {
            case Splash::Preferences::DigitalForgeSplash:
                preview.paths.push_back(digitalForge);
                break;
            case Splash::Preferences::CustomSplash:
                preview.paths.push_back(custom);
                break;
            case Splash::Preferences::BlackFlameSplash:
            default:
                preview.paths.push_back(blackFlame);
                break;
            }
        }
        else if (preferences.mode == Splash::Preferences::RandomOne)
        {
            std::minstd_rand rng(static_cast<unsigned>(GetTickCount64() ^ GetCurrentProcessId()));
            preview.paths.push_back(std::bernoulli_distribution{ 0.5 }(rng) ? digitalForge : blackFlame);
        }
        else
        {
            preview.paths = { blackFlame, digitalForge };
        }

        preview.active = true;
        s_livePreview = std::move(preview);
        return true;
    }

    // Draws a cached preview image with cover cropping that follows current viewport dimensions.
    static void DrawLivePreviewArtwork(ImDrawList* draw, ImVec2 min, ImVec2 size,
        const SplashPreviewRecord* artwork, float alpha)
    {
        if (!draw || !artwork || !artwork->texture || artwork->width <= 0 || artwork->height <= 0 ||
            size.x <= 1.0f || size.y <= 1.0f)
            return;

        const float imageAspect = static_cast<float>(artwork->width) / static_cast<float>(artwork->height);
        const float viewportAspect = size.x / size.y;
        ImVec2 uvMin(0.0f, 0.0f);
        ImVec2 uvMax(1.0f, 1.0f);
        if (imageAspect > viewportAspect)
        {
            const float visibleU = viewportAspect / imageAspect;
            uvMin.x = (1.0f - visibleU) * 0.5f;
            uvMax.x = 1.0f - uvMin.x;
        }
        else if (imageAspect < viewportAspect)
        {
            const float visibleV = imageAspect / viewportAspect;
            uvMin.y = (1.0f - visibleV) * 0.5f;
            uvMax.y = 1.0f - uvMin.y;
        }
        draw->AddImage(artwork->texture, min, ImVec2(min.x + size.x, min.y + size.y), uvMin, uvMax,
            IM_COL32(255, 255, 255, static_cast<int>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f)));
    }

    // Blends available preview textures in-place using the selected effect and caller-owned draw list.
    static void DrawLivePreviewTransition(ImDrawList* draw, ImVec2 min, ImVec2 size,
        const SplashPreviewRecord* outgoing, const SplashPreviewRecord* incoming, float alpha,
        int effect, float progress)
    {
        if (!outgoing || !outgoing->texture || !incoming || !incoming->texture || progress >= 1.0f)
        {
            DrawLivePreviewArtwork(draw, min, size, incoming ? incoming : outgoing, alpha);
            return;
        }
        const bool throughBlack = effect == Splash::Preferences::FadeThroughBlack;
        const float outgoingAlpha = alpha * (throughBlack ? 1.0f - (std::min)(progress * 2.0f, 1.0f) : 1.0f - progress);
        const float incomingAlpha = alpha * (throughBlack ? (std::max)(progress * 2.0f - 1.0f, 0.0f) : progress);
        DrawLivePreviewArtwork(draw, min, size, outgoing, outgoingAlpha);
        if (throughBlack)
        {
            const float black = 1.0f - std::abs(progress * 2.0f - 1.0f);
            draw->AddRectFilled(min, ImVec2(min.x + size.x, min.y + size.y),
                IM_COL32(0, 0, 0, static_cast<int>(std::clamp(black * alpha, 0.0f, 1.0f) * 255.0f)));
        }
        DrawLivePreviewArtwork(draw, min, size, incoming, incomingAlpha);
    }

    // Draws preview-only progress with the selected automatic or manual loading-bar theme.
    static void DrawLivePreviewBar(ImDrawList* draw, ImVec2 min, float width, float height, float scale, float alpha,
        float progress, double animationTime, const Splash::Preferences& preferences, bool digitalForge,
        bool transitionActive = false, bool outgoingDigitalForge = false, float transitionProgress = 1.0f)
    {
        if (!preferences.progress || !draw || width <= 0.0f || height <= 0.0f)
            return;

        const bool useDigitalForge = preferences.loadingBarTheme == Splash::Preferences::DigitalForgeBar ||
            (preferences.loadingBarTheme == Splash::Preferences::Automatic && digitalForge);
        const bool useOutgoingDigitalForge = preferences.loadingBarTheme == Splash::Preferences::Automatic && outgoingDigitalForge;
        if (transitionActive && preferences.loadingBarTheme == Splash::Preferences::Automatic &&
            useDigitalForge != useOutgoingDigitalForge)
        {
            const auto drawTheme = [&](bool digital, float themeAlpha)
            {
                if (digital)
                    DrawDigitalForgeLoadingBar(draw, min, width, height, progress, scale, themeAlpha, animationTime, 0.0f);
                else
                    DrawBlackFlameLoadingBar(draw, min, width, height, progress, scale, themeAlpha, animationTime);
            };
            drawTheme(useOutgoingDigitalForge, alpha);
            drawTheme(useDigitalForge, alpha * transitionProgress);
            return;
        }
        if (useDigitalForge)
            DrawDigitalForgeLoadingBar(draw, min, width, height, progress, scale, alpha, animationTime, 0.0f);
        else
            DrawBlackFlameLoadingBar(draw, min, width, height, progress, scale, alpha, animationTime);
    }

    // Renders an editor-blocking splash replay with independent timing, fading, artwork selection, and progress.
    void DrawPreviewOverlay()
    {
        if (!s_livePreview.active)
            return;
        if (Engine::GetState() != Engine::State::Editing || !ImGui::GetCurrentContext())
        {
            s_livePreview.active = false;
            return;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        {
            s_livePreview.active = false;
            return;
        }

        ImGuiViewport* viewport = ImGui::GetMainViewport();
        if (!viewport || viewport->Size.x <= 1.0f || viewport->Size.y <= 1.0f)
            return;

        const float dt = (std::max)(ImGui::GetIO().DeltaTime, 0.0f);
        const float minimum = (std::max)(s_livePreview.preferences.minimum, 0.25f);
        s_livePreview.elapsed += dt;
        s_livePreview.progress = std::clamp(static_cast<float>(s_livePreview.elapsed / minimum), 0.0f, 1.0f);
        if (s_livePreview.elapsed > minimum)
            s_livePreview.alpha = std::clamp(1.0f - static_cast<float>((s_livePreview.elapsed - minimum) /
                (std::max)(s_livePreview.preferences.fade, 0.1f)), 0.0f, 1.0f);
        if (s_livePreview.alpha <= 0.0f)
        {
            s_livePreview.active = false;
            return;
        }

        std::array<std::string, 2> availablePaths{};
        std::array<SplashPreviewRecord*, 2> availableArtwork{};
        std::size_t availableCount = 0;
        for (const std::string& path : s_livePreview.paths)
        {
            SplashPreviewRecord* candidate = GetLivePreviewArtwork(path);
            if (candidate && candidate->texture && availableCount < availablePaths.size())
            {
                availablePaths[availableCount] = path;
                availableArtwork[availableCount] = candidate;
                ++availableCount;
            }
        }

        std::size_t imageIndex = 0;
        std::string activeArtworkPath = availableCount ? availablePaths[0] : std::string{};
        std::string outgoingArtworkPath;
        SplashPreviewRecord* outgoingArtwork = nullptr;
        SplashPreviewRecord* artwork = availableCount ? availableArtwork[0] : nullptr;
        bool previewTransitionActive = false;
        float previewTransitionProgress = 1.0f;
        if (s_livePreview.preferences.mode == Splash::Preferences::Sequential && availableCount > 1)
        {
            const double slotDuration = static_cast<double>(minimum) / static_cast<double>(availableCount);
            imageIndex = (std::min)(static_cast<std::size_t>(s_livePreview.elapsed / slotDuration), availableCount - 1);
            activeArtworkPath = availablePaths[imageIndex];
            artwork = availableArtwork[imageIndex];
            if (imageIndex > 0 && s_livePreview.preferences.transitionEffect != Splash::Preferences::NoTransition)
            {
                const double boundary = slotDuration * static_cast<double>(imageIndex);
                const double duration = (std::min)(static_cast<double>(s_livePreview.preferences.transitionDuration),
                    (std::min)(slotDuration, static_cast<double>(minimum) - boundary));
                const double elapsedInTransition = s_livePreview.elapsed - boundary;
                if (duration > 0.0 && elapsedInTransition >= 0.0 && elapsedInTransition < duration)
                {
                    outgoingArtwork = availableArtwork[imageIndex - 1];
                    outgoingArtworkPath = availablePaths[imageIndex - 1];
                    previewTransitionActive = true;
                    previewTransitionProgress = static_cast<float>(elapsedInTransition / duration);
                }
            }
        }

        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoNav;
        ImGui::SetNextWindowPos(viewport->Pos, ImGuiCond_Always);
        ImGui::SetNextWindowSize(viewport->Size, ImGuiCond_Always);
        ImGui::SetNextWindowViewport(viewport->ID);
        ImGui::SetNextWindowBgAlpha(0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin("##LiveSplashPreviewOverlay", nullptr, flags);
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const ImVec2 min = viewport->Pos;
        const ImVec2 max(viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y);
        const float alpha = s_livePreview.alpha;
        const float scale = std::clamp(ImGui::GetFontSize() / 16.0f, 0.75f, 2.0f);
        const int tintAlpha = static_cast<int>(alpha * 255.0f);
        draw->AddRectFilled(min, max, IM_COL32(0, 0, 0, tintAlpha));

        const bool digitalForge = std::filesystem::path(activeArtworkPath).filename() == "TFZ_Second.png";
        const bool outgoingDigitalForge = std::filesystem::path(outgoingArtworkPath).filename() == "TFZ_Second.png";
        switch (s_livePreview.preferences.presentationStyle)
        {
        case Splash::Preferences::ArtworkOnly:
            DrawLivePreviewTransition(draw, min, viewport->Size, outgoingArtwork, artwork, alpha,
                s_livePreview.preferences.transitionEffect, previewTransitionProgress);
            if (!artwork || !artwork->texture)
                draw->AddText(ImVec2(min.x + 24.0f * scale, min.y + 24.0f * scale),
                    IM_COL32(255, 255, 255, tintAlpha), "Splash artwork unavailable");
            break;
        case Splash::Preferences::Minimal:
        {
            DrawLivePreviewTransition(draw, min, viewport->Size, outgoingArtwork, artwork, alpha,
                s_livePreview.preferences.transitionEffect, previewTransitionProgress);
            const float width = (std::min)(420.0f * scale, viewport->Size.x - 56.0f * scale);
            const float left = min.x + (viewport->Size.x - width) * 0.5f;
            const float bottom = max.y - 44.0f * scale;
            if (s_livePreview.preferences.status)
                draw->AddText(ImVec2(left, bottom - 25.0f * scale), IM_COL32(255, 255, 255, tintAlpha), "Preparing the editor preview...");
            DrawLivePreviewBar(draw, ImVec2(left, bottom), width, 5.0f * scale, scale, alpha,
                s_livePreview.progress, s_livePreview.elapsed, s_livePreview.preferences, digitalForge,
                previewTransitionActive, outgoingDigitalForge, previewTransitionProgress);
            break;
        }
        case Splash::Preferences::Cinematic:
        {
            DrawLivePreviewTransition(draw, min, viewport->Size, outgoingArtwork, artwork, alpha,
                s_livePreview.preferences.transitionEffect, previewTransitionProgress);
            draw->AddRectFilledMultiColor(ImVec2(min.x, max.y - viewport->Size.y * 0.32f), max,
                IM_COL32(8, 10, 18, 0), IM_COL32(8, 10, 18, 0),
                IM_COL32(8, 10, 18, static_cast<int>(185.0f * alpha)), IM_COL32(8, 10, 18, static_cast<int>(185.0f * alpha)));
            const float width = (std::min)(520.0f * scale, viewport->Size.x - 80.0f * scale);
            const ImVec2 barMin(min.x + (viewport->Size.x - width) * 0.5f, max.y - 72.0f * scale);
            DrawLivePreviewBar(draw, barMin, width, 7.0f * scale, scale, alpha,
                s_livePreview.progress, s_livePreview.elapsed, s_livePreview.preferences, digitalForge,
                previewTransitionActive, outgoingDigitalForge, previewTransitionProgress);
            if (s_livePreview.preferences.progress)
                draw->AddText(ImVec2(barMin.x + width + 10.0f * scale, barMin.y - 2.0f * scale),
                    IM_COL32(255, 255, 255, tintAlpha), std::format("{}%", static_cast<int>(s_livePreview.progress * 100.0f)).c_str());
            if (s_livePreview.preferences.status)
                draw->AddText(ImVec2(barMin.x, barMin.y + 18.0f * scale), IM_COL32(255, 255, 255, tintAlpha), "Preparing the editor preview...");
            break;
        }
        case Splash::Preferences::Classic:
        default:
        {
            DrawLivePreviewTransition(draw, min, viewport->Size, outgoingArtwork, artwork, alpha,
                s_livePreview.preferences.transitionEffect, previewTransitionProgress);
            draw->AddRectFilled(min, max, IM_COL32(8, 10, 14, static_cast<int>(150.0f * alpha)));
            const float panelWidth = (std::min)(560.0f * scale, viewport->Size.x - 44.0f * scale);
            const float panelHeight = (std::min)(360.0f * scale, viewport->Size.y - 48.0f * scale);
            const ImVec2 panelMin(min.x + (viewport->Size.x - panelWidth) * 0.5f,
                min.y + (viewport->Size.y - panelHeight) * 0.5f);
            const ImVec2 panelMax(panelMin.x + panelWidth, panelMin.y + panelHeight);
            draw->AddRectFilled(panelMin, panelMax, IM_COL32(13, 17, 24, static_cast<int>(220.0f * alpha)), 8.0f * scale);
            draw->AddRect(panelMin, panelMax, IM_COL32(255, 255, 255, static_cast<int>(48.0f * alpha)), 8.0f * scale);
            draw->AddText(ImVec2(panelMin.x + 26.0f * scale, panelMin.y + 22.0f * scale),
                IM_COL32(255, 255, 255, tintAlpha), "Booting TheFletchZone Engine");
            if (artwork && artwork->texture)
            {
                const float artHeight = panelHeight * 0.48f;
                const float aspect = static_cast<float>(artwork->width) / static_cast<float>(artwork->height);
                const float artWidth = (std::min)(panelWidth - 52.0f * scale, artHeight * aspect);
                const ImVec2 artMin(panelMin.x + (panelWidth - artWidth) * 0.5f,
                    panelMin.y + 60.0f * scale);
                DrawLivePreviewTransition(draw, artMin, ImVec2(artWidth, artHeight), outgoingArtwork, artwork, alpha,
                    s_livePreview.preferences.transitionEffect, previewTransitionProgress);
            }
            else
                draw->AddText(ImVec2(panelMin.x + 26.0f * scale, panelMin.y + 100.0f * scale),
                    IM_COL32(255, 255, 255, tintAlpha), "Splash artwork unavailable");
            if (s_livePreview.preferences.status)
                draw->AddText(ImVec2(panelMin.x + 26.0f * scale, panelMax.y - 64.0f * scale),
                    IM_COL32(220, 224, 232, tintAlpha), "Preparing the editor preview...");
            DrawLivePreviewBar(draw, ImVec2(panelMin.x + 26.0f * scale, panelMax.y - 34.0f * scale),
                panelWidth - 52.0f * scale, 8.0f * scale, scale, alpha,
                s_livePreview.progress, s_livePreview.elapsed, s_livePreview.preferences, digitalForge,
                previewTransitionActive, outgoingDigitalForge, previewTransitionProgress);
            if (s_livePreview.preferences.progress)
                draw->AddText(ImVec2(panelMax.x - 52.0f * scale, panelMax.y - 58.0f * scale),
                    IM_COL32(255, 255, 255, tintAlpha), std::format("{}%", static_cast<int>(s_livePreview.progress * 100.0f)).c_str());
            break;
        }
        }

        const char* artworkLabel = !s_livePreview.preferences.customImageFilename.empty() &&
            activeArtworkPath == CustomArtworkPath(s_livePreview.preferences.customImageFilename).string() ? "Custom" :
            (digitalForge ? "Digital Forge" : "Black Flame");
        draw->AddText(ImVec2(min.x + 16.0f * scale, min.y + 12.0f * scale),
            IM_COL32(255, 255, 255, static_cast<int>(175.0f * alpha)), artworkLabel);
        const char* closeHint = "Press Escape to close preview";
        const ImVec2 hintSize = ImGui::CalcTextSize(closeHint);
        draw->AddText(ImVec2(max.x - hintSize.x - 16.0f * scale, max.y - hintSize.y - 12.0f * scale),
            IM_COL32(255, 255, 255, static_cast<int>(175.0f * alpha)), closeHint);
        ImGui::End();
        ImGui::PopStyleVar(2);
    }

    // Reports whether a live replay is active so editor input stays reserved until dismissal.
    bool IsPreviewActive()
    {
        return s_livePreview.active;
    }

    static void DrawRecommendedSplashLayout(ImGuiViewport* vp, float alpha)
    {
        if (!vp)
            return;

        DrawCoverSplashImage(vp, alpha);

        const BootProgress& b = Boot::GetProgress();
        const auto& lines = Boot::GetLines();

        const ImVec2 screenPos = vp->Pos;
        const ImVec2 screenSize = vp->Size;
        if (screenSize.x <= 1.0f || screenSize.y <= 1.0f)
            return;

        const float pad = 22.0f;
        const float panelW = (std::min)(560.0f, screenSize.x - pad * 2.0f);

        // Roughly match the mock: centered block, slightly above true center.
        const float panelH = 420.0f;
        const ImVec2 panelPos(screenPos.x + (screenSize.x - panelW) * 0.5f,
            screenPos.y + (screenSize.y - panelH) * 0.5f);

        ImGui::SetNextWindowPos(panelPos, ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(panelW, panelH), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.55f * std::clamp(alpha, 0.0f, 1.0f));

        ImGui::Begin("TFZ_SplashLayout", nullptr,
            ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoDocking |
            ImGuiWindowFlags_NoNav |
            ImGuiWindowFlags_NoInputs);

        // Top separator line inside the panel
        {
            const ImVec2 winPos = ImGui::GetWindowPos();
            const ImVec2 winSize = ImGui::GetWindowSize();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float y = winPos.y + 26.0f;
            const ImU32 lineCol = IM_COL32(255, 255, 255, (int)(40.0f * alpha));
            dl->AddLine(ImVec2(winPos.x + 18.0f, y), ImVec2(winPos.x + winSize.x - 18.0f, y), lineCol, 1.0f);
        }

        // Content padding
        ImGui::SetCursorPos(ImVec2(0, 0));
        ImGui::Dummy(ImVec2(1.0f, 44.0f));

        // Logo block (use splashTex if ready, otherwise placeholder text)
        const float logoH = 150.0f;
        if (s_currentImage < s_images.size() && s_images[s_currentImage].texture)
        {
            const SplashImageRecord& image = s_images[s_currentImage];
            const float aspect = (image.height > 0) ? ((float)image.width / (float)image.height) : 1.0f;
            const float logoW = (std::min)(panelW - 80.0f, logoH * aspect);
            ImGui::SetCursorPosX((panelW - logoW) * 0.5f);
                const ImVec2 artMin = ImGui::GetCursorScreenPos();
                const ImVec2 artMax(artMin.x + logoW, artMin.y + logoH);
                ImDrawList* draw = ImGui::GetWindowDrawList();
                const float transition = SplashTransitionProgress();
                if (s_transitionActive && s_transitionFromImage < s_images.size() &&
                    s_images[s_transitionFromImage].uploaded)
                {
                    const bool throughBlack = s_bootPreferences.transitionEffect == Splash::Preferences::FadeThroughBlack;
                    const float outgoingAlpha = alpha * (throughBlack ? 1.0f - (std::min)(transition * 2.0f, 1.0f) : 1.0f);
                    const float incomingAlpha = alpha * (throughBlack ? (std::max)(transition * 2.0f - 1.0f, 0.0f) : transition);
                    const auto drawArt = [&](const SplashImageRecord& art, float imageAlpha)
                    {
                        if (imageAlpha > 0.0f)
                            draw->AddImage(art.texture, artMin, artMax, ImVec2(0, 0), ImVec2(1, 1),
                                IM_COL32(255, 255, 255, static_cast<int>(imageAlpha * 255.0f)));
                    };
                    drawArt(s_images[s_transitionFromImage], outgoingAlpha);
                    if (throughBlack)
                    {
                        const float black = 1.0f - std::abs(transition * 2.0f - 1.0f);
                        draw->AddRectFilled(artMin, artMax,
                            IM_COL32(0, 0, 0, static_cast<int>(black * alpha * 255.0f)));
                    }
                    drawArt(image, incomingAlpha);
                }
                else
                    draw->AddImage(image.texture, artMin, artMax, ImVec2(0, 0), ImVec2(1, 1),
                        IM_COL32(255, 255, 255, static_cast<int>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f)));
                ImGui::Dummy(ImVec2(logoW, logoH));
        }
        else
        {
            ImGui::SetCursorPosX((panelW - 200.0f) * 0.5f);
            ImGui::TextUnformatted("[ TFZ ENGINE LOGO ]");
            ImGui::Dummy(ImVec2(1.0f, logoH - ImGui::GetTextLineHeightWithSpacing()));
        }

        ImGui::Dummy(ImVec2(1.0f, 10.0f));

        // Title/subtitle
        {
            const char* title = "Booting TheFletchZone Engine";
            ImVec2 t = ImGui::CalcTextSize(title);
            ImGui::SetCursorPosX((panelW - t.x) * 0.5f);
            ImGui::TextUnformatted(title);
        }

        ImGui::Dummy(ImVec2(1.0f, 14.0f));

        // Boot lines (center-left like mock)
        const float linesW = panelW - 80.0f;
        const float linesH = 120.0f;
        ImGui::SetCursorPosX((panelW - linesW) * 0.5f);
        ImGui::BeginChild("TFZ_SplashLines", ImVec2(linesW, linesH), false, ImGuiWindowFlags_NoScrollbar);
        if (s_bootPreferences.status && !lines.empty())
        {
            // Show only the last few lines to avoid overflowing the panel.
            const int maxLines = 5;
            const int lineCount = (int)lines.size();
            const int start = (lineCount > maxLines) ? (lineCount - maxLines) : 0;
            for (int i = start; i < lineCount; ++i)
                ImGui::TextUnformatted(lines[(size_t)i].text.c_str());
        }
        else if (s_bootPreferences.status && !b.status.empty())
        {
            ImGui::TextUnformatted(b.status.c_str());
        }
        ImGui::EndChild();

        ImGui::Dummy(ImVec2(1.0f, 10.0f));

        // Progress bar: centered, with percent on the right (like mock)
        // NOTE: ensure we draw only one bar (the centered one).
        if (s_bootPreferences.progress)
        {
            const float barH = 18.0f;
            const float barW = (std::min)(320.0f, panelW - 140.0f);
            const float pctW = 60.0f;
            const float totalW = barW + 10.0f + pctW;
            ImGui::SetCursorPosX((panelW - totalW) * 0.5f);

            const float p = s_displayedProgress;
            ImGui::ProgressBar(p, ImVec2(barW, barH), "");
            ImGui::SameLine(0.0f, 10.0f);
            ImGui::Text("%d%%", (int)std::round(p * 100.0f));
        }

        ImGui::End();
    }

    static void DrawFallbackSplash(ImGuiViewport* vp, float alpha)
    {
        if (!vp || !ImGui::GetCurrentContext())
            return;

        const ImVec2 min = vp->Pos;
        const ImVec2 max(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y);
        ImDrawList* draw = ImGui::GetForegroundDrawList(vp);
        if (!draw)
            return;

        const int a = static_cast<int>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f);
        draw->AddRectFilled(min, max, IM_COL32(0, 0, 0, a));

        const char* title = "THE FLETCH ZONE";
        const char* subtitle = "Game Engine";
        const ImVec2 center((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
        const ImVec2 titleSize = ImGui::CalcTextSize(title);
        const ImVec2 subtitleSize = ImGui::CalcTextSize(subtitle);
        const ImU32 white = IM_COL32(255, 255, 255, a);
        const ImU32 orange = IM_COL32(255, 160, 64, a);
        draw->AddText(ImVec2(center.x - titleSize.x * 0.5f, center.y - 48.0f), white, title);
        draw->AddText(ImVec2(center.x - subtitleSize.x * 0.5f, center.y - 20.0f), orange, subtitle);

        const BootProgress& b = Boot::GetProgress();
        const std::string message = !statusMessage.empty() ? statusMessage : b.status;
        if (s_bootPreferences.status && !message.empty())
        {
            const ImVec2 messageSize = ImGui::CalcTextSize(message.c_str());
            draw->AddText(ImVec2(center.x - messageSize.x * 0.5f, center.y + 36.0f), white, message.c_str());
        }

        if (!s_bootPreferences.progress)
            return;
        const float barW = (std::min)(360.0f, vp->Size.x - 80.0f);
        const ImVec2 barMin(center.x - barW * 0.5f, center.y + 72.0f);
        draw->AddRectFilled(barMin, ImVec2(barMin.x + barW, barMin.y + 8.0f), IM_COL32(55, 55, 55, a));
        draw->AddRectFilled(barMin, ImVec2(barMin.x + barW * s_displayedProgress, barMin.y + 8.0f), orange);
    }

    // --------------------------------------------------------------
    // 4. Cleanup
    // --------------------------------------------------------------
    void Shutdown()
    {
        Logger::Log(LogLevel::Info, "🧼 SplashScreen::Shutdown");

        const bool hasGpuResources = std::any_of(s_images.begin(), s_images.end(), [](const SplashImageRecord& image)
        {
            return image.texture != 0;
        });
        if (hasGpuResources)
            Graphics::GetInstance().FlushGPU();

        for (SplashImageRecord& image : s_images)
        {
            if (image.pixels)
                ImGuiUtils::FreeCPUImage(image.pixels);
            if (image.texture)
                ImGuiUtils::ReleaseTexture(image.texture);
        }
        s_images.clear();
        s_sequence = Splash::SplashSequence{};
        s_currentImage = 0;
        statusMessage.clear();

        s_state = SplashState::ImageLoadingPending;
        s_fadeAlpha = 1.0f;
        s_displayedProgress = 0.0f;
        s_flameAnimationTime = 0.0;
        s_completionGlowRemaining = 0.0f;
        s_completionGlowTriggered = false;
        splashRemaining = 0.0f;
        s_minShowTime = 0.0f;
        s_elapsedSinceShow = 0.0f;
        s_statusExplicit = false;
        s_showRequested = false;
        s_finishRequested = false;
        s_failureLogged = false;
        s_fallbackLogged = false;
        s_completionLogged = false;
        s_renderUnavailableLogged = false;
        s_lastUpdatedImGuiFrame = -1;
        s_lastUploadAttemptImGuiFrame = -1;
    }

	// --------------------------------------------------------------
	// 5. Public API
	// --------------------------------------------------------------
    void SetMinimumShowTime(float seconds)
    {
        s_minShowTime = (std::max)(0.0f, seconds);
    }

	// Show the splash screen. This is a no-op if already shown.
    void Show()
    {
        if (!s_bootPreferences.enabled)
        {
            s_showRequested = false;
            s_state = SplashState::Completed;
            return;
        }
        s_showRequested = true;
        s_finishRequested = false;

        // Reset splash state for a new showing.
        s_sequence.ResetPresentation();
        for (std::size_t slot = 0; slot < s_images.size(); ++slot)
        {
            const SplashImageRecord& image = s_images[slot];
            if (image.pixels && image.width > 0 && image.height > 0)
            {
                s_sequence.MarkAvailable(slot);
                if (image.uploaded)
                    s_sequence.MarkReady(slot);
            }
            else
                s_sequence.MarkUnavailable(slot);
        }
        s_sequence.SelectNextAvailable();
        SyncCurrentImage();
        s_transitionActive = false;
        s_activeTransitionDuration = 0.0f;
        if (s_sequence.AvailableCount() == 0)
            s_state = SplashState::ProceduralFallback;
        else
            s_state = s_images[s_currentImage].uploaded ? SplashState::ImageReady : SplashState::GPUUploadPending;
        s_fadeAlpha = 1.0f;
        s_displayedProgress = 0.0f;
        s_flameAnimationTime = 0.0;
        s_completionGlowRemaining = 0.0f;
        s_completionGlowTriggered = false;
        s_elapsedSinceShow = 0.0f;
        s_lastUpdatedImGuiFrame = -1;
        s_lastUploadAttemptImGuiFrame = -1;

        // Do not clear the user-provided status; just mark it as explicit if it's already set.
        if (!statusMessage.empty())
            s_statusExplicit = true;
    }

	// Request the splash screen to finish (fade out and hide). This is a no-op if not shown.
    void RequestFinish()
    {
        s_finishRequested = true;
    }

	// Legacy helper: show the splash screen for a fixed number of seconds, then request finish.
    void ShowForSeconds(float seconds)
    {
        // Legacy behavior: show and then request finish after a minimum on-screen time.
        // This keeps old call sites working but new boot flow should use Show/RequestFinish.
        SetMinimumShowTime(seconds);
        Show();
        s_finishRequested = true;
    }

	// Returns true if the splash screen should be drawn (i.e., not finished).
    bool IsVisible()
    {
        // Visible for all states except Done.
        return s_state != SplashState::Completed;
    }

	// Update the splash screen state machine. Should be called every frame with the delta time since last update.
    void Update(float dt)
    {
        // If nobody requested splash to show, treat as finished.
        if (!s_showRequested || s_state == SplashState::Completed)
        {
            s_state = SplashState::Completed;
            return;
        }

        if (!ImGui::GetCurrentContext())
        {
            s_state = SplashState::Completed;
            return;
        }

        // Graphics::BeginFrame and Engine::GameLoop both reach this function.
        // Advance presentation time only once for each rendered ImGui frame.
        const int frame = ImGui::GetFrameCount();
        if (frame == s_lastUpdatedImGuiFrame || !s_sequence.PrepareFrame(static_cast<std::uint64_t>(frame)))
            return;
        s_lastUpdatedImGuiFrame = frame;
        AdvanceDisplayedProgress(dt);
        const double elapsed = (std::max)(static_cast<double>(dt), 0.0);
        s_flameAnimationTime += elapsed;
        s_completionGlowRemaining = (std::max)(0.0f,
            s_completionGlowRemaining - static_cast<float>(elapsed));
        if (!s_completionGlowTriggered && Boot::GetProgress().overall >= 0.999f &&
            s_displayedProgress >= 0.98f)
        {
            s_completionGlowRemaining = 0.75f;
            s_completionGlowTriggered = true;
        }

        s_elapsedSinceShow += (std::max)(static_cast<double>(dt), 0.0);
        if (!s_sequence.IsFrozen())
            s_sequence.SelectByElapsedTime(
                s_bootPreferences.mode == Splash::Preferences::Sequential ? s_elapsedSinceShow : 0.0,
                (std::max)(0.001, static_cast<double>(s_minShowTime)));

        EnsureGPUTexture();
        UpdateDisplayedSplashSelection();
        if (s_state != SplashState::ProceduralFallback && s_state != SplashState::FadingOut &&
            s_state != SplashState::Completed && s_currentImage < s_images.size())
            s_state = s_images[s_currentImage].uploaded ? SplashState::ImageReady : SplashState::GPUUploadPending;

        switch (s_state)
        {
        case SplashState::ImageLoadingPending:
            if (!s_statusExplicit && statusMessage.empty())
                statusMessage = "Kindling the Black Flame...";
            s_state = s_sequence.AvailableCount() > 0 ? SplashState::GPUUploadPending : SplashState::ProceduralFallback;
            break;

        case SplashState::ImageDecoded:
            s_state = SplashState::GPUUploadPending;
            break;

        case SplashState::GPUUploadPending:
        {
            if (!s_statusExplicit && (statusMessage.empty() || statusMessage == "Kindling the Black Flame..."))
                statusMessage = "Binding render sigils...";

            // Only advance to fading if the texture actually uploaded.
            if ((s_currentImage < s_images.size() && s_images[s_currentImage].uploaded) ||
                s_state == SplashState::ProceduralFallback ||
                s_state == SplashState::PermanentlyUnavailable)
            {
                // Only finish (fade out) if the app requested it.
                if (s_finishRequested && s_elapsedSinceShow >= s_minShowTime)
                {
                    if (!s_statusExplicit)
                        statusMessage.clear();
                    s_displayedProgress = std::clamp(Boot::GetProgress().overall, 0.0f, 1.0f);
                    s_sequence.FreezeSelection();
                    s_state = SplashState::FadingOut;
                }
            }
            break;
        }

        case SplashState::FadingOut:
        {
            s_fadeAlpha -= dt / s_bootPreferences.fade;
            if (s_fadeAlpha <= 0.0f)
            {
                s_fadeAlpha = 0.0f;
                s_state = SplashState::Completed;
                if (!s_completionLogged)
                {
                    Logger::Log(LogLevel::Info, "✅ Splash completed.");
                    s_completionLogged = true;
                }
            }
            break;
        }

        case SplashState::ImageReady:
        case SplashState::ProceduralFallback:
        case SplashState::PermanentlyUnavailable:
            if (s_finishRequested && s_elapsedSinceShow >= s_minShowTime)
            {
                s_displayedProgress = std::clamp(Boot::GetProgress().overall, 0.0f, 1.0f);
                s_sequence.FreezeSelection();
                s_state = SplashState::FadingOut;
            }
            break;

        case SplashState::Completed:
            break;
        }
    }

	// Returns true if the splash screen has finished and should no longer be drawn.
    bool IsFinished()
    {
        return s_state == SplashState::Completed;
    }

	// Draw the splash screen. Should be called every frame if IsVisible() returns true.
    void DrawSplash()
    {
        ImGuiViewport* vp = ImGui::GetMainViewport();
        if (!vp)
            return;

        const float alpha = (s_state == SplashState::FadingOut) ? s_fadeAlpha : 1.0f;
        Render();
    }
}