#pragma once

#include "DX12Common.h"
#include "DescriptorAllocator.h"

#include <DirectXMath.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

struct IDWriteFactory;
struct IDWriteFontFace;

struct FontGlyph
{
    uint32_t codepoint = 0;
    uint16_t glyphIndex = 0;
    int atlasX = 0;
    int atlasY = 0;
    int width = 0;
    int height = 0;
    float bearingX = 0.0f;
    float bearingY = 0.0f;
    float advanceX = 0.0f;
    DirectX::XMFLOAT4 uv{};
};

struct FontAtlasMetrics
{
    float pixelSize = 0.0f;
    float ascent = 0.0f;
    float descent = 0.0f;
    float lineSpacing = 0.0f;
};

inline constexpr int kFontAtlasSdfPadding = 8;
inline constexpr float kFontAtlasSdfDistanceRange = 8.0f;

class FontAtlas
{
public:
    // Releases the GPU atlas resource and its descriptor allocation.
    ~FontAtlas();

    // Loads a TrueType font and generates the CPU-side ASCII atlas.
    bool Generate(const std::string& fontPath, float pixelSize = 32.0f);
    // Uploads the CPU atlas to a DX12 texture and creates its shared-heap SRV.
    bool UploadGpu();
    // Releases GPU ownership while retaining the generated CPU atlas.
    void ReleaseGpu();
    // Validates dimensions, printable ASCII coverage, UVs, and representative metrics.
    bool ValidateAscii(std::string& outError) const;

    // Returns the source font path used to generate the atlas.
    const std::string& GetFontPath() const { return fontPath_; }
    // Returns the scaled font ascent, descent, and line spacing.
    const FontAtlasMetrics& GetMetrics() const { return metrics_; }
    // Returns the CPU atlas width in pixels.
    int GetWidth() const { return width_; }
    // Returns the CPU atlas height in pixels.
    int GetHeight() const { return height_; }
    // Returns the number of generated glyph records.
    size_t GetGlyphCount() const { return glyphs_.size(); }
    // Finds a glyph by codepoint, falling back to '?' when available.
    const FontGlyph* FindGlyph(uint32_t codepoint) const;
    // Returns interleaved raster-coverage (R) and SDF (G) CPU atlas pixels.
    const std::vector<uint8_t>& GetPixels() const { return pixels_; }
    // Returns the SDF padding in source-font pixels.
    int GetSdfPadding() const { return kFontAtlasSdfPadding; }
    // Returns the signed-distance range encoded around the 0.5 edge value.
    float GetSdfDistanceRange() const { return kFontAtlasSdfDistanceRange; }

    // Returns the uploaded GPU texture, if one exists.
    ID3D12Resource* GetTextureResource() const { return texture_.Get(); }
    // Returns the SRV allocation used by the atlas texture.
    const DescriptorAllocation& GetDescriptor() const { return descriptor_; }
    // Reports whether the atlas texture and SRV are both valid.
    bool IsGpuUploaded() const { return texture_ != nullptr && static_cast<bool>(descriptor_); }

private:
    // Rasterizes the supported glyphs, builds SDFs with an exact distance transform,
    // and packs raster/SDF channels into the CPU atlas.
    bool GenerateGlyphs(IDWriteFactory* factory, IDWriteFontFace* fontFace, float pixelSize);

    std::string fontPath_;
    FontAtlasMetrics metrics_{};
    int width_ = 0;
    int height_ = 0;
    std::vector<uint8_t> pixels_;
    std::unordered_map<uint32_t, FontGlyph> glyphs_;

    Microsoft::WRL::ComPtr<ID3D12Resource> texture_;
    ID3D12Device* uploadDevice_ = nullptr;
    DescriptorAllocation descriptor_{};
};
