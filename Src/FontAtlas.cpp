#include "FontAtlas.h"

#include "Graphics.h"
#include "Logger.h"

#include <dwrite.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <memory>

#pragma comment(lib, "dwrite.lib")

using Microsoft::WRL::ComPtr;

namespace
{
    constexpr int kAtlasWidth = 1024;
    constexpr int kAtlasHeight = 1024;
    constexpr int kAtlasPadding = 2;
    constexpr uint32_t kFirstAscii = 32;
    constexpr uint32_t kLastAscii = 126;

    struct RasterGlyph
    {
        FontGlyph glyph{};
        std::vector<uint8_t> rasterPixels;
        std::vector<uint8_t> sdfPixels;
    };

    // Computes an exact squared Euclidean distance transform in linear time per row/column.
    static void DistanceTransform1D(const std::vector<float>& input, std::vector<float>& output)
    {
        const int length = static_cast<int>(input.size());
        output.resize(input.size());
        if (length == 0)
            return;

        constexpr float infinity = 1.0e20f;
        std::vector<int> envelope(static_cast<size_t>(length));
        std::vector<float> boundaries(static_cast<size_t>(length) + 1u);
        int envelopeCount = 0;
        envelope[0] = 0;
        boundaries[0] = -infinity;
        boundaries[1] = infinity;

        for (int q = 1; q < length; ++q)
        {
            float intersection = 0.0f;
            do
            {
                const int v = envelope[envelopeCount];
                intersection = ((input[q] + static_cast<float>(q * q)) -
                    (input[v] + static_cast<float>(v * v))) / static_cast<float>(2 * (q - v));
                if (intersection <= boundaries[envelopeCount])
                    --envelopeCount;
            } while (envelopeCount >= 0 && intersection <= boundaries[envelopeCount]);

            ++envelopeCount;
            envelope[envelopeCount] = q;
            boundaries[envelopeCount] = intersection;
            boundaries[envelopeCount + 1] = infinity;
        }

        envelopeCount = 0;
        for (int q = 0; q < length; ++q)
        {
            while (boundaries[envelopeCount + 1] < static_cast<float>(q))
                ++envelopeCount;
            const float distance = static_cast<float>(q - envelope[envelopeCount]);
            output[q] = distance * distance + input[envelope[envelopeCount]];
        }
    }

    // Builds a padded SDF where 0.5 is the glyph boundary, values above 0.5 are inside,
    // and values below 0.5 are outside. The exact transform avoids per-pixel brute force.
    static void BuildSignedDistanceField(const std::vector<uint8_t>& coverage, int sourceWidth, int sourceHeight,
        std::vector<uint8_t>& outRaster, std::vector<uint8_t>& outSdf)
    {
        const int width = sourceWidth + kFontAtlasSdfPadding * 2;
        const int height = sourceHeight + kFontAtlasSdfPadding * 2;
        const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
        std::vector<uint8_t> inside(pixelCount, 0);
        outRaster.assign(pixelCount, 0);
        for (int y = 0; y < sourceHeight; ++y)
        {
            for (int x = 0; x < sourceWidth; ++x)
            {
                const size_t sourceIndex = static_cast<size_t>(y) * static_cast<size_t>(sourceWidth) + static_cast<size_t>(x);
                const size_t targetIndex = static_cast<size_t>(y + kFontAtlasSdfPadding) * static_cast<size_t>(width) +
                    static_cast<size_t>(x + kFontAtlasSdfPadding);
                outRaster[targetIndex] = coverage[sourceIndex];
                inside[targetIndex] = coverage[sourceIndex] >= 128 ? 1u : 0u;
            }
        }

        constexpr float infinity = 1.0e20f;
        auto transform = [&](bool targetInside)
        {
            std::vector<float> horizontal(pixelCount, infinity);
            std::vector<float> vertical(pixelCount, infinity);
            std::vector<float> source(static_cast<size_t>(width));
            std::vector<float> result;
            for (int y = 0; y < height; ++y)
            {
                for (int x = 0; x < width; ++x)
                {
                    const bool pixelInside =
                        inside[static_cast<size_t>(y) * static_cast<size_t>(width) +
                               static_cast<size_t>(x)] != 0u;
                    source[static_cast<size_t>(x)] =
                        pixelInside == targetInside ? 0.0f : infinity;
                }
                DistanceTransform1D(source, result);
                for (int x = 0; x < width; ++x)
                    horizontal[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] = result[static_cast<size_t>(x)];
            }

            source.resize(static_cast<size_t>(height));
            for (int x = 0; x < width; ++x)
            {
                for (int y = 0; y < height; ++y)
                    source[static_cast<size_t>(y)] = horizontal[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)];
                DistanceTransform1D(source, result);
                for (int y = 0; y < height; ++y)
                    vertical[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] = result[static_cast<size_t>(y)];
            }
            return vertical;
        };

        const std::vector<float> distanceToInside = transform(true);
        const std::vector<float> distanceToOutside = transform(false);
        outSdf.resize(pixelCount);
        for (size_t index = 0; index < pixelCount; ++index)
        {
            const bool isInside = inside[index] != 0;
            const float signedDistance = isInside ? std::sqrt(distanceToOutside[index]) : -std::sqrt(distanceToInside[index]);
            const float encoded = std::clamp(0.5f + signedDistance / (2.0f * kFontAtlasSdfDistanceRange), 0.0f, 1.0f);
            outSdf[index] = static_cast<uint8_t>(std::round(encoded * 255.0f));
        }
    }

    // Checks whether DirectWrite returned a non-empty rasterization rectangle.
    // Empty bounds are valid for glyphs such as whitespace and do not require
    // an atlas pixel copy.
    static bool IsValidTextureBounds(const RECT& bounds)
    {
        return bounds.right > bounds.left && bounds.bottom > bounds.top;
    }

    // Resolves project-relative font assets even when Visual Studio launches the executable from x64/Debug.
    static std::filesystem::path ResolveFontPath(const std::string& requestedPath)
    {
        const std::filesystem::path requested(requestedPath);
        if (requested.is_absolute() && std::filesystem::is_regular_file(requested))
            return requested;
        if (std::filesystem::is_regular_file(requested))
            return std::filesystem::absolute(requested);

        wchar_t modulePath[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(nullptr, modulePath, ARRAYSIZE(modulePath));
        if (length == 0 || length >= ARRAYSIZE(modulePath))
            return {};

        std::filesystem::path directory(modulePath);
        directory = directory.parent_path();
        for (int level = 0; level < 6 && !directory.empty(); ++level)
        {
            const std::filesystem::path candidate = directory / requested;
            if (std::filesystem::is_regular_file(candidate))
                return candidate;
            directory = directory.parent_path();
        }
        return {};
    }
}

// Releases the GPU texture and descriptor owned by this atlas instance.
// The CPU-side generated glyph data is released by normal member destruction.
FontAtlas::~FontAtlas()
{
    ReleaseGpu();
}

// Loads a TrueType font through DirectWrite, computes scaled line metrics, and
// generates the printable ASCII glyph raster data in CPU memory.
//
// The atlas is regenerated from scratch, so any previously uploaded GPU
// texture and descriptor are released before generation begins. Returns false
// when the source font, DirectWrite objects, metrics, or glyph generation fail.
bool FontAtlas::Generate(const std::string& fontPath, float pixelSize)
{
    fontPath_.clear();
    metrics_ = {};
    width_ = 0;
    height_ = 0;
    pixels_.clear();
    glyphs_.clear();
    ReleaseGpu();

    const std::filesystem::path resolvedPath = ResolveFontPath(fontPath);
    if (fontPath.empty() || pixelSize <= 0.0f || resolvedPath.empty())
    {
        Logger::Log(LogLevel::Error, std::format("Font atlas source is unavailable: {} (cwd='{}')",
            fontPath, std::filesystem::current_path().string()), "FontAtlas");
        return false;
    }

    ComPtr<IDWriteFactory> factory;
    HRESULT hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(factory.GetAddressOf()));
    if (FAILED(hr) || !factory)
    {
        Logger::Log(LogLevel::Error, std::format("DirectWrite factory creation failed HR=0x{:08X}", static_cast<UINT>(hr)), "FontAtlas");
        return false;
    }

    const std::wstring widePath = resolvedPath.wstring();
    ComPtr<IDWriteFontFile> fontFile;
    hr = factory->CreateFontFileReference(widePath.c_str(), nullptr, &fontFile);
    if (FAILED(hr) || !fontFile)
    {
        Logger::Log(LogLevel::Error, std::format("DirectWrite could not load font file: {} HR=0x{:08X}",
            resolvedPath.string(), static_cast<UINT>(hr)), "FontAtlas");
        return false;
    }

    BOOL supported = FALSE;
    DWRITE_FONT_FILE_TYPE fileType{};
    DWRITE_FONT_FACE_TYPE faceType{};
    UINT32 faceCount = 0;
    hr = fontFile->Analyze(&supported, &fileType, &faceType, &faceCount);
    if (FAILED(hr) || !supported || faceCount == 0 || faceType != DWRITE_FONT_FACE_TYPE_TRUETYPE)
    {
        Logger::Log(LogLevel::Error, std::format("Unsupported font file: {} HR=0x{:08X} supported={} faces={} type={}",
            resolvedPath.string(), static_cast<UINT>(hr), supported ? 1 : 0, faceCount, static_cast<int>(faceType)), "FontAtlas");
        return false;
    }

    ComPtr<IDWriteFontFace> fontFace;
    hr = factory->CreateFontFace(faceType, 1, fontFile.GetAddressOf(), 0, DWRITE_FONT_SIMULATIONS_NONE, &fontFace);
    if (FAILED(hr) || !fontFace)
    {
        Logger::Log(LogLevel::Error, std::format("DirectWrite font face creation failed: {} HR=0x{:08X}",
            resolvedPath.string(), static_cast<UINT>(hr)), "FontAtlas");
        return false;
    }

    DWRITE_FONT_METRICS designMetrics{};
    fontFace->GetMetrics(&designMetrics);
    if (designMetrics.designUnitsPerEm == 0)
    {
        Logger::Log(LogLevel::Error, std::format("Font metrics have zero designUnitsPerEm: {}", resolvedPath.string()), "FontAtlas");
        return false;
    }

    const float scale = pixelSize / static_cast<float>(designMetrics.designUnitsPerEm);
    metrics_.pixelSize = pixelSize;
    metrics_.ascent = static_cast<float>(designMetrics.ascent) * scale;
    metrics_.descent = static_cast<float>(designMetrics.descent) * scale;
    metrics_.lineSpacing = static_cast<float>(designMetrics.ascent + designMetrics.descent + designMetrics.lineGap) * scale;

    if (!GenerateGlyphs(factory.Get(), fontFace.Get(), pixelSize))
    {
        Logger::Log(LogLevel::Error, std::format("Glyph rasterization failed for font: {}", resolvedPath.string()), "FontAtlas");
        fontPath_.clear();
        metrics_ = {};
        width_ = 0;
        height_ = 0;
        pixels_.clear();
        glyphs_.clear();
        return false;
    }

    fontPath_ = resolvedPath.string();
    Logger::Log(LogLevel::Info, std::format("Generated font atlas '{}' {}x{} glyphs={}", fontPath_, width_, height_, glyphs_.size()), "FontAtlas");
    return true;
}

// Rasterizes printable ASCII glyphs with DirectWrite, computes padded SDF regions,
// and packs raster coverage plus SDF pixels into the fixed 1024x1024 CPU atlas.
//
// Stores per-glyph bearings, advances, atlas positions, and normalized UVs.
// Glyphs with empty raster bounds still receive metrics and an atlas entry,
// which preserves lookup coverage for whitespace. Returns false if DirectWrite
// cannot rasterize a glyph or the atlas has insufficient space.
bool FontAtlas::GenerateGlyphs(IDWriteFactory* factory, IDWriteFontFace* fontFace, float pixelSize)
{
    if (!factory || !fontFace)
        return false;

    DWRITE_FONT_METRICS designMetrics{};
    fontFace->GetMetrics(&designMetrics);
    const float scale = pixelSize / static_cast<float>(designMetrics.designUnitsPerEm);
    std::vector<RasterGlyph> rasterGlyphs;
    rasterGlyphs.reserve(kLastAscii - kFirstAscii + 1);

    for (uint32_t codepoint = kFirstAscii; codepoint <= kLastAscii; ++codepoint)
    {
        UINT32 codepointValue = codepoint;
        UINT16 glyphIndex = 0;
        if (FAILED(fontFace->GetGlyphIndices(&codepointValue, 1, &glyphIndex)))
            continue;

        DWRITE_GLYPH_METRICS designGlyphMetrics{};
        fontFace->GetDesignGlyphMetrics(&glyphIndex, 1, &designGlyphMetrics, FALSE);

        float advance = static_cast<float>(designGlyphMetrics.advanceWidth) * scale;
        DWRITE_GLYPH_RUN glyphRun{};
        glyphRun.fontFace = fontFace;
        glyphRun.fontEmSize = pixelSize;
        glyphRun.glyphCount = 1;
        glyphRun.glyphIndices = &glyphIndex;
        glyphRun.glyphAdvances = &advance;

        ComPtr<IDWriteGlyphRunAnalysis> analysis;
        HRESULT hr = factory->CreateGlyphRunAnalysis(
            &glyphRun,
            1.0f,
            nullptr,
            DWRITE_RENDERING_MODE_ALIASED,
            DWRITE_MEASURING_MODE_NATURAL,
            0.0f,
            0.0f,
            &analysis);
        if (FAILED(hr) || !analysis)
            return false;

        RECT bounds{};
        hr = analysis->GetAlphaTextureBounds(DWRITE_TEXTURE_ALIASED_1x1, &bounds);
        if (FAILED(hr))
            return false;

        RasterGlyph raster{};
        raster.glyph.codepoint = codepoint;
        raster.glyph.glyphIndex = glyphIndex;
        raster.glyph.bearingX = static_cast<float>(bounds.left);
        raster.glyph.bearingY = static_cast<float>(-bounds.top);
        raster.glyph.advanceX = static_cast<float>(designGlyphMetrics.advanceWidth) * scale;

        if (IsValidTextureBounds(bounds))
        {
            const int sourceWidth = bounds.right - bounds.left;
            const int sourceHeight = bounds.bottom - bounds.top;
            std::vector<uint8_t> sourcePixels(static_cast<size_t>(sourceWidth) * static_cast<size_t>(sourceHeight));
            hr = analysis->CreateAlphaTexture(
                DWRITE_TEXTURE_ALIASED_1x1,
                &bounds,
                sourcePixels.data(),
                static_cast<UINT32>(sourcePixels.size()));
            if (FAILED(hr))
                return false;

            BuildSignedDistanceField(sourcePixels, sourceWidth, sourceHeight, raster.rasterPixels, raster.sdfPixels);
            raster.glyph.width = sourceWidth + kFontAtlasSdfPadding * 2;
            raster.glyph.height = sourceHeight + kFontAtlasSdfPadding * 2;
            raster.glyph.bearingX -= static_cast<float>(kFontAtlasSdfPadding);
            raster.glyph.bearingY += static_cast<float>(kFontAtlasSdfPadding);
        }
        rasterGlyphs.push_back(std::move(raster));
    }

    if (rasterGlyphs.empty())
        return false;

    width_ = kAtlasWidth;
    height_ = kAtlasHeight;
    pixels_.assign(static_cast<size_t>(width_) * static_cast<size_t>(height_) * 2u, 0);

    int cursorX = kAtlasPadding;
    int cursorY = kAtlasPadding;
    int rowHeight = 0;
    for (RasterGlyph& raster : rasterGlyphs)
    {
        if (raster.glyph.width > 0 && cursorX + raster.glyph.width + kAtlasPadding > width_)
        {
            cursorX = kAtlasPadding;
            cursorY += rowHeight + kAtlasPadding;
            rowHeight = 0;
        }

        if (raster.glyph.width > 0 && cursorY + raster.glyph.height + kAtlasPadding > height_)
            return false;

        raster.glyph.atlasX = cursorX;
        raster.glyph.atlasY = cursorY;
        if (raster.glyph.width > 0 && raster.glyph.height > 0)
        {
            for (int y = 0; y < raster.glyph.height; ++y)
            {
                const size_t sourceOffset = static_cast<size_t>(y) * static_cast<size_t>(raster.glyph.width);
                const size_t targetPixel = static_cast<size_t>(cursorY + y) * static_cast<size_t>(width_) + static_cast<size_t>(cursorX);
                for (int x = 0; x < raster.glyph.width; ++x)
                {
                    const size_t targetOffset = (targetPixel + static_cast<size_t>(x)) * 2u;
                    pixels_[targetOffset] = raster.rasterPixels[sourceOffset + static_cast<size_t>(x)];
                    pixels_[targetOffset + 1u] = raster.sdfPixels[sourceOffset + static_cast<size_t>(x)];
                }
            }
            cursorX += raster.glyph.width + kAtlasPadding;
            rowHeight = (std::max)(rowHeight, raster.glyph.height);
        }

        raster.glyph.uv = {
            static_cast<float>(raster.glyph.atlasX) / static_cast<float>(width_),
            static_cast<float>(raster.glyph.atlasY) / static_cast<float>(height_),
            static_cast<float>(raster.glyph.atlasX + raster.glyph.width) / static_cast<float>(width_),
            static_cast<float>(raster.glyph.atlasY + raster.glyph.height) / static_cast<float>(height_)
        };
        glyphs_[raster.glyph.codepoint] = raster.glyph;
    }

    return true;
}

// Uploads the generated raster/SDF atlas into a default-heap R8G8 texture and
// creates its shader-resource view in the shared shader-visible descriptor heap.
//
// The upload command list copies through an upload-heap buffer, transitions the
// texture from COPY_DEST to PIXEL_SHADER_RESOURCE, and waits on a temporary
// fence before releasing the temporary upload resources. This synchronous wait
// is required because the upload buffer and command objects are local. The
// method must be called outside rendering and returns false if device, queue,
// resource, synchronization, or descriptor allocation setup fails.
bool FontAtlas::UploadGpu()
{
    if (pixels_.empty() || width_ <= 0 || height_ <= 0)
    {
        Logger::Log(LogLevel::Error, "Font atlas GPU upload skipped because CPU atlas data is empty.", "FontAtlas");
        return false;
    }
    Graphics& graphics = Graphics::GetInstance();
    graphics.AssertNotInRender("FontAtlas::UploadGpu");
    ID3D12Device* device = graphics.GetDevice();
    ID3D12CommandQueue* queue = graphics.GetCommandQueue();
    if (!device || !queue)
    {
        Logger::Log(LogLevel::Error, std::format("Font atlas GPU upload missing device or queue (device={} queue={})",
            device ? 1 : 0, queue ? 1 : 0), "FontAtlas");
        return false;
    }
    if (IsGpuUploaded() && uploadDevice_ == device)
        return true;

    ReleaseGpu();

    D3D12_RESOURCE_DESC textureDesc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R8G8_UNORM, width_, height_);
    const CD3DX12_HEAP_PROPERTIES defaultHeap(D3D12_HEAP_TYPE_DEFAULT);
    HRESULT hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &textureDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture_));
    if (FAILED(hr))
    {
        Logger::Log(LogLevel::Error, std::format("Font atlas texture creation failed HR=0x{:08X}", static_cast<UINT>(hr)), "FontAtlas");
        return false;
    }

    UINT64 uploadSize = 0;
    device->GetCopyableFootprints(&textureDesc, 0, 1, 0, nullptr, nullptr, nullptr, &uploadSize);
    ComPtr<ID3D12Resource> upload;
    const CD3DX12_HEAP_PROPERTIES uploadHeap(D3D12_HEAP_TYPE_UPLOAD);
    const auto uploadBufferDesc = CD3DX12_RESOURCE_DESC::Buffer(uploadSize);
    hr = device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &uploadBufferDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload));
    if (FAILED(hr))
    {
        Logger::Log(LogLevel::Error, std::format("Font atlas upload-buffer creation failed HR=0x{:08X}", static_cast<UINT>(hr)), "FontAtlas");
        texture_.Reset();
        return false;
    }

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))))
    {
        Logger::Log(LogLevel::Error, "Font atlas upload command objects could not be created.", "FontAtlas");
        texture_.Reset();
        return false;
    }

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 rowSize = 0;
    UINT64 totalSize = 0;
    device->GetCopyableFootprints(&textureDesc, 0, 1, 0, &footprint, &rows, &rowSize, &totalSize);
    uint8_t* mapped = nullptr;
    D3D12_RANGE readRange{ 0, 0 };
    if (FAILED(upload->Map(0, &readRange, reinterpret_cast<void**>(&mapped))))
    {
        Logger::Log(LogLevel::Error, "Font atlas upload buffer mapping failed.", "FontAtlas");
        texture_.Reset();
        return false;
    }
    for (UINT row = 0; row < rows; ++row)
    {
        const size_t sourceOffset = static_cast<size_t>(row) * static_cast<size_t>(width_) * 2u;
        const size_t targetOffset = static_cast<size_t>(footprint.Offset) + static_cast<size_t>(row) * static_cast<size_t>(footprint.Footprint.RowPitch);
        std::copy_n(pixels_.data() + sourceOffset, static_cast<size_t>(width_) * 2u, mapped + targetOffset);
    }
    upload->Unmap(0, nullptr);

    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = texture_.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destination.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = upload.Get();
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint = footprint;
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(texture_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    list->ResourceBarrier(1, &barrier);
    if (FAILED(list->Close()))
    {
        Logger::Log(LogLevel::Error, "Font atlas upload command list close failed.", "FontAtlas");
        texture_.Reset();
        return false;
    }

    ID3D12CommandList* commandLists[] = { list.Get() };
    queue->ExecuteCommandLists(1, commandLists);
    ComPtr<ID3D12Fence> fence;
    hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (FAILED(hr))
    {
        Logger::Log(LogLevel::Error, std::format("Font atlas upload fence creation failed HR=0x{:08X}", static_cast<UINT>(hr)), "FontAtlas");
        texture_.Reset();
        return false;
    }
    HANDLE eventHandle = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (!eventHandle)
    {
        Logger::Log(LogLevel::Error, "Font atlas upload fence event creation failed.", "FontAtlas");
        texture_.Reset();
        return false;
    }
    const UINT64 fenceValue = 1;
    hr = queue->Signal(fence.Get(), fenceValue);
    if (SUCCEEDED(hr) && fence->GetCompletedValue() < fenceValue)
    {
        hr = fence->SetEventOnCompletion(fenceValue, eventHandle);
        if (SUCCEEDED(hr))
            WaitForSingleObject(eventHandle, INFINITE);
    }
    CloseHandle(eventHandle);
    if (FAILED(hr))
    {
        Logger::Log(LogLevel::Error, std::format("Font atlas upload queue signal failed HR=0x{:08X}", static_cast<UINT>(hr)), "FontAtlas");
        texture_.Reset();
        return false;
    }

    descriptor_ = Graphics::AllocateSRVPair();
    if (!descriptor_)
    {
        Logger::Log(LogLevel::Error, "Font atlas SRV allocation failed.", "FontAtlas");
        texture_.Reset();
        return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Format = DXGI_FORMAT_R8G8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(texture_.Get(), &srv, descriptor_.cpu);
    uploadDevice_ = device;
    return true;
}

// Validates the generated atlas dimensions, pixel storage, printable ASCII
// coverage, UV ranges, representative glyph metrics, and line metrics.
// Clears outError on entry and fills it with the first detected problem;
// returns true only when all expected CPU-side atlas data is valid.
bool FontAtlas::ValidateAscii(std::string& outError) const
{
    outError.clear();
    if (width_ != 1024 || height_ != 1024)
    {
        outError = "Atlas dimensions are not 1024x1024.";
        return false;
    }
    if (pixels_.size() != static_cast<size_t>(width_) * static_cast<size_t>(height_) * 2u)
    {
        outError = "Atlas pixel buffer size is invalid.";
        return false;
    }
    if (glyphs_.size() != 95)
    {
        outError = std::format("Expected 95 ASCII glyphs, found {}.", glyphs_.size());
        return false;
    }

    for (uint32_t codepoint = 32; codepoint <= 126; ++codepoint)
    {
        const FontGlyph* glyph = FindGlyph(codepoint);
        if (!glyph || glyph->uv.x < 0.0f || glyph->uv.y < 0.0f || glyph->uv.z > 1.0f || glyph->uv.w > 1.0f || glyph->uv.x > glyph->uv.z || glyph->uv.y > glyph->uv.w)
        {
            outError = std::format("Invalid glyph or UV coordinates for codepoint {}.", codepoint);
            return false;
        }
    }

    const FontGlyph* representative = FindGlyph('A');
    if (!representative || representative->advanceX <= 0.0f || representative->width <= 0 || representative->height <= 0)
    {
        outError = "Representative glyph metrics are invalid.";
        return false;
    }
    if (metrics_.ascent <= 0.0f || metrics_.descent <= 0.0f || metrics_.lineSpacing <= 0.0f)
    {
        outError = "Font line metrics are invalid.";
        return false;
    }
    return true;
}

// Releases the atlas texture and descriptor association without changing the
// generated CPU pixels or glyph metrics. The descriptor belongs to the shared
// heap; this only clears this atlas's allocation record.
void FontAtlas::ReleaseGpu()
{
    texture_.Reset();
    uploadDevice_ = nullptr;
    descriptor_ = {};
}

// Finds a glyph by Unicode codepoint, falling back to the question-mark glyph
// when the requested codepoint is not present. Returns nullptr only when both
// the requested glyph and the fallback are unavailable.
const FontGlyph* FontAtlas::FindGlyph(uint32_t codepoint) const
{
    auto it = glyphs_.find(codepoint);
    if (it != glyphs_.end())
        return &it->second;
    it = glyphs_.find('?');
    return it != glyphs_.end() ? &it->second : nullptr;
}
