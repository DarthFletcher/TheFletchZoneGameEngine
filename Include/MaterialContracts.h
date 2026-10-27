#pragma once

#include <DirectXMath.h>
#include <cstddef>

struct alignas(256) MaterialCB
{
    DirectX::XMFLOAT4 materialBaseColor = { 0.78f, 0.80f, 0.84f, 1.0f };
    DirectX::XMFLOAT4 materialScalars = { 0.0f, 1.0f, 0.0f, 0.0f }; // metallic, roughness, flipNormalGreen, reserved
    DirectX::XMFLOAT4 materialTextureFlags = { 0.0f, 0.0f, 0.0f, 0.0f }; // albedo, normal, metallic, roughness
    DirectX::XMFLOAT4 materialReserved[13]{};

    // Writes RGB material color and forces the shader alpha component to one.
    void SetBaseColor(const DirectX::XMFLOAT3& color)
    {
        materialBaseColor = { color.x, color.y, color.z, 1.0f };
    }

    // Stores the metallic scalar in the constant-buffer contract.
    void SetMetallic(float value)
    {
        materialScalars.x = value;
    }

    // Stores the roughness scalar in the constant-buffer contract.
    void SetRoughness(float value)
    {
        materialScalars.y = value;
    }

    // Encodes whether normal-map green channels should be flipped.
    void SetFlipNormalGreen(bool enabled)
    {
        materialScalars.z = enabled ? 1.0f : 0.0f;
    }

    // Sets the shader flag indicating whether an albedo SRV is bound.
    void SetUseAlbedoTexture(bool enabled)
    {
        materialTextureFlags.x = enabled ? 1.0f : 0.0f;
    }

    // Sets the shader flag indicating whether a normal SRV is bound.
    void SetUseNormalTexture(bool enabled)
    {
        materialTextureFlags.y = enabled ? 1.0f : 0.0f;
    }

    // Sets the shader flag indicating whether a metallic SRV is bound.
    void SetUseMetallicTexture(bool enabled)
    {
        materialTextureFlags.z = enabled ? 1.0f : 0.0f;
    }

    // Sets the shader flag indicating whether a roughness SRV is bound.
    void SetUseRoughnessTexture(bool enabled)
    {
        materialTextureFlags.w = enabled ? 1.0f : 0.0f;
    }
};

static_assert(sizeof(MaterialCB) == 256, "MaterialCB must be exactly 256 bytes");
