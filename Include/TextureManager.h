#pragma once

#include "DX12Common.h"

#include <array>
#include <memory>
#include <string>
#include <unordered_map>

struct Texture
{
    ID3D12Resource* resource = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE srvCPU = {};
    D3D12_GPU_DESCRIPTOR_HANDLE srvGPU = {};
    int width = 0;
    int height = 0;
    bool isCubemap = false;
    std::string sourcePath;
};

class TextureManager
{
public:
    // Returns the process-wide texture cache and resource owner.
    static TextureManager& GetInstance();

    // Decodes, uploads, caches, and returns a 2D texture for path.
    Texture* LoadTexture(const std::string& path);
    // Loads six same-sized faces into a cached cubemap texture.
    Texture* LoadCubemap(const std::array<std::string, 6>& facePaths);
    // Returns the cached 1x1 white fallback texture, creating it on demand.
    Texture* GetWhiteTexture();
    // Returns the cached flat-normal fallback texture, creating it on demand.
    Texture* GetDefaultNormalTexture();
    // Returns the default built-in sky texture.
    Texture* GetDefaultSkyTexture();
    // Generates or returns a cached procedural sky texture for presetId.
    Texture* GetBuiltInSkyTexture(const std::string& presetId);
    // Releases all cached TextureRecord resources and invalidates returned pointers.
    void Shutdown();

private:
    struct TextureRecord
    {
        Texture texture = {};
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    };

    // Uploads RGBA pixels, transitions the resource for shader access, allocates
    // an SRV, and stores the owning resource under key.
    Texture* CreateTextureFromPixels(const std::string& key, const void* pixels, int width, int height);
    // Uploads six RGBA faces and creates a TEXTURECUBE SRV owned by the cache.
    Texture* CreateTextureCubeFromPixels(const std::string& key, const std::array<const void*, 6>& facePixels, int width, int height);

    std::unordered_map<std::string, std::unique_ptr<TextureRecord>> m_Textures;
};
