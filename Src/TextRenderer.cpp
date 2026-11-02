#include "TextRenderer.h"

#include "Logger.h"

#include <DirectXMath.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace
{
    constexpr UINT kFrameCount = 3;
    constexpr size_t kInitialVertexCapacity = 256;

    static D3D12_HEAP_PROPERTIES MakeUploadHeapProperties()
    {
        D3D12_HEAP_PROPERTIES properties{};
        properties.Type = D3D12_HEAP_TYPE_UPLOAD;
        properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        properties.CreationNodeMask = 1;
        properties.VisibleNodeMask = 1;
        return properties;
    }
}

D3D12_RESOURCE_DESC TextRenderer::MakeBufferDescription(UINT64 size)
{
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = size;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return description;
}

size_t TextRenderer::NextCapacity(size_t requiredVertices)
{
    size_t capacity = kInitialVertexCapacity;
    while (capacity < requiredVertices)
        capacity *= 2;
    return capacity;
}

bool TextRenderer::Initialize(ID3D12Device* device, const std::string& fontPath, float pixelSize)
{
    Release();
    lastError_.clear();
    if (!device)
    {
        lastError_ = "Text renderer device is unavailable.";
        return false;
    }

    if (!atlas_.Generate(fontPath, pixelSize) || !atlas_.ValidateAscii(lastError_) || !atlas_.UploadGpu())
    {
        if (lastError_.empty())
            lastError_ = "Font atlas initialization failed.";
        Release();
        return false;
    }

    if (!pipeline_.Initialize(device))
    {
        lastError_ = pipeline_.GetLastError();
        Release();
        return false;
    }

    device_ = device;
    initialized_ = true;
    for (UINT frameIndex = 0; frameIndex < kFrameCount; ++frameIndex)
    {
        if (!EnsureFrameCapacity(frameIndex, kInitialVertexCapacity))
        {
            Release();
            if (lastError_.empty())
                lastError_ = "Text vertex-buffer initialization failed.";
            return false;
        }
    }

    SetText("THE FLETCH ZONE");
    return true;
}

void TextRenderer::Release()
{
    for (FrameResources& frame : frames_)
    {
        if (frame.vertexBuffer)
            frame.vertexBuffer->Unmap(0, nullptr);
        if (frame.transformBuffer)
            frame.transformBuffer->Unmap(0, nullptr);
        if (frame.styleBuffer)
            frame.styleBuffer->Unmap(0, nullptr);
        frame = {};
    }

    vertices_.clear();
    text_.clear();
    atlas_.ReleaseGpu();
    pipeline_.Release();
    device_ = nullptr;
    initialized_ = false;
}

bool TextRenderer::SetText(const std::string& text)
{
    if (!initialized_)
        return false;

    vertices_.clear();
    text_ = text;
    if (text.empty())
        return true;

    const FontAtlasMetrics& metrics = atlas_.GetMetrics();
    const FontGlyph* spaceGlyph = atlas_.FindGlyph(' ');
    const float spaceAdvance = spaceGlyph ? spaceGlyph->advanceX : metrics.pixelSize * 0.5f;
    float cursorX = 0.0f;
    float baselineY = metrics.ascent;
    const XMFLOAT4 color{ 1.0f, 0.92f, 0.35f, 1.0f };

    for (unsigned char character : text)
    {
        if (character == '\r')
            continue;
        if (character == '\n')
        {
            cursorX = 0.0f;
            baselineY += metrics.lineSpacing;
            continue;
        }
        if (character == '\t')
        {
            cursorX += spaceAdvance * 4.0f;
            continue;
        }

        const FontGlyph* glyph = atlas_.FindGlyph(character);
        if (!glyph)
            continue;

        if (glyph->width > 0 && glyph->height > 0)
        {
            const float left = cursorX + glyph->bearingX;
            const float top = baselineY - glyph->bearingY;
            const float right = left + static_cast<float>(glyph->width);
            const float bottom = top + static_cast<float>(glyph->height);

            const TextVertex topLeft{ { left, top, 0.0f }, { glyph->uv.x, glyph->uv.y }, color };
            const TextVertex topRight{ { right, top, 0.0f }, { glyph->uv.z, glyph->uv.y }, color };
            const TextVertex bottomLeft{ { left, bottom, 0.0f }, { glyph->uv.x, glyph->uv.w }, color };
            const TextVertex bottomRight{ { right, bottom, 0.0f }, { glyph->uv.z, glyph->uv.w }, color };
            vertices_.insert(vertices_.end(), { topLeft, topRight, bottomLeft, bottomLeft, topRight, bottomRight });
        }

        cursorX += glyph->advanceX;
    }

    return true;
}

bool TextRenderer::EnsureFrameCapacity(UINT frameIndex, size_t requiredVertices)
{
    if (!device_ || frameIndex >= kFrameCount)
        return false;

    FrameResources& frame = frames_[frameIndex];
    if (frame.vertexBuffer && frame.vertexCapacity >= requiredVertices && frame.transformBuffer && frame.styleBuffer)
        return true;

    const size_t capacity = NextCapacity(requiredVertices);
    const D3D12_HEAP_PROPERTIES uploadHeap = MakeUploadHeapProperties();
    const D3D12_RESOURCE_DESC vertexDescription = MakeBufferDescription(static_cast<UINT64>(capacity * sizeof(TextVertex)));
    const D3D12_RESOURCE_DESC constantDescription = MakeBufferDescription(256);
    ComPtr<ID3D12Resource> vertexBuffer;
    ComPtr<ID3D12Resource> transformBuffer;
    ComPtr<ID3D12Resource> styleBuffer;

    HRESULT hr = device_->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &vertexDescription,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vertexBuffer));
    if (FAILED(hr))
    {
        lastError_ = std::format("Text vertex buffer creation failed HR=0x{:08X}", static_cast<UINT>(hr));
        return false;
    }
    hr = device_->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &constantDescription,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&transformBuffer));
    if (FAILED(hr))
    {
        lastError_ = std::format("Text transform buffer creation failed HR=0x{:08X}", static_cast<UINT>(hr));
        return false;
    }
    hr = device_->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &constantDescription,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&styleBuffer));
    if (FAILED(hr))
    {
        lastError_ = std::format("Text style buffer creation failed HR=0x{:08X}", static_cast<UINT>(hr));
        return false;
    }

    TextVertex* mappedVertices = nullptr;
    TextTransformConstants* mappedTransform = nullptr;
    TextStyleConstants* mappedStyle = nullptr;
    const D3D12_RANGE readRange{ 0, 0 };
    if (FAILED(vertexBuffer->Map(0, &readRange, reinterpret_cast<void**>(&mappedVertices))) ||
        FAILED(transformBuffer->Map(0, &readRange, reinterpret_cast<void**>(&mappedTransform))) ||
        FAILED(styleBuffer->Map(0, &readRange, reinterpret_cast<void**>(&mappedStyle))))
    {
        lastError_ = "Text upload buffer mapping failed.";
        return false;
    }

    if (frame.vertexBuffer)
        frame.vertexBuffer->Unmap(0, nullptr);
    if (frame.transformBuffer)
        frame.transformBuffer->Unmap(0, nullptr);
    if (frame.styleBuffer)
        frame.styleBuffer->Unmap(0, nullptr);

    frame.vertexBuffer = std::move(vertexBuffer);
    frame.mappedVertices = mappedVertices;
    frame.vertexCapacity = capacity;
    frame.vertexView.BufferLocation = frame.vertexBuffer->GetGPUVirtualAddress();
    frame.vertexView.SizeInBytes = static_cast<UINT>(capacity * sizeof(TextVertex));
    frame.vertexView.StrideInBytes = sizeof(TextVertex);
    frame.transformBuffer = std::move(transformBuffer);
    frame.mappedTransform = mappedTransform;
    frame.transformGpuAddress = frame.transformBuffer->GetGPUVirtualAddress();
    frame.styleBuffer = std::move(styleBuffer);
    frame.mappedStyle = mappedStyle;
    frame.styleGpuAddress = frame.styleBuffer->GetGPUVirtualAddress();
    return true;
}

bool TextRenderer::Prepare(UINT frameIndex)
{
    if (!initialized_ || frameIndex >= kFrameCount)
        return false;
    return EnsureFrameCapacity(frameIndex, vertices_.size());
}

void TextRenderer::Draw(ID3D12GraphicsCommandList* commandList, UINT frameIndex, UINT viewportWidth, UINT viewportHeight) const
{
    if (!initialized_ || !commandList || frameIndex >= kFrameCount || vertices_.empty() || viewportWidth == 0 || viewportHeight == 0)
        return;

    const FrameResources& frame = frames_[frameIndex];
    if (!frame.mappedVertices || !frame.mappedTransform || !frame.mappedStyle || vertices_.size() > frame.vertexCapacity)
        return;

    std::memcpy(frame.mappedVertices, vertices_.data(), vertices_.size() * sizeof(TextVertex));
    const XMMATRIX projection = XMMatrixOrthographicOffCenterLH(0.0f, static_cast<float>(viewportWidth),
        static_cast<float>(viewportHeight), 0.0f, 0.0f, 1.0f);
    XMStoreFloat4x4(&frame.mappedTransform->worldViewProjection, XMMatrixTranspose(projection));
    *frame.mappedStyle = {};
    frame.mappedStyle->color = { 1.0f, 1.0f, 1.0f, 1.0f };
    frame.mappedStyle->opacity = 1.0f;

    commandList->SetGraphicsRootSignature(pipeline_.GetRootSignature());
    commandList->SetPipelineState(pipeline_.GetPipelineState());
    commandList->SetGraphicsRootConstantBufferView(0, frame.transformGpuAddress);
    commandList->SetGraphicsRootConstantBufferView(1, frame.styleGpuAddress);
    commandList->SetGraphicsRootDescriptorTable(2, atlas_.GetDescriptor().gpu);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->IASetVertexBuffers(0, 1, &frame.vertexView);
    commandList->DrawInstanced(static_cast<UINT>(vertices_.size()), 1, 0, 0);
}
