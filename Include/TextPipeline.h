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
};

struct TextTransformConstants
{
    DirectX::XMFLOAT4X4 worldViewProjection{};
};

struct TextStyleConstants
{
    DirectX::XMFLOAT4 color{ 1.0f, 1.0f, 1.0f, 1.0f };
    float opacity = 1.0f;
    float padding[3]{};
};

class TextPipeline
{
public:
    bool Initialize(ID3D12Device* device);
    void Release();

    bool IsInitialized() const { return initialized_; }
    bool IsInitializedFor(ID3D12Device* device) const { return initialized_ && device_ == device; }
    bool IsVertexShaderReady() const { return vertexShaderReady_; }
    bool IsPixelShaderReady() const { return pixelShaderReady_; }
    bool IsRootSignatureReady() const { return rootSignature_ != nullptr; }
    bool IsPipelineStateReady() const { return pipelineState_ != nullptr; }
    bool IsDepthEnabled() const { return false; }
    const std::string& GetLastError() const { return lastError_; }

    ID3D12RootSignature* GetRootSignature() const { return rootSignature_.Get(); }
    ID3D12PipelineState* GetPipelineState() const { return pipelineState_.Get(); }

private:
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipelineState_;
    bool initialized_ = false;
    bool vertexShaderReady_ = false;
    bool pixelShaderReady_ = false;
    ID3D12Device* device_ = nullptr;
    std::string lastError_;
};
