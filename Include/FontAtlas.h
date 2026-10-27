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

class FontAtlas
{
public:
    ~FontAtlas();

    bool Generate(const std::string& fontPath, float pixelSize = 32.0f);
    bool UploadGpu();
    void ReleaseGpu();
    bool ValidateAscii(std::string& outError) const;

    const std::string& GetFontPath() const { return fontPath_; }
    const FontAtlasMetrics& GetMetrics() const { return metrics_; }
    int GetWidth() const { return width_; }
    int GetHeight() const { return height_; }
    size_t GetGlyphCount() const { return glyphs_.size(); }
    const FontGlyph* FindGlyph(uint32_t codepoint) const;
    const std::vector<uint8_t>& GetPixels() const { return pixels_; }

    ID3D12Resource* GetTextureResource() const { return texture_.Get(); }
    const DescriptorAllocation& GetDescriptor() const { return descriptor_; }
    bool IsGpuUploaded() const { return texture_ != nullptr && static_cast<bool>(descriptor_); }

private:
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
