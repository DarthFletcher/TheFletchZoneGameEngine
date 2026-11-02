#pragma once

#include "FontAtlas.h"
#include "TextPipeline.h"

#include <d3d12.h>
#include <wrl.h>

#include <cstddef>
#include <string>
#include <vector>

class TextRenderer
{
public:
    // Creates the font atlas, text pipeline, and per-back-buffer upload resources.
    bool Initialize(ID3D12Device* device, const std::string& fontPath, float pixelSize);
    // Releases text resources after the caller has synchronized the graphics queue.
    void Release();

    // Rebuilds CPU glyph quads for the supplied screen-space diagnostic string.
    bool SetText(const std::string& text);
    // Grows only the upload buffer for the completed frame slot when the text needs more vertices.
    bool Prepare(UINT frameIndex);
    // Records one screen-aligned text draw into the active scene render pass.
    void Draw(ID3D12GraphicsCommandList* commandList, UINT frameIndex, UINT viewportWidth, UINT viewportHeight) const;

    bool IsInitialized() const { return initialized_; }
    bool IsInitializedFor(ID3D12Device* device) const { return initialized_ && device_ == device; }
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
    };

    bool EnsureFrameCapacity(UINT frameIndex, size_t requiredVertices);
    static size_t NextCapacity(size_t requiredVertices);
    static D3D12_RESOURCE_DESC MakeBufferDescription(UINT64 size);

    ID3D12Device* device_ = nullptr;
    FontAtlas atlas_;
    TextPipeline pipeline_;
    FrameResources frames_[3]{};
    std::vector<TextVertex> vertices_;
    std::string text_;
    std::string lastError_;
    bool initialized_ = false;
};
