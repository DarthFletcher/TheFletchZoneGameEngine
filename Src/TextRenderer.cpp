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
    if (IsInitializedFor(device))
        return true;

    if (initialized_)
        Release();
    else
    {
        ReleaseFrameResources();
        pipeline_.Release();
    }
    lastError_.clear();
    if (!device)
    {
        lastError_ = "Device acquisition stage failed: text renderer device is unavailable.";
        return false;
    }

    auto failInitialization = [this](const std::string& error)
    {
        lastError_ = error;
        ReleaseFrameResources();
        pipeline_.Release();
        device_ = nullptr;
        initialized_ = false;
        return false;
    };

    if (atlas_.GetGlyphCount() == 0 && !atlas_.Generate(fontPath, pixelSize))
    {
        return failInitialization("Font atlas generation stage failed; see FontAtlas diagnostics.");
    }
    if (!atlas_.ValidateAscii(lastError_))
    {
        if (lastError_.empty())
            lastError_ = "Font atlas validation failed.";
        return failInitialization(std::format("Font atlas validation stage failed: {}", lastError_));
    }
    if (!atlas_.UploadGpu())
    {
        return failInitialization("Font atlas GPU upload stage failed; see FontAtlas diagnostics.");
    }

    if (!pipeline_.Initialize(device))
    {
        return failInitialization(std::format("Text pipeline initialization stage failed: {}", pipeline_.GetLastError()));
    }

    device_ = device;
    initialized_ = true;
    for (UINT frameIndex = 0; frameIndex < kFrameCount; ++frameIndex)
    {
        if (!EnsureFrameCapacity(frameIndex, kInitialVertexCapacity))
        {
            const std::string error = lastError_.empty() ? "Text frame upload-resource initialization failed." : lastError_;
            return failInitialization(std::format("Text frame upload-resource stage failed: {}", error));
        }
    }

    SetText("THE FLETCH ZONE");
    return true;
}

void TextRenderer::Release()
{
    ReleaseFrameResources();
    atlas_.ReleaseGpu();
    pipeline_.Release();
    device_ = nullptr;
    initialized_ = false;
}

// Releases mapped frame upload buffers without dropping the atlas descriptor, allowing safe initialization retries.
void TextRenderer::ReleaseFrameResources()
{
    for (FrameResources& frame : frames_)
    {
        if (frame.vertexBuffer)
            frame.vertexBuffer->Unmap(0, nullptr);
        if (frame.transformBuffer)
            frame.transformBuffer->Unmap(0, nullptr);
        if (frame.styleBuffer)
            frame.styleBuffer->Unmap(0, nullptr);
        for (FrameResources::WorldViewportResources& world : frame.world)
        {
            if (world.vertexBuffer)
                world.vertexBuffer->Unmap(0, nullptr);
            if (world.transformBuffer)
                world.transformBuffer->Unmap(0, nullptr);
            if (world.styleBuffer)
                world.styleBuffer->Unmap(0, nullptr);
        }
        frame = {};
    }

    vertices_.clear();
    worldVertices_.clear();
    worldLabelBatches_.clear();
    text_.clear();
}

bool TextRenderer::BuildGlyphGeometry(const std::string& text, const XMFLOAT4& color, uint32_t renderMode,
    std::vector<TextVertex>& outVertices) const
{
    outVertices.clear();
    if (text.empty())
        return true;

    const FontAtlasMetrics& metrics = atlas_.GetMetrics();
    const FontGlyph* spaceGlyph = atlas_.FindGlyph(' ');
    const float spaceAdvance = spaceGlyph ? spaceGlyph->advanceX : metrics.pixelSize * 0.5f;
    float cursorX = 0.0f;
    float baselineY = metrics.ascent;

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

            const TextVertex topLeft{ { left, top, 0.0f }, { glyph->uv.x, glyph->uv.y }, color, renderMode };
            const TextVertex topRight{ { right, top, 0.0f }, { glyph->uv.z, glyph->uv.y }, color, renderMode };
            const TextVertex bottomLeft{ { left, bottom, 0.0f }, { glyph->uv.x, glyph->uv.w }, color, renderMode };
            const TextVertex bottomRight{ { right, bottom, 0.0f }, { glyph->uv.z, glyph->uv.w }, color, renderMode };
            outVertices.insert(outVertices.end(), { topLeft, topRight, bottomLeft, bottomLeft, topRight, bottomRight });
        }

        cursorX += glyph->advanceX;
    }

    return true;
}

bool TextRenderer::SetText(const std::string& text)
{
    if (!initialized_)
        return false;
    text_ = text;
    return BuildGlyphGeometry(text, { 1.0f, 0.92f, 0.35f, 1.0f }, 0, vertices_);
}

bool TextRenderer::SetWorldText(const std::string& text, const XMFLOAT4& color)
{
    if (!initialized_)
        return false;
    return BuildGlyphGeometry(text, color, 0, worldVertices_);
}

// Rebuilds one shared CPU vertex batch; each label carries its own mode while UseGlobal remains dynamic.
bool TextRenderer::SetWorldLabels(const std::vector<WorldTextInstance>& labels)
{
    worldVertices_.clear();
    worldLabelBatches_.clear();
    for (const WorldTextInstance& label : labels)
    {
        if (label.text.empty() || label.worldScale <= 0.0f)
            continue;

        std::vector<TextVertex> geometry;
        if (!BuildGlyphGeometry(label.text, label.color, label.renderMode, geometry))
            return false;

        WorldLabelBatch batch{};
        batch.firstVertex = worldVertices_.size();
        batch.vertexCount = geometry.size();
        batch.worldPosition = label.worldPosition;
        batch.worldScale = label.worldScale;
        batch.sourceInstanceId = label.sourceInstanceId;
        batch.sceneViewOnly = label.sceneViewOnly;
        worldVertices_.insert(worldVertices_.end(), geometry.begin(), geometry.end());
        worldLabelBatches_.push_back(batch);
    }
    return true;
}

// Hides persistent cached labels until their current scene transforms and hierarchy visibility are refreshed.
void TextRenderer::BeginWorldLabelTransformUpdate()
{
    for (WorldLabelBatch& batch : worldLabelBatches_)
    {
        if (batch.sourceInstanceId != 0)
            batch.visible = false;
    }
}

// Updates a cached persistent label anchor without rebuilding geometry or touching GPU resource ownership.
void TextRenderer::UpdateWorldLabelTransform(uint32_t sourceInstanceId, const XMFLOAT3& worldPosition)
{
    for (WorldLabelBatch& batch : worldLabelBatches_)
    {
        if (batch.sourceInstanceId == sourceInstanceId)
        {
            batch.worldPosition = worldPosition;
            batch.visible = true;
        }
    }
}

bool TextRenderer::EnsureFrameCapacity(UINT frameIndex, size_t requiredVertices)
{
    if (!device_ || frameIndex >= kFrameCount)
        return false;

    FrameResources& frame = frames_[frameIndex];
    const bool worldResourcesReady = frame.world[0].vertexBuffer && frame.world[0].transformBuffer && frame.world[0].styleBuffer &&
        frame.world[1].vertexBuffer && frame.world[1].transformBuffer && frame.world[1].styleBuffer;
    if (frame.vertexBuffer && frame.vertexCapacity >= requiredVertices && frame.transformBuffer && frame.styleBuffer && worldResourcesReady)
        return true;

    const size_t capacity = NextCapacity((std::max)(requiredVertices, frame.vertexCapacity));
    const D3D12_HEAP_PROPERTIES uploadHeap = MakeUploadHeapProperties();
    const D3D12_RESOURCE_DESC vertexDescription = MakeBufferDescription(static_cast<UINT64>(capacity * sizeof(TextVertex)));
    const D3D12_RESOURCE_DESC constantDescription = MakeBufferDescription(256);
    ComPtr<ID3D12Resource> vertexBuffer;
    ComPtr<ID3D12Resource> transformBuffer;
    ComPtr<ID3D12Resource> styleBuffer;
    FrameResources::WorldViewportResources worldResources[2]{};

    auto createBuffer = [&](const D3D12_RESOURCE_DESC& description, ComPtr<ID3D12Resource>& resource, const char* error) -> bool
    {
        const HRESULT hr = device_->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &description,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&resource));
        if (FAILED(hr))
        {
            lastError_ = std::format("{} creation failed HR=0x{:08X}", error, static_cast<UINT>(hr));
            return false;
        }
        return true;
    };

    if (!createBuffer(vertexDescription, vertexBuffer, "Text vertex buffer") ||
        !createBuffer(constantDescription, transformBuffer, "Text transform buffer") ||
        !createBuffer(constantDescription, styleBuffer, "Text style buffer"))
        return false;

    for (UINT viewportIndex = 0; viewportIndex < 2; ++viewportIndex)
    {
        const char* viewportName = viewportIndex == 0 ? "Scene View" : "Game View";
        if (!createBuffer(vertexDescription, worldResources[viewportIndex].vertexBuffer, "World text vertex buffer") ||
            !createBuffer(constantDescription, worldResources[viewportIndex].transformBuffer, "World text transform buffer") ||
            !createBuffer(constantDescription, worldResources[viewportIndex].styleBuffer, "World text style buffer"))
        {
            lastError_ = std::format("{} {}", viewportName, lastError_);
            return false;
        }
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

    for (UINT viewportIndex = 0; viewportIndex < 2; ++viewportIndex)
    {
        FrameResources::WorldViewportResources& world = worldResources[viewportIndex];
        if (FAILED(world.vertexBuffer->Map(0, &readRange, reinterpret_cast<void**>(&world.mappedVertices))) ||
            FAILED(world.transformBuffer->Map(0, &readRange, reinterpret_cast<void**>(&world.mappedTransform))) ||
            FAILED(world.styleBuffer->Map(0, &readRange, reinterpret_cast<void**>(&world.mappedStyle))))
        {
            lastError_ = viewportIndex == 0 ? "Scene View world-text upload buffer mapping failed." : "Game View world-text upload buffer mapping failed.";
            return false;
        }
    }

    if (frame.vertexBuffer)
        frame.vertexBuffer->Unmap(0, nullptr);
    if (frame.transformBuffer)
        frame.transformBuffer->Unmap(0, nullptr);
    if (frame.styleBuffer)
        frame.styleBuffer->Unmap(0, nullptr);
    for (FrameResources::WorldViewportResources& world : frame.world)
    {
        if (world.vertexBuffer)
            world.vertexBuffer->Unmap(0, nullptr);
        if (world.transformBuffer)
            world.transformBuffer->Unmap(0, nullptr);
        if (world.styleBuffer)
            world.styleBuffer->Unmap(0, nullptr);
    }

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
    for (UINT viewportIndex = 0; viewportIndex < 2; ++viewportIndex)
    {
        FrameResources::WorldViewportResources& destination = frame.world[viewportIndex];
        FrameResources::WorldViewportResources& source = worldResources[viewportIndex];
        destination.vertexBuffer = std::move(source.vertexBuffer);
        destination.mappedVertices = source.mappedVertices;
        destination.vertexView.BufferLocation = destination.vertexBuffer->GetGPUVirtualAddress();
        destination.vertexView.SizeInBytes = static_cast<UINT>(capacity * sizeof(TextVertex));
        destination.vertexView.StrideInBytes = sizeof(TextVertex);
        destination.transformBuffer = std::move(source.transformBuffer);
        destination.mappedTransform = source.mappedTransform;
        destination.transformGpuAddress = destination.transformBuffer->GetGPUVirtualAddress();
        destination.styleBuffer = std::move(source.styleBuffer);
        destination.mappedStyle = source.mappedStyle;
        destination.styleGpuAddress = destination.styleBuffer->GetGPUVirtualAddress();
    }
    return true;
}

bool TextRenderer::Prepare(UINT frameIndex)
{
    if (!initialized_ || frameIndex >= kFrameCount)
        return false;
    return EnsureFrameCapacity(frameIndex, (std::max)(vertices_.size(), worldVertices_.size()));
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
    frame.mappedStyle->renderMode = static_cast<float>(pipeline_.GetRenderMode() == TextRenderMode::Sdf ? 1 : 0);
    frame.mappedStyle->sdfDistanceRange = kFontAtlasSdfDistanceRange;

    commandList->SetGraphicsRootSignature(pipeline_.GetRootSignature());
    commandList->SetPipelineState(pipeline_.GetPipelineState());
    commandList->SetGraphicsRootConstantBufferView(0, frame.transformGpuAddress);
    commandList->SetGraphicsRootConstantBufferView(1, frame.styleGpuAddress);
    commandList->SetGraphicsRootDescriptorTable(2, atlas_.GetDescriptor().gpu);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->IASetVertexBuffers(0, 1, &frame.vertexView);
    commandList->DrawInstanced(static_cast<UINT>(vertices_.size()), 1, 0, 0);
}

void TextRenderer::DrawWorld(ID3D12GraphicsCommandList* commandList, UINT frameIndex, const CameraData& camera,
    const XMFLOAT3& worldPosition, float worldScale, WorldTextViewport viewport) const
{
    if (!initialized_ || !commandList || frameIndex >= kFrameCount || worldVertices_.empty() || worldScale <= 0.0f)
        return;

    const FrameResources& frame = frames_[frameIndex];
    const FrameResources::WorldViewportResources& worldFrame = frame.world[static_cast<size_t>(viewport)];
    if (!worldFrame.mappedVertices || !worldFrame.mappedTransform || !worldFrame.mappedStyle ||
        worldVertices_.size() > frame.vertexCapacity || !pipeline_.GetWorldPipelineState())
        return;

    // SceneCamera uses XMMatrixLookAtLH and stores the untransposed DirectXMath view
    // matrix. Inverting it yields the camera's actual world right/up basis, so pitch,
    // yaw, orbiting, and custom camera-up vectors all affect the billboard consistently.
    const XMMATRIX view = XMLoadFloat4x4(&camera.view);
    const XMMATRIX inverseView = XMMatrixInverse(nullptr, view);
    const XMVECTOR cameraRight = XMVector3Normalize(XMVector3TransformNormal(XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f), inverseView));
    const XMVECTOR cameraUp = XMVector3Normalize(XMVector3TransformNormal(XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f), inverseView));
    const XMVECTOR anchor = XMLoadFloat3(&worldPosition);

    for (size_t i = 0; i < worldVertices_.size(); ++i)
    {
        const TextVertex& source = worldVertices_[i];
        const XMVECTOR world = anchor + cameraRight * (source.position.x * worldScale) -
            cameraUp * (source.position.y * worldScale);
        XMStoreFloat3(&worldFrame.mappedVertices[i].position, world);
        worldFrame.mappedVertices[i].uv = source.uv;
        worldFrame.mappedVertices[i].color = source.color;
        worldFrame.mappedVertices[i].renderMode = source.renderMode;
    }

    const XMMATRIX projection = XMLoadFloat4x4(&camera.proj);
    XMStoreFloat4x4(&worldFrame.mappedTransform->worldViewProjection, XMMatrixTranspose(view * projection));
    *worldFrame.mappedStyle = {};
    worldFrame.mappedStyle->color = { 1.0f, 1.0f, 1.0f, 1.0f };
    worldFrame.mappedStyle->opacity = 1.0f;
    worldFrame.mappedStyle->renderMode = static_cast<float>(pipeline_.GetRenderMode() == TextRenderMode::Sdf ? 1 : 0);
    worldFrame.mappedStyle->sdfDistanceRange = kFontAtlasSdfDistanceRange;

    commandList->SetGraphicsRootSignature(pipeline_.GetRootSignature());
    commandList->SetPipelineState(pipeline_.GetWorldPipelineState());
    commandList->SetGraphicsRootConstantBufferView(0, worldFrame.transformGpuAddress);
    commandList->SetGraphicsRootConstantBufferView(1, worldFrame.styleGpuAddress);
    commandList->SetGraphicsRootDescriptorTable(2, atlas_.GetDescriptor().gpu);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->IASetVertexBuffers(0, 1, &worldFrame.vertexView);
    commandList->DrawInstanced(static_cast<UINT>(worldVertices_.size()), 1, 0, 0);
}

// Transforms persistent labels into one frame-safe vertex stream; flat per-vertex modes let Raster, SDF, and global-inherited labels share the same draw.
void TextRenderer::DrawWorldLabels(ID3D12GraphicsCommandList* commandList, UINT frameIndex, const CameraData& camera,
    WorldTextViewport viewport) const
{
    if (!initialized_ || !commandList || frameIndex >= kFrameCount || worldLabelBatches_.empty())
        return;

    const FrameResources& frame = frames_[frameIndex];
    const FrameResources::WorldViewportResources& worldFrame = frame.world[static_cast<size_t>(viewport)];
    if (!worldFrame.mappedVertices || !worldFrame.mappedTransform || !worldFrame.mappedStyle ||
        worldVertices_.size() > frame.vertexCapacity || !pipeline_.GetWorldPipelineState())
        return;

    const XMMATRIX view = XMLoadFloat4x4(&camera.view);
    const XMMATRIX inverseView = XMMatrixInverse(nullptr, view);
    const XMVECTOR cameraRight = XMVector3Normalize(XMVector3TransformNormal(XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f), inverseView));
    const XMVECTOR cameraUp = XMVector3Normalize(XMVector3TransformNormal(XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f), inverseView));

    size_t outputVertexCount = 0;
    for (const WorldLabelBatch& batch : worldLabelBatches_)
    {
        if (!batch.visible || (viewport == WorldTextViewport::Game && batch.sceneViewOnly))
            continue;

        const XMVECTOR anchor = XMLoadFloat3(&batch.worldPosition);
        for (size_t i = 0; i < batch.vertexCount; ++i)
        {
            const TextVertex& source = worldVertices_[batch.firstVertex + i];
            const XMVECTOR world = anchor + cameraRight * (source.position.x * batch.worldScale) -
                cameraUp * (source.position.y * batch.worldScale);
            TextVertex& destination = worldFrame.mappedVertices[outputVertexCount++];
            XMStoreFloat3(&destination.position, world);
            destination.uv = source.uv;
            destination.color = source.color;
            destination.renderMode = source.renderMode;
        }
    }

    const XMMATRIX projection = XMLoadFloat4x4(&camera.proj);
    XMStoreFloat4x4(&worldFrame.mappedTransform->worldViewProjection, XMMatrixTranspose(view * projection));
    *worldFrame.mappedStyle = {};
    worldFrame.mappedStyle->color = { 1.0f, 1.0f, 1.0f, 1.0f };
    worldFrame.mappedStyle->opacity = 1.0f;
    worldFrame.mappedStyle->renderMode = static_cast<float>(pipeline_.GetRenderMode() == TextRenderMode::Sdf ? 1 : 0);
    worldFrame.mappedStyle->sdfDistanceRange = kFontAtlasSdfDistanceRange;

    commandList->SetGraphicsRootSignature(pipeline_.GetRootSignature());
    commandList->SetPipelineState(pipeline_.GetWorldPipelineState());
    commandList->SetGraphicsRootConstantBufferView(0, worldFrame.transformGpuAddress);
    commandList->SetGraphicsRootConstantBufferView(1, worldFrame.styleGpuAddress);
    commandList->SetGraphicsRootDescriptorTable(2, atlas_.GetDescriptor().gpu);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->IASetVertexBuffers(0, 1, &worldFrame.vertexView);
    commandList->DrawInstanced(static_cast<UINT>(outputVertexCount), 1, 0, 0);
}
