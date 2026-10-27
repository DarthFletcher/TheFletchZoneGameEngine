#pragma once

#include "TextureManager.h"

#include <DirectXMath.h>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

enum class MaterialParamType
{
    Float,
    Texture
};

struct MaterialParameter
{
    std::string name;
    MaterialParamType type = MaterialParamType::Float;
    float floatValue = 0.0f;
    Texture* textureValue = nullptr;
};

struct Material
{
    std::string name;
    Texture* albedo = nullptr;
    Texture* normal = nullptr;
    Texture* metallicMap = nullptr;
    Texture* roughnessMap = nullptr;
    DirectX::XMFLOAT3 baseColor{ 0.78f, 0.80f, 0.84f };
    float metallic = 0.0f;
    float roughness = 1.0f;
    std::vector<MaterialParameter> parameters;

    // Adds or updates a named float parameter and mirrors known built-in values.
    void SetFloat(const std::string& name, float value);
    // Adds or updates a named texture parameter; the Texture pointer is borrowed.
    void SetTexture(const std::string& name, Texture* tex);
    // Updates the RGB base color and its parameter entries.
    void SetBaseColor(const DirectX::XMFLOAT3& color);
};

class MaterialManager
{
public:
    // Returns the process-wide material registry.
    static MaterialManager& GetInstance();

    // Creates or returns a named material owned by the manager.
    Material* CreateMaterial(const std::string& name);
    // Copies a material, including borrowed texture pointers, under a unique name.
    Material* DuplicateMaterial(const Material& source, const std::string& newName = "");
    // Renames an ordered material entry after trimming and uniquifying the request.
    bool RenameMaterialByIndex(int index, const std::string& requestedName, std::string& outRenamedName);
    // Deletes a material and repairs scene material indices; the final material is retained.
    bool DeleteMaterialByIndex(int index);
    // Looks up a manager-owned material by name or returns nullptr.
    Material* GetMaterial(const std::string& name);
    // Looks up a manager-owned material by order index or returns nullptr.
    Material* GetMaterialByIndex(int index);
    // Returns a pointer to the ordered material name or nullptr for an invalid index.
    const std::string* GetMaterialNameByIndex(int index) const;
    // Returns the number of ordered materials.
    int GetMaterialCount() const;
    // Loads and assigns the material's albedo texture.
    Texture* LoadAlbedoTexture(Material* material, const std::string& texturePath);
    // Loads and assigns the material's normal texture.
    Texture* LoadNormalTexture(Material* material, const std::string& texturePath);
    // Loads and assigns the material's metallic texture.
    Texture* LoadMetallicTexture(Material* material, const std::string& texturePath);
    // Loads and assigns the material's roughness texture.
    Texture* LoadRoughnessTexture(Material* material, const std::string& texturePath);
    // Queues an albedo load for later main-thread processing.
    void QueueAlbedoTextureLoad(Material* material, const std::string& texturePath);
    // Queues a normal-map load for later main-thread processing.
    void QueueNormalTextureLoad(Material* material, const std::string& texturePath);
    // Processes queued texture loads and assigns successful results.
    void ProcessPendingTextureLoads();
    // Assigns a borrowed albedo texture pointer.
    void SetAlbedoTexture(Material* material, Texture* texture);
    // Assigns a borrowed normal texture pointer.
    void SetNormalTexture(Material* material, Texture* texture);
    // Assigns a borrowed metallic texture pointer.
    void SetMetallicTexture(Material* material, Texture* texture);
    // Assigns a borrowed roughness texture pointer.
    void SetRoughnessTexture(Material* material, Texture* texture);
    // Clears pending loads and destroys all manager-owned materials.
    void Shutdown();

private:
    struct PendingTextureLoad
    {
        Material* material = nullptr;
        std::string parameterName;
        std::string texturePath;
    };

    // Produces an unused material name, adding numeric suffixes when necessary.
    std::string MakeUniqueMaterialName(const std::string& baseName) const;

    std::unordered_map<std::string, std::unique_ptr<Material>> m_Materials;
    std::vector<std::string> m_MaterialOrder;
    std::vector<PendingTextureLoad> m_PendingTextureLoads;
};
