#pragma once
#include <d3d12.h>
#include <string>
#include <unordered_map>
#include <wrl/client.h>

// Structure to hold loaded texture information
struct LoadedTexture {
    Microsoft::WRL::ComPtr<ID3D12Resource> Resource;
    D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle;
    D3D12_GPU_DESCRIPTOR_HANDLE GpuHandle;
    ImTextureID TextureID;
};

// Public ImGuiUtils functions
namespace ImGuiUtils {
// ----------------------------------------------------------
// GPU texture loader from file
// ----------------------------------------------------------
    // Loads an image, uploads it through the active DirectX 12 device, and returns its ImGui texture ID.
    ImTextureID LoadTextureFromFile(const char* filename);
    // Releases texture resources retained by the ImGui utility layer.
    void ReleaseAllTextures();
    // Releases one retained DirectX 12 texture after the caller has synchronized its GPU use.
    void ReleaseTexture(ImTextureID textureId);

// ----------------------------------------------------------
// CPU image loader (returns raw pixel data)
// ----------------------------------------------------------
    // Loads image pixels into CPU memory as RGBA data; the caller owns the returned buffer.
    unsigned char* LoadImageCPU(const char* filename, int& width, int& height, int& channels);
    // Frees a buffer returned by LoadImageCPU.
    void FreeImageCPU(unsigned char* data);

// ----------------------------------------------------------
// CPU-only image loaders (no GPU interaction)
// ----------------------------------------------------------
    // Loads image pixels without creating a GPU resource; the caller owns the returned buffer.
    unsigned char* LoadImageFromFile(
        const char* filename,
        int* outWidth,
        int* outHeight,
        int* outChannels);

    // Frees a buffer returned by LoadImageFromFile.
    void FreeCPUImage(unsigned char* data);

// ----------------------------------------------------------
// GPU texture creator from CPU memory
// ----------------------------------------------------------
    // Uploads caller-provided RGBA pixels to DirectX 12 and returns an ImGui texture ID.
    ImTextureID CreateTextureFromMemory(
        unsigned char* pixels,
        int width,
        int height,
        int channels);
}

// 🔧 Ensure ImGui style alpha is within valid range [0.0, 1.0]
void SanitizeImGuiStyleAlpha();