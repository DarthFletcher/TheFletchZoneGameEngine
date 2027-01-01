#include "TextPipeline.h"

#include "ShaderUtils.h"
#include "Logger.h"

#include <d3d12.h>
#include <d3dcompiler.h>
#include <format>

using Microsoft::WRL::ComPtr;

// Compiles the text shaders and creates the text root signature and graphics
// pipeline state for the supplied DX12 device.
//
// The root signature binds transform constants at b0, style constants at b1,
// and the atlas SRV at t0 with a static clamp sampler. The PSO enables alpha
// blending, disables culling and depth writes, and retains the created DX12
// objects until Release or reinitialization. Returns false and records a
// diagnostic message when shader, serialization, or pipeline creation fails.
bool TextPipeline::Initialize(ID3D12Device* device)
{
    Release();
    if (!device)
    {
        lastError_ = "DX12 device is unavailable.";
        return false;
    }

    ComPtr<ID3DBlob> vertexShader;
    ComPtr<ID3DBlob> pixelShader;
    try
    {
        vertexShader = CompileShaderFromRelativeFile(L"shaders\\text_vs.hlsl", "main", "vs_5_1");
        vertexShaderReady_ = vertexShader != nullptr;
        pixelShader = CompileShaderFromRelativeFile(L"shaders\\text_ps.hlsl", "main", "ps_5_1");
        pixelShaderReady_ = pixelShader != nullptr;
    }
    catch (const std::exception& exception)
    {
        lastError_ = exception.what();
        Logger::Log(LogLevel::Error, lastError_, "TextPipeline");
        return false;
    }

    CD3DX12_DESCRIPTOR_RANGE atlasRange;
    atlasRange.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);

    CD3DX12_ROOT_PARAMETER parameters[3];
    parameters[0].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_VERTEX);
    parameters[1].InitAsConstantBufferView(1, 0, D3D12_SHADER_VISIBILITY_PIXEL);
    parameters[2].InitAsDescriptorTable(1, &atlasRange, D3D12_SHADER_VISIBILITY_PIXEL);

    CD3DX12_STATIC_SAMPLER_DESC sampler(
        0,
        D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        0.0f,
        16,
        D3D12_COMPARISON_FUNC_ALWAYS,
        D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK,
        0.0f,
        D3D12_FLOAT32_MAX,
        D3D12_SHADER_VISIBILITY_PIXEL);

    CD3DX12_ROOT_SIGNATURE_DESC rootDescription;
    rootDescription.Init(
        _countof(parameters),
        parameters,
        1,
        &sampler,
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
        D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
        D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
        D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS);

    ComPtr<ID3DBlob> signatureBlob;
    ComPtr<ID3DBlob> errorBlob;
    HRESULT hr = D3D12SerializeRootSignature(&rootDescription, D3D_ROOT_SIGNATURE_VERSION_1, &signatureBlob, &errorBlob);
    if (FAILED(hr) || !signatureBlob)
    {
        lastError_ = "Text root signature serialization failed.";
        if (errorBlob)
            lastError_ += std::format(" {}", static_cast<const char*>(errorBlob->GetBufferPointer()));
        Logger::Log(LogLevel::Error, lastError_, "TextPipeline");
        return false;
    }

    hr = device->CreateRootSignature(0, signatureBlob->GetBufferPointer(), signatureBlob->GetBufferSize(), IID_PPV_ARGS(&rootSignature_));
    if (FAILED(hr) || !rootSignature_)
    {
        lastError_ = std::format("Text root signature creation failed HR=0x{:08X}", static_cast<UINT>(hr));
        Logger::Log(LogLevel::Error, lastError_, "TextPipeline");
        return false;
    }

    const D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, static_cast<UINT>(offsetof(TextVertex, position)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, static_cast<UINT>(offsetof(TextVertex, uv)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, static_cast<UINT>(offsetof(TextVertex, color)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32_UINT, 0, static_cast<UINT>(offsetof(TextVertex, renderMode)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    D3D12_BLEND_DESC blend{};
    blend.RenderTarget[0].BlendEnable = TRUE;
    blend.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
    blend.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    blend.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    D3D12_RASTERIZER_DESC rasterizer = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    rasterizer.CullMode = D3D12_CULL_MODE_NONE;

    D3D12_DEPTH_STENCIL_DESC depth{};
    depth.DepthEnable = FALSE;
    depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    depth.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    depth.StencilEnable = FALSE;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipelineDescription{};
    pipelineDescription.pRootSignature = rootSignature_.Get();
    pipelineDescription.VS = { vertexShader->GetBufferPointer(), vertexShader->GetBufferSize() };
    pipelineDescription.PS = { pixelShader->GetBufferPointer(), pixelShader->GetBufferSize() };
    pipelineDescription.BlendState = blend;
    pipelineDescription.SampleMask = UINT_MAX;
    pipelineDescription.RasterizerState = rasterizer;
    pipelineDescription.DepthStencilState = depth;
    pipelineDescription.InputLayout = { inputLayout, _countof(inputLayout) };
    pipelineDescription.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipelineDescription.NumRenderTargets = 1;
    pipelineDescription.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pipelineDescription.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pipelineDescription.SampleDesc.Count = 1;

    hr = device->CreateGraphicsPipelineState(&pipelineDescription, IID_PPV_ARGS(&pipelineState_));
    if (FAILED(hr) || !pipelineState_)
    {
        lastError_ = std::format("Text pipeline state creation failed HR=0x{:08X}", static_cast<UINT>(hr));
        Logger::Log(LogLevel::Error, lastError_, "TextPipeline");
        return false;
    }

    // World-space labels use the same shader/root-signature contract but participate in
    // depth testing so nearby scene geometry can occlude them without writing depth.
    depth.DepthEnable = TRUE;
    depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    depth.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    pipelineDescription.DepthStencilState = depth;
    hr = device->CreateGraphicsPipelineState(&pipelineDescription, IID_PPV_ARGS(&worldPipelineState_));
    if (FAILED(hr) || !worldPipelineState_)
    {
        lastError_ = std::format("World text pipeline state creation failed HR=0x{:08X}", static_cast<UINT>(hr));
        Logger::Log(LogLevel::Error, lastError_, "TextPipeline");
        return false;
    }

    initialized_ = true;
    device_ = device;
    Logger::Log(LogLevel::Info, "Text pipeline initialized: alpha blend, no culling, depth disabled.", "TextPipeline");
    return true;
}

// Releases the root signature and pipeline state and clears device/readiness
// state. This class does not own the font atlas, descriptor heap, or command
// queue, so those resources are unaffected.
void TextPipeline::Release()
{
    pipelineState_.Reset();
    worldPipelineState_.Reset();
    rootSignature_.Reset();
    initialized_ = false;
    vertexShaderReady_ = false;
    pixelShaderReady_ = false;
    device_ = nullptr;
    lastError_.clear();
}
