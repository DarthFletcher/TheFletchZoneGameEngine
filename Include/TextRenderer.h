#pragma once

#include "FontAtlas.h"
#include "TextPipeline.h"
#include "CameraData.h"

#include <d3d12.h>
#include <wrl.h>

#include <cstddef>
#include <string>
#include <vector>

class TextRenderer
{
public:
    struct WorldTextInstance
    {
        std::string text;
        DirectX::XMFLOAT4 color{ 1.0f, 1.0f, 1.0f, 1.0f };
        DirectX::XMFLOAT3 worldPosition{};
        float worldScale = 0.02f;
        uint32_t renderMode = 0;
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
    // Grows only the upload buffer for the completed frame slot when the text needs more vertices.
    bool Prepare(UINT frameIndex);
    // Records one screen-aligned text draw into the active scene render pass.
    void Draw(ID3D12GraphicsCommandList* commandList, UINT frameIndex, UINT viewportWidth, UINT viewportHeight) const;
    // Records the world batch using the supplied Scene View camera and fixed world anchor.
    void DrawWorld(ID3D12GraphicsCommandList* commandList, UINT frameIndex, const CameraData& camera,
        const DirectX::XMFLOAT3& worldPosition, float worldScale) const;
    // Records all persistent labels as one camera-facing world-space draw.
    void DrawWorldLabels(ID3D12GraphicsCommandList* commandList, UINT frameIndex, const CameraData& camera) const;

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

        Microsoft::WRL::ComPtr<ID3D12Resource> worldVertexBuffer;
        TextVertex* mappedWorldVertices = nullptr;
        D3D12_VERTEX_BUFFER_VIEW worldVertexView{};
        Microsoft::WRL::ComPtr<ID3D12Resource> worldTransformBuffer;
        TextTransformConstants* mappedWorldTransform = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS worldTransformGpuAddress = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> worldStyleBuffer;
        TextStyleConstants* mappedWorldStyle = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS worldStyleGpuAddress = 0;
    };

    struct WorldLabelBatch
    {
        size_t firstVertex = 0;
        size_t vertexCount = 0;
        DirectX::XMFLOAT3 worldPosition{};
        float worldScale = 0.02f;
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
