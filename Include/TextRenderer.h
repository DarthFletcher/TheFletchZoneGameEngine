#pragma once

#include "FontAtlas.h"
#include "TextPipeline.h"
#include "CameraData.h"

#include <d3d12.h>
#include <wrl.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class TextRenderer
{
public:
    enum class WorldTextViewport : uint8_t
    {
        Scene,
        Game,
    };

    struct WorldTextInstance
    {
        std::string text;
        DirectX::XMFLOAT4 color{ 1.0f, 1.0f, 1.0f, 1.0f };
        DirectX::XMFLOAT3 worldPosition{};
        float worldScale = 0.02f;
        uint32_t renderMode = 0;
        uint32_t sourceInstanceId = 0;
        bool sceneViewOnly = false;
    };

    // Creates the font atlas, text pipeline, and per-back-buffer upload resources.
    bool Initialize(ID3D12Device* device, const std::string& fontPath, float pixelSize);
    // Releases text resources after the caller has synchronized the graphics queue.
    void Release();

    // Rebuilds CPU glyph quads for the supplied screen-space diagnostic string.
    bool SetText(const std::string& text);
    // Builds a second CPU glyph batch for a camera-facing world-space label.
    bool SetWorldText(const std::string& text, const DirectX::XMFLOAT4& color);
    // Rebuilds one CPU world-label batch; UseGlobal stays dynamic and each vertex mode lets Raster, SDF, and inherited labels share one draw.
    bool SetWorldLabels(const std::vector<WorldTextInstance>& labels);
    // Marks cached persistent labels hidden before refreshing transforms from the current effective scene state.
    void BeginWorldLabelTransformUpdate();
    // Updates one cached label's world anchor without allocating or rebuilding CPU/GPU resources.
    void UpdateWorldLabelTransform(uint32_t sourceInstanceId, const DirectX::XMFLOAT3& worldPosition);
    // Grows this completed frame slot's screen and independent Scene/Game world-text buffers before render-pass recording.
    bool Prepare(UINT frameIndex);
    // Records one screen-aligned text draw into the active scene render pass.
    void Draw(ID3D12GraphicsCommandList* commandList, UINT frameIndex, UINT viewportWidth, UINT viewportHeight) const;
    // Records the world batch using viewport-specific vertex and constant buffers.
    void DrawWorld(ID3D12GraphicsCommandList* commandList, UINT frameIndex, const CameraData& camera,
        const DirectX::XMFLOAT3& worldPosition, float worldScale,
        WorldTextViewport viewport = WorldTextViewport::Scene) const;
    // Records persistent labels in one viewport-specific camera-facing draw; Scene-only diagnostics are omitted from Game View.
    void DrawWorldLabels(ID3D12GraphicsCommandList* commandList, UINT frameIndex, const CameraData& camera,
        WorldTextViewport viewport = WorldTextViewport::Scene) const;

    bool IsInitialized() const { return initialized_; }
    bool IsInitializedFor(ID3D12Device* device) const { return initialized_ && device_ == device; }
    // Selects raster coverage or SDF sampling for all subsequent text draws.
    void SetRenderMode(TextRenderMode mode) { pipeline_.SetRenderMode(mode); }
    TextRenderMode GetRenderMode() const { return pipeline_.GetRenderMode(); }
    const std::string& GetLastError() const { return lastError_; }
    const FontAtlas& GetFontAtlas() const { return atlas_; }
    const TextPipeline& GetPipeline() const { return pipeline_; }
    size_t GetVertexCount() const { return vertices_.size(); }

private:
    struct FrameResources
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> vertexBuffer;
        TextVertex* mappedVertices = nullptr;
        size_t vertexCapacity = 0;
        D3D12_VERTEX_BUFFER_VIEW vertexView{};

        Microsoft::WRL::ComPtr<ID3D12Resource> transformBuffer;
        TextTransformConstants* mappedTransform = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS transformGpuAddress = 0;

        Microsoft::WRL::ComPtr<ID3D12Resource> styleBuffer;
        TextStyleConstants* mappedStyle = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS styleGpuAddress = 0;

        // Scene and Game View each own separate mapped buffers/constants within this fence-protected frame slot.
        struct WorldViewportResources
        {
            Microsoft::WRL::ComPtr<ID3D12Resource> vertexBuffer;
            TextVertex* mappedVertices = nullptr;
            D3D12_VERTEX_BUFFER_VIEW vertexView{};
            Microsoft::WRL::ComPtr<ID3D12Resource> transformBuffer;
            TextTransformConstants* mappedTransform = nullptr;
            D3D12_GPU_VIRTUAL_ADDRESS transformGpuAddress = 0;
            Microsoft::WRL::ComPtr<ID3D12Resource> styleBuffer;
            TextStyleConstants* mappedStyle = nullptr;
            D3D12_GPU_VIRTUAL_ADDRESS styleGpuAddress = 0;
        } world[2];
    };

    struct WorldLabelBatch
    {
        size_t firstVertex = 0;
        size_t vertexCount = 0;
        DirectX::XMFLOAT3 worldPosition{};
        float worldScale = 0.02f;
        uint32_t sourceInstanceId = 0;
        bool visible = true;
        bool sceneViewOnly = false;
    };

    bool EnsureFrameCapacity(UINT frameIndex, size_t requiredVertices);
    // Releases per-frame upload resources while leaving the reusable atlas allocation intact.
    void ReleaseFrameResources();
    static size_t NextCapacity(size_t requiredVertices);
    static D3D12_RESOURCE_DESC MakeBufferDescription(UINT64 size);
    bool BuildGlyphGeometry(const std::string& text, const DirectX::XMFLOAT4& color, uint32_t renderMode,
        std::vector<TextVertex>& outVertices) const;

    ID3D12Device* device_ = nullptr;
    FontAtlas atlas_;
    TextPipeline pipeline_;
    FrameResources frames_[3]{};
    std::vector<TextVertex> vertices_;
    std::vector<TextVertex> worldVertices_;
    std::vector<WorldLabelBatch> worldLabelBatches_;
    std::string text_;
    std::string lastError_;
    bool initialized_ = false;
};
