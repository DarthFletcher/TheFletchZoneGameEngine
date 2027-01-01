#pragma once

#include "DX12Common.h"

#include <DirectXMath.h>
#include <cstdint>
#include <string>

struct TextVertex
{
    DirectX::XMFLOAT3 position{};
    DirectX::XMFLOAT2 uv{};
    DirectX::XMFLOAT4 color{ 1.0f, 1.0f, 1.0f, 1.0f };
    uint32_t renderMode = 0;
};

struct TextTransformConstants
{
    DirectX::XMFLOAT4X4 worldViewProjection{};
};

struct TextStyleConstants
{
    DirectX::XMFLOAT4 color{ 1.0f, 1.0f, 1.0f, 1.0f };
    float opacity = 1.0f;
    float renderMode = 0.0f;
    float sdfDistanceRange = 8.0f;
    float padding[2]{};
};

enum class TextRenderMode : uint32_t
{
    Raster = 0,
    Sdf = 1,
};

class TextPipeline
{
public:
    // Compiles text shaders and creates the dedicated root signature and PSO.
    bool Initialize(ID3D12Device* device);
    // Releases text pipeline objects and resets status flags.
    void Release();

    // Reports whether all text pipeline objects were created.
    bool IsInitialized() const { return initialized_; }
    // Reports whether the pipeline belongs to the supplied DX12 device.
    bool IsInitializedFor(ID3D12Device* device) const { return initialized_ && device_ == device; }
    // Reports successful vertex-shader compilation.
    bool IsVertexShaderReady() const { return vertexShaderReady_; }
    // Reports successful pixel-shader compilation.
    bool IsPixelShaderReady() const { return pixelShaderReady_; }
    // Reports successful root-signature creation.
    bool IsRootSignatureReady() const { return rootSignature_ != nullptr; }
    // Reports successful pipeline-state creation.
    bool IsPipelineStateReady() const { return pipelineState_ != nullptr; }
    // Reports the initial pipeline's depth-test configuration.
    bool IsDepthEnabled() const { return false; }
    // Selects raster coverage or SDF sampling for subsequent text draws.
    void SetRenderMode(TextRenderMode mode) { renderMode_ = mode; }
    TextRenderMode GetRenderMode() const { return renderMode_; }
    // Returns the latest initialization error, if any.
    const std::string& GetLastError() const { return lastError_; }

    // Returns the root signature used by future text draw calls.
    ID3D12RootSignature* GetRootSignature() const { return rootSignature_.Get(); }
    // Returns the alpha-blended text pipeline state.
    ID3D12PipelineState* GetPipelineState() const { return pipelineState_.Get(); }
    // Returns the alpha-blended world-text pipeline with depth testing enabled and depth writes disabled.
    ID3D12PipelineState* GetWorldPipelineState() const { return worldPipelineState_.Get(); }

private:
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipelineState_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> worldPipelineState_;
    bool initialized_ = false;
    bool vertexShaderReady_ = false;
    bool pixelShaderReady_ = false;
    ID3D12Device* device_ = nullptr;
    std::string lastError_;
    TextRenderMode renderMode_ = TextRenderMode::Sdf;
};
