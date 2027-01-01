#include "Scene.h"

#include "Logger.h"
#include "ShaderUtils.h"
#include "CameraData.h"
#include "Graphics.h"
#include "MaterialManager.h"
#include "Vertex.h"
#include "Frustum.h"
#include "Bounds.h"
#include "Engine.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <fstream>
#include <filesystem>
#include <format>
#include <sstream>
#include <string>
#include <vector>
#include <chrono>

#include <d3d12.h>
#include <wrl.h>
#include <DirectXMath.h>

extern ID3D12DescriptorHeap* g_SRVHeap;
extern Engine* g_engineInstance;

namespace
{
    using Microsoft::WRL::ComPtr;

    // Returns the local-space bounding radius used for primitive picking/culling.
    static float GetPrimitiveLocalBoundingRadius(ScenePrimitive primitive)
    {
        switch (primitive)
        {
        case ScenePrimitive::Empty:
            return 0.15f;
        case ScenePrimitive::Plane:
            return 0.70710678f;
        case ScenePrimitive::Capsule:
            return 0.90138782f;
        case ScenePrimitive::Torus:
            return 0.68f;
        case ScenePrimitive::Cone:
            return 0.8660254f;
        case ScenePrimitive::Sphere:
        case ScenePrimitive::Cylinder:
        case ScenePrimitive::Cube:
        default:
            return 0.8660254f;
        }
    }

    // Emits an editor scene event without taking ownership of entity.
    static void EmitSceneEvent(SceneEventType type, SceneInstance* entity = nullptr, float strength = 1.0f)
    {
        if (!g_engineInstance)
            return;

        SceneEvent evt{};
        evt.Type = type;
        evt.Entity = entity;
        evt.EventStrength = strength;
        g_engineInstance->GetEditorState().sceneEvents.Emit(evt);
    }

    static constexpr const char* kSceneTestMaterialName = "TestMaterial";
    static constexpr const char* kSceneTestTexturePath = "Assets/Meshes/crate.png";
    static bool g_loggedTestMaterialApplied = false;
    static CameraData g_LastRenderCameraData{};
    static bool g_HasLastRenderCameraData = false;
    static SceneSkyboxSettings g_SceneSkyboxSettings{};
    static VaultGameplaySettings g_VaultGameplaySettings{};
    static Texture* g_SceneSkyboxTexture = nullptr;
    static Texture* g_SceneSkyboxCubemapTexture = nullptr;

    struct Ray
    {
        DirectX::XMFLOAT3 origin{};
        DirectX::XMFLOAT3 direction{};
    };

    static std::string UnescapeJsonString(const std::string& value);

    static SceneInstance* FindSceneInstanceByIdMutable(uint32_t instanceId)
    {
        if (instanceId == 0)
            return nullptr;

        const auto& instances = Scene::GetInstances();
        for (size_t i = 0; i < instances.size(); ++i)
        {
            SceneInstance* instance = Scene::GetInstance(i);
            if (instance && instance->instanceId == instanceId)
                return instance;
        }
        return nullptr;
    }

    static const SceneInstance* FindSceneInstanceByIdConst(uint32_t instanceId)
    {
        if (instanceId == 0)
            return nullptr;

        const auto& instances = Scene::GetInstances();
        for (const auto& instance : instances)
        {
            if (instance.instanceId == instanceId)
                return &instance;
        }
        return nullptr;
    }

    // Builds an instance's local scale-rotation-translation matrix.
    static DirectX::XMMATRIX BuildSceneInstanceLocal(const SceneInstance& instance)
    {
        using namespace DirectX;
        return XMMatrixScaling(instance.scale.x, instance.scale.y, instance.scale.z) *
            XMMatrixRotationRollPitchYaw(instance.rotation.x, instance.rotation.y, instance.rotation.z) *
            XMMatrixTranslation(instance.position.x, instance.position.y, instance.position.z);
    }

    // Recursively composes local transforms with parents, with a depth guard
    // preventing malformed hierarchy cycles from recursing indefinitely.
    static DirectX::XMMATRIX BuildSceneInstanceWorldRecursive(const SceneInstance& instance, int depth = 0)
    {
        using namespace DirectX;

        if (depth > 64)
            return BuildSceneInstanceLocal(instance);

        const XMMATRIX local = BuildSceneInstanceLocal(instance);
        if (instance.parentInstanceId == 0)
            return local;

        const SceneInstance* parent = FindSceneInstanceByIdConst(instance.parentInstanceId);
        if (!parent || parent->instanceId == instance.instanceId)
            return local;

        return XMMatrixMultiply(local, BuildSceneInstanceWorldRecursive(*parent, depth + 1));
    }

    static DirectX::XMMATRIX BuildSceneInstanceWorld(const SceneInstance& instance)
    {
        return BuildSceneInstanceWorldRecursive(instance);
    }

    // Tests the parent chain while bounding traversal against cyclic data.
    static bool IsDescendantOf(uint32_t instanceId, uint32_t potentialAncestorId)
    {
        const SceneInstance* current = FindSceneInstanceByIdConst(instanceId);
        int guard = 0;
        while (current && current->parentInstanceId != 0 && guard++ < 64)
        {
            if (current->parentInstanceId == potentialAncestorId)
                return true;
            current = FindSceneInstanceByIdConst(current->parentInstanceId);
        }
        return false;
    }

    // Appends a root and all descendants once, preserving hierarchy traversal order.
    static void AppendSubtreeInstanceIds(uint32_t rootInstanceId, std::vector<uint32_t>& outIds)
    {
        if (rootInstanceId == 0)
            return;

        if (std::find(outIds.begin(), outIds.end(), rootInstanceId) == outIds.end())
            outIds.push_back(rootInstanceId);

        for (uint32_t childId : Scene::GetChildInstanceIds(rootInstanceId))
            AppendSubtreeInstanceIds(childId, outIds);
    }

    static bool HasAnyEnabledCamera()
    {
        for (const auto& instance : Scene::GetInstances())
        {
            if (instance.camera.enabled)
                return true;
        }
        return false;
    }


    // Decomposes a matrix into SceneInstance local position/rotation/scale.
    static bool DecomposeWorldToLocal(const DirectX::XMMATRIX& localMatrix, SceneInstance& instance)
    {
        using namespace DirectX;

        XMVECTOR scaleV{}, rotQ{}, transV{};
        if (!XMMatrixDecompose(&scaleV, &rotQ, &transV, localMatrix))
            return false;

        XMStoreFloat3(&instance.scale, scaleV);
        XMStoreFloat3(&instance.position, transV);

        XMFLOAT4 q{};
        XMStoreFloat4(&q, rotQ);
        const float ysqr = q.y * q.y;
        const float t0 = +2.0f * (q.w * q.x + q.y * q.z);
        const float t1 = +1.0f - 2.0f * (q.x * q.x + ysqr);
        const float t2 = (std::clamp)(+2.0f * (q.w * q.y - q.z * q.x), -1.0f, 1.0f);
        const float t3 = +2.0f * (q.w * q.z + q.x * q.y);
        const float t4 = +1.0f - 2.0f * (ysqr + q.z * q.z);

        instance.rotation.x = std::atan2(t0, t1);
        instance.rotation.y = std::asin(t2);
        instance.rotation.z = std::atan2(t3, t4);
        return true;
    }

    static DirectX::XMFLOAT4 ComputeInstanceColor(size_t index, size_t count)
    {
        const float denom = count > 1 ? float(count - 1) : 1.0f;
        const float t = float(index) / denom;
        return DirectX::XMFLOAT4(0.35f + 0.45f * t, 0.55f, 0.85f - 0.45f * t, 1.0f);
    }

    static std::string MakeSceneInstanceName(uint32_t instanceId)
    {
        return std::format("Object {}", instanceId);
    }

    static bool HasExplicitMainCamera()
    {
        for (const auto& instance : Scene::GetInstances())
        {
            if (instance.camera.enabled && instance.camera.isMain)
                return true;
        }
        return false;
    }

    static SceneInstance CreateDefaultMainCameraInstance(uint32_t instanceId)
    {
        SceneInstance instance{};
        instance.instanceId = instanceId;
        instance.parentInstanceId = 0;
        instance.name = "Main Camera";
        instance.position = { 0.0f, 5.0f, -10.0f };
        instance.rotation = { DirectX::XMConvertToRadians(26.565f), 0.0f, 0.0f };
        instance.scale = { 1.0f, 1.0f, 1.0f };
        instance.visible = false;
        instance.materialIndex = 0;
        instance.primitive = ScenePrimitive::Empty;
        instance.camera.enabled = true;
        instance.camera.isMain = true;
        instance.camera.fovY = DirectX::XMConvertToRadians(60.0f);
        instance.camera.nearClip = 0.1f;
        instance.camera.farClip = 100.0f;
        return instance;
    }

    static const char* ScenePrimitiveToString(ScenePrimitive primitive)
    {
        switch (primitive)
        {
        case ScenePrimitive::Empty: return "Empty";
        case ScenePrimitive::Sphere: return "Sphere";
        case ScenePrimitive::Plane: return "Plane";
        case ScenePrimitive::Cylinder: return "Cylinder";
        case ScenePrimitive::Capsule: return "Capsule";
        case ScenePrimitive::Torus: return "Torus";
        case ScenePrimitive::Cone: return "Cone";
        case ScenePrimitive::Cube:
        default: return "Cube";
        }
    }

    static ScenePrimitive ScenePrimitiveFromValue(int value)
    {
        switch (value)
        {
        case 4: return ScenePrimitive::Empty;
        case 5: return ScenePrimitive::Capsule;
        case 6: return ScenePrimitive::Torus;
        case 7: return ScenePrimitive::Cone;
        case 1: return ScenePrimitive::Sphere;
        case 2: return ScenePrimitive::Plane;
        case 3: return ScenePrimitive::Cylinder;
        case 0:
        default: return ScenePrimitive::Cube;
        }
    }

    static bool IsRenderablePrimitive(ScenePrimitive primitive)
    {
        return primitive != ScenePrimitive::Empty;
    }

    static const MeshData& GetMeshForPrimitive(ScenePrimitive primitive)
    {
        Graphics& gfx = Graphics::GetInstance();
        switch (primitive)
        {
        case ScenePrimitive::Sphere: return gfx.GetSphereMesh();
        case ScenePrimitive::Plane: return gfx.GetPlaneMesh();
        case ScenePrimitive::Cylinder: return gfx.GetCylinderMesh();
        case ScenePrimitive::Capsule: return gfx.GetCapsuleMesh();
        case ScenePrimitive::Torus: return gfx.GetTorusMesh();
        case ScenePrimitive::Cone: return gfx.GetConeMesh();
        case ScenePrimitive::Empty:
        case ScenePrimitive::Cube:
        default: return gfx.GetCubeMesh();
        }
    }

    // Unprojects a viewport pixel through the supplied camera into a world ray.
    static Ray ScreenPointToWorldRay(float mouseX, float mouseY, float viewportWidth, float viewportHeight, const CameraData& camera)
    {
        using namespace DirectX;

        const float w = (std::max)(viewportWidth, 1.0f);
        const float h = (std::max)(viewportHeight, 1.0f);
        const float px = (2.0f * mouseX / w) - 1.0f;
        const float py = 1.0f - (2.0f * mouseY / h);

        const XMVECTOR nearClip = XMVectorSet(px, py, 0.0f, 1.0f);
        const XMVECTOR farClip = XMVectorSet(px, py, 1.0f, 1.0f);

        const XMMATRIX view = XMLoadFloat4x4(&camera.view);
        const XMMATRIX proj = XMLoadFloat4x4(&camera.proj);
        const XMMATRIX invViewProj = XMMatrixInverse(nullptr, XMMatrixMultiply(view, proj));

        XMVECTOR nearWorld = XMVector4Transform(nearClip, invViewProj);
        XMVECTOR farWorld = XMVector4Transform(farClip, invViewProj);
        nearWorld = XMVectorScale(nearWorld, 1.0f / XMVectorGetW(nearWorld));
        farWorld = XMVectorScale(farWorld, 1.0f / XMVectorGetW(farWorld));

        Ray ray{};
        XMStoreFloat3(&ray.origin, nearWorld);
        XMStoreFloat3(&ray.direction, XMVector3Normalize(XMVectorSubtract(farWorld, nearWorld)));
        return ray;
    }

    static bool RayIntersectsAABB(const Ray& ray, const DirectX::XMFLOAT3& mins, const DirectX::XMFLOAT3& maxs, float& outT)
    {
        constexpr float kEpsilon = 1e-6f;
        float tMin = 0.0f;
        float tMax = FLT_MAX;

        const float origin[3] = { ray.origin.x, ray.origin.y, ray.origin.z };
        const float dir[3] = { ray.direction.x, ray.direction.y, ray.direction.z };
        const float bmin[3] = { mins.x, mins.y, mins.z };
        const float bmax[3] = { maxs.x, maxs.y, maxs.z };

        for (int axis = 0; axis < 3; ++axis)
        {
            if (fabsf(dir[axis]) < kEpsilon)
            {
                if (origin[axis] < bmin[axis] || origin[axis] > bmax[axis])
                    return false;
                continue;
            }

            const float invDir = 1.0f / dir[axis];
            float t1 = (bmin[axis] - origin[axis]) * invDir;
            float t2 = (bmax[axis] - origin[axis]) * invDir;
            if (t1 > t2)
                std::swap(t1, t2);

            tMin = (std::max)(tMin, t1);
            tMax = (std::min)(tMax, t2);
            if (tMax < tMin)
                return false;
        }

        outT = tMin;
        return true;
    }

    static bool RayIntersectsOBB(const Ray& ray, const SceneInstance& instance, float& outT)
    {
        using namespace DirectX;

        const XMMATRIX world = BuildSceneInstanceWorld(instance);
        const XMMATRIX invWorld = XMMatrixInverse(nullptr, world);

        XMFLOAT3 localOrigin{};
        XMFLOAT3 localDir{};
        XMStoreFloat3(&localOrigin, XMVector3TransformCoord(XMLoadFloat3(&ray.origin), invWorld));
        XMStoreFloat3(&localDir, XMVector3Normalize(XMVector3TransformNormal(XMLoadFloat3(&ray.direction), invWorld)));

        Ray localRay{};
        localRay.origin = localOrigin;
        localRay.direction = localDir;

        const DirectX::XMFLOAT3 mons{ -0.5f, -0.5f, -0.5f };
        const DirectX::XMFLOAT3 maxs{ +0.5f, +0.5f, +0.5f };
        return RayIntersectsAABB(localRay, mons, maxs, outT);
    }

    // Tests active visible instances and returns the nearest bounds hit.
    static bool FindClosestInstanceHit(const Ray& ray, int& outBestIndex, float& outBestT)
    {
        outBestIndex = -1;
        outBestT = FLT_MAX;

        const auto& instances = Scene::GetInstances();
        for (size_t i = 0; i < instances.size(); ++i)
        {
            const bool isCameraProxy = instances[i].camera.enabled;
            if (!Scene::IsInstanceActiveInHierarchy(instances[i].instanceId) ||
                (!isCameraProxy && (!instances[i].visible || !IsRenderablePrimitive(instances[i].primitive))))
                continue;

            float t = 0.0f;
            if (RayIntersectsOBB(ray, instances[i], t) && t < outBestT)
            {
                outBestT = t;
                outBestIndex = static_cast<int>(i);
            }
        }

        return outBestIndex != -1;
    }

    static bool TrySelectInstanceAtViewportPointInternal(float mouseX, float mouseY, float viewportWidth, float viewportHeight)
    {
        if (!g_HasLastRenderCameraData)
            return false;

        const Ray ray = ScreenPointToWorldRay(mouseX, mouseY, viewportWidth, viewportHeight, g_LastRenderCameraData);
        return Scene::TrySelectInstanceFromRay(ray.origin, ray.direction);
    }

    // Updates legacy animated instance matrices from bounds and elapsed time.
    static void UpdateAnimatedInstances(
        std::vector<InstanceData>& instances,
        const std::vector<Sphere>& instanceBounds,
        float timeSeconds)
    {
        using namespace DirectX;

        for (size_t i = 0; i < instances.size() && i < instanceBounds.size(); ++i)
        {
            const XMFLOAT3& center = instanceBounds[i].Center;
            const float angle = timeSeconds + static_cast<float>(i) * 0.1f;

            const XMMATRIX world =
                XMMatrixRotationY(angle) *
                XMMatrixTranslation(center.x, center.y, center.z);

            XMStoreFloat4x4(&instances[i].World, XMMatrixTranspose(world));
        }
    }

#ifndef NDEBUG
    // Temporary isolation toggle for DEVICE_HUNG investigation.
    // When true, the main cube draw uses exactly 1 instance to isolate instancing/SRV issues.
    static bool g_DebugForceSingleInstanceDraw = false;
#endif

#ifndef NDEBUG
    static void LogVertexPCLayoutOnce()
    {
        static bool s_logged = false;
        if (s_logged)
            return;
        s_logged = true;

        char buffer[256] = {};
        sprintf_s(buffer,
            "[VertexAudit] VertexPC size=%zu posOff=%zu colorOff=%zu\n",
            sizeof(VertexPC),
            offsetof(VertexPC, Position),
            offsetof(VertexPC, Color));
        OutputDebugStringA(buffer);
    }
#endif

    static constexpr UINT Align256(UINT x)
    {
        return (x + 255u) & ~255u;
    }

    // Must exactly match `cbuffer SceneCB : register(b0)` layout in the HLSL.
    // SceneCB v2 owns per-frame global render state only.
    struct alignas(256) SceneCB
    {
        float sceneView[16]{};
        float sceneProjection[16]{};
        float sceneViewProjection[16]{};
        float sceneInvViewProjection[16]{};

        float sceneCameraPosition[3] = { 0.0f, 0.0f, 0.0f };
        float sceneNearZ = 0.1f;

        float sceneViewportSize[2] = { 1.0f, 1.0f };
        float sceneInvViewportSize[2] = { 1.0f, 1.0f };

        float sceneFarZ = 100.0f;
        float sceneFovY = DirectX::XMConvertToRadians(60.0f);
        float sceneAspect = 1.0f;
        float sceneTimeSeconds = 0.0f;

        float sceneDeltaTime = 0.0f;
        float sceneRenderScale = 1.0f;
        uint32_t sceneFlags = 0;
        float scenePad0 = 0.0f;

        float sceneGridFadeDistance = 0.0f;
        float sceneGridVisibility = 1.0f;
        float sceneGridMajorLineBoost = 1.35f;
        float sceneGridAxisEmphasis = 1.25f;

        float sceneLightDirection[3] = { 0.0f, -1.0f, 0.0f };
        float sceneLightIntensity = 1.0f;

        float sceneLightColor[3] = { 1.0f, 1.0f, 1.0f };
        float sceneAmbientIntensity = 0.12f;

        float sceneShadowViewProjection[16]{};
        float sceneShadowParams[4]{};
        float scenePostProcessParams[4]{};
        float sceneDebugParams[4]{};

        uint32_t sceneInstanceOffset = 0;
        uint32_t scenePadU32[3]{};

        float sceneReserved[4]{};
    };

    static_assert(sizeof(SceneCB) == 512, "SceneCB v2 must be exactly 512 bytes");

    static constexpr UINT kSceneCbStride = Align256(sizeof(SceneCB));
    static constexpr UINT kMaxSceneObjects = 64;

    struct SceneObject
    {
        DirectX::XMFLOAT3 Position{ 0.0f, 0.0f, 0.0f };
        DirectX::XMFLOAT3 Rotation{ 0.0f, 0.0f, 0.0f };
        DirectX::XMFLOAT3 Scale{ 1.0f, 1.0f, 1.0f };
    };

    static std::vector<SceneObject> g_sceneObjects;
    static bool g_loggedPhase45 = false;

    enum class GridPlane : uint8_t
    {
        XZ,
        XY,
        YZ
    };

    static GridPlane g_CurrentGridPlane = GridPlane::XZ;
    static float g_CurrentGridPlaneOffset = -0.01f;

    struct SceneDrawResources
    {
        ComPtr<ID3D12RootSignature> rootSig;

        ComPtr<ID3D12PipelineState> pso;
        ComPtr<ID3D12PipelineState> skyboxPso;
        ComPtr<ID3D12PipelineState> skyboxCubemapPso;

        // Grid pass (separate PSO + VB)
        ComPtr<ID3D12PipelineState> gridPso;
        ComPtr<ID3D12Resource> gridVb;
        D3D12_VERTEX_BUFFER_VIEW gridVbv{};
        UINT gridVbCapacityBytes = 0;

        ComPtr<ID3D12Resource> cb;
        SceneCB cbData{};
        void* cbCpu = nullptr;

        bool initFailed = false;
        bool initLogged = false;
    };

    // Resolves the configured skybox to a cached 2D or cubemap Texture pointer.
    static void RefreshSceneSkyboxTexture()
    {
        g_SceneSkyboxTexture = nullptr;
        g_SceneSkyboxCubemapTexture = nullptr;
        if (!g_SceneSkyboxSettings.enabled)
            return;

        if (g_SceneSkyboxSettings.useCubemap)
        {
            g_SceneSkyboxCubemapTexture = TextureManager::GetInstance().LoadCubemap(g_SceneSkyboxSettings.cubemapFacePaths);
            if (g_SceneSkyboxCubemapTexture)
                return;
        }

        if (g_SceneSkyboxSettings.texturePath.empty())
        {
            g_SceneSkyboxTexture = TextureManager::GetInstance().GetBuiltInSkyTexture(g_SceneSkyboxSettings.builtInPreset);
            return;
        }

        g_SceneSkyboxTexture = TextureManager::GetInstance().LoadTexture(g_SceneSkyboxSettings.texturePath);
        if (!g_SceneSkyboxTexture)
            g_SceneSkyboxTexture = TextureManager::GetInstance().GetDefaultSkyTexture();
    }

    static SceneDrawResources g_scene;
    static bool g_loggedInvalidCtx = false;
    static bool g_loggedMissingCamera = false;
    static SceneGridSettings g_SceneGridSettings{};
    static bool g_GridGeometryDirty = true;

    static void FillIdentity(float (&m)[16])
    {
        for (int i = 0; i < 16; ++i) m[i] = 0.0f;
        m[0] = 1.0f; m[5] = 1.0f; m[10] = 1.0f; m[15] = 1.0f;
    }

    static D3D12_HEAP_PROPERTIES MakeHeapProps(D3D12_HEAP_TYPE type)
    {
        D3D12_HEAP_PROPERTIES p{};
        p.Type = type;
        p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        p.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        p.CreationNodeMask = 1;
        p.VisibleNodeMask = 1;
        return p;
    }

    static D3D12_RESOURCE_DESC MakeBufferDesc(UINT64 size)
    {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Alignment = 0;
        d.Width = size;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.SampleDesc.Count = 1;
        d.SampleDesc.Quality = 0;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        return d;
    }

    // Builds line-list vertices for the selected grid plane and axis styling.
    static std::vector<VertexPC> BuildGridVertices(const SceneGridSettings& settings, GridPlane plane, float planeOffset)
    {
        const int divisions = (std::clamp)(settings.divisions, 2, 200);
        const float extent = (std::max)(settings.extent, 1.0f);
        const float half = extent;
        const float step = (extent * 2.0f) / (float)divisions;

        std::vector<VertexPC> verts;
        verts.reserve((size_t)(divisions + 1) * 4);

        auto push = [&](float x, float y, float z, float r, float g, float b, float a)
        {
            VertexPC v{};
            v.Position = { x, y, z };
            v.Color = { r, g, b, a };
            verts.push_back(v);
        };

        for (int i = 0; i <= divisions; ++i)
        {
            const float t = -half + (float)i * step;

            if (i == divisions / 2)
            {
                switch (plane)
                {
                case GridPlane::XY:
                    push(-half, t, planeOffset, 0.95f, 0.25f, 0.25f, 1.0f);
                    push(+half, t, planeOffset, 0.95f, 0.25f, 0.25f, 1.0f);
                    push(t, -half, planeOffset, 0.25f, 0.85f, 0.35f, 1.0f);
                    push(t, +half, planeOffset, 0.25f, 0.85f, 0.35f, 1.0f);
                    break;
                case GridPlane::YZ:
                    push(planeOffset, -half, t, 0.25f, 0.85f, 0.35f, 1.0f);
                    push(planeOffset, +half, t, 0.25f, 0.85f, 0.35f, 1.0f);
                    push(planeOffset, t, -half, 0.25f, 0.45f, 0.95f, 1.0f);
                    push(planeOffset, t, +half, 0.25f, 0.45f, 0.95f, 1.0f);
                    break;
                case GridPlane::XZ:
                default:
                    push(-half, planeOffset, t, 0.95f, 0.25f, 0.25f, 1.0f);
                    push(+half, planeOffset, t, 0.95f, 0.25f, 0.25f, 1.0f);
                    push(t, planeOffset, -half, 0.25f, 0.45f, 0.95f, 1.0f);
                    push(t, planeOffset, +half, 0.25f, 0.45f, 0.95f, 1.0f);
                    break;
                }
            }
            else
            {
                const float c = 0.40f;
                const float a = 0.80f;
                switch (plane)
                {
                case GridPlane::XY:
                    push(-half, t, planeOffset, c, c, c, a);
                    push(+half, t, planeOffset, c, c, c, a);
                    push(t, -half, planeOffset, c, c, c, a);
                    push(t, +half, planeOffset, c, c, c, a);
                    break;
                case GridPlane::YZ:
                    push(planeOffset, -half, t, c, c, c, a);
                    push(planeOffset, +half, t, c, c, c, a);
                    push(planeOffset, t, -half, c, c, c, a);
                    push(planeOffset, t, +half, c, c, c, a);
                    break;
                case GridPlane::XZ:
                default:
                    push(-half, planeOffset, t, c, c, c, a);
                    push(+half, planeOffset, t, c, c, c, a);
                    push(t, planeOffset, -half, c, c, c, a);
                    push(t, planeOffset, +half, c, c, c, a);
                    break;
                }
            }
        }

        return verts;
    }

    static void ResolveGridPlaneFromSceneCamera(GridPlane& outPlane, float& outPlaneOffset)
    {
        outPlane = GridPlane::XZ;
        outPlaneOffset = -0.01f;

        SceneCamera& sceneCamera = Graphics::GetInstance().GetSceneCamera();
        if (sceneCamera.GetProjectionMode() != SceneCamera::ProjectionMode::Orthographic)
            return;

        const DirectX::XMFLOAT3 forward = sceneCamera.GetForward();
        const float absX = fabsf(forward.x);
        const float absY = fabsf(forward.y);
        const float absZ = fabsf(forward.z);

        if (absY >= absX && absY >= absZ)
        {
            outPlane = GridPlane::XZ;
            outPlaneOffset = (forward.y >= 0.0f) ? 0.01f : -0.01f;
        }
        else if (absZ >= absX && absZ >= absY)
        {
            outPlane = GridPlane::XY;
            outPlaneOffset = (forward.z >= 0.0f) ? 0.01f : -0.01f;
        }
        else
        {
            outPlane = GridPlane::YZ;
            outPlaneOffset = (forward.x >= 0.0f) ? 0.01f : -0.01f;
        }
    }

    // Rebuilds and uploads the grid vertex buffer when settings or view plane change.
    static void UpdateGridGeometry(ID3D12Device* device)
    {
        GridPlane desiredPlane = GridPlane::XZ;
        float desiredPlaneOffset = -0.01f;
        ResolveGridPlaneFromSceneCamera(desiredPlane, desiredPlaneOffset);
        if (desiredPlane != g_CurrentGridPlane || fabsf(desiredPlaneOffset - g_CurrentGridPlaneOffset) > 1e-4f)
        {
            g_CurrentGridPlane = desiredPlane;
            g_CurrentGridPlaneOffset = desiredPlaneOffset;
            g_GridGeometryDirty = true;
        }

        if (!device || (!g_GridGeometryDirty && g_scene.gridVb))
            return;

        const std::vector<VertexPC> verts = BuildGridVertices(g_SceneGridSettings, g_CurrentGridPlane, g_CurrentGridPlaneOffset);
        const UINT vbSize = (UINT)(sizeof(VertexPC) * verts.size());

        if (!g_scene.gridVb || vbSize > g_scene.gridVbCapacityBytes)
        {
            const D3D12_HEAP_PROPERTIES heapProps = MakeHeapProps(D3D12_HEAP_TYPE_UPLOAD);
            const D3D12_RESOURCE_DESC bufDesc = MakeBufferDesc((std::max)(vbSize, 1u));

            g_scene.gridVb.Reset();
            const HRESULT hrVB = device->CreateCommittedResource(
                &heapProps,
                D3D12_HEAP_FLAG_NONE,
                &bufDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr,
                IID_PPV_ARGS(&g_scene.gridVb));

            if (FAILED(hrVB) || !g_scene.gridVb)
            {
                g_scene.initFailed = true;
                Logger::Log(LogLevel::Error, "CreateCommittedResource(GridVB) failed", "[Scene]");
                return;
            }

            g_scene.gridVbCapacityBytes = vbSize;
        }

        void* mapped = nullptr;
        const HRESULT hrMap = g_scene.gridVb->Map(0, nullptr, &mapped);
        if (FAILED(hrMap) || !mapped)
        {
            g_scene.initFailed = true;
            Logger::Log(LogLevel::Error, "GridVB Map failed", "[Scene]");
            return;
        }
        if (vbSize > 0)
            std::memcpy(mapped, verts.data(), vbSize);
        g_scene.gridVb->Unmap(0, nullptr);

        g_scene.gridVbv.BufferLocation = g_scene.gridVb->GetGPUVirtualAddress();
        g_scene.gridVbv.SizeInBytes = vbSize;
        g_scene.gridVbv.StrideInBytes = sizeof(VertexPC);
        g_GridGeometryDirty = false;
    }

    static void EnsureSceneObjectsInitialized()
    {
        // Legacy path retained for now; instance list is the new draw source-of-truth.
        if (!g_sceneObjects.empty())
            return;

        g_sceneObjects.push_back(SceneObject{ {0.0f, 0.5f, 0.0f}, {0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f} });
        g_sceneObjects.push_back(SceneObject{ {3.0f, 0.5f, 3.0f}, {0.0f, 0.0f, 0.0f}, {2.0f, 1.0f, 1.0f} });
    }

    static void EnsureTestSceneMaterial()
    {
        MaterialManager& materials = MaterialManager::GetInstance();
        Material* material = materials.GetMaterial(kSceneTestMaterialName);
        if (!material)
            material = materials.CreateMaterial(kSceneTestMaterialName);

        if (!material)
            return;

        if (!material->albedo)
        {
            Texture* texture = TextureManager::GetInstance().LoadTexture(kSceneTestTexturePath);
            if (texture)
                materials.SetAlbedoTexture(material, texture);
        }

        if (!g_loggedTestMaterialApplied && material->albedo)
        {
            g_loggedTestMaterialApplied = true;
            Logger::Log(LogLevel::Info, "Test material applied to scene", "Material");
        }
    }

    // Lazily creates scene root signatures, shaders, PSOs, and grid resources.
    // Resource creation is intentionally outside Scene::Render's command phase.
    static void EnsureSceneResources(ID3D12Device* device)
    {
        Graphics::GetInstance().AssertNotInRender("EnsureSceneResources()");

#ifndef NDEBUG
        LogVertexPCLayoutOnce();
#endif

        if (!device)
            return;

        if (g_scene.initFailed)
            return;

        // Core resources for this pass.
        if (g_scene.rootSig && g_scene.pso && g_scene.skyboxPso && g_scene.skyboxCubemapPso && g_scene.gridPso && g_scene.gridVb)
            return;

        if (!g_scene.initLogged)
        {
            Logger::Log(LogLevel::Info, "Phase 4A: creating minimal scene draw resources (consume engine mesh)", "[Scene]");
            g_scene.initLogged = true;
        }

        // ---------------------------
        // Root Signature (b0 + SRV t0 + b1 + SRV t1/t2/t3/t4)
        // ---------------------------
        if (!g_scene.rootSig)
        {
            CD3DX12_DESCRIPTOR_RANGE srvRanges[5]{};
            srvRanges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0); // t0
            srvRanges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1); // t1
            srvRanges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2); // t2
            srvRanges[3].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3); // t3
            srvRanges[4].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 4); // t4

            CD3DX12_ROOT_PARAMETER params[7]{};
            params[Graphics::SceneRootParamSceneCB].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_ALL); // b0
            params[Graphics::SceneRootParamInstanceSRV].InitAsDescriptorTable(1, &srvRanges[0], D3D12_SHADER_VISIBILITY_VERTEX); // t0
            params[Graphics::SceneRootParamMaterialCB].InitAsConstantBufferView(1, 0, D3D12_SHADER_VISIBILITY_PIXEL); // b1
            params[Graphics::SceneRootParamMaterialAlbedoSRV].InitAsDescriptorTable(1, &srvRanges[1], D3D12_SHADER_VISIBILITY_PIXEL); // t1
            params[Graphics::SceneRootParamMaterialNormalSRV].InitAsDescriptorTable(1, &srvRanges[2], D3D12_SHADER_VISIBILITY_PIXEL); // t2
            params[Graphics::SceneRootParamMaterialMetallicSRV].InitAsDescriptorTable(1, &srvRanges[3], D3D12_SHADER_VISIBILITY_PIXEL); // t3
            params[Graphics::SceneRootParamMaterialRoughnessSRV].InitAsDescriptorTable(1, &srvRanges[4], D3D12_SHADER_VISIBILITY_PIXEL); // t4

            CD3DX12_STATIC_SAMPLER_DESC samplerDesc(
                0,
                D3D12_FILTER_MIN_MAG_MIP_LINEAR,
                D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                0.0f,
                16,
                D3D12_COMPARISON_FUNC_ALWAYS,
                D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE,
                0.0f,
                D3D12_FLOAT32_MAX,
                D3D12_SHADER_VISIBILITY_PIXEL);

            CD3DX12_ROOT_SIGNATURE_DESC rsDesc{};
            rsDesc.Init(
                _countof(params), params,
                1, &samplerDesc,
                D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS);

            ComPtr<ID3DBlob> sigBlob;
            ComPtr<ID3DBlob> errBlob;
            const HRESULT hrSer = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
            if (FAILED(hrSer) || !sigBlob)
            {
                g_scene.initFailed = true;
                Logger::Log(LogLevel::Error, "D3D12SerializeRootSignature failed", "[Scene]");
                return;
            }

            const HRESULT hrRS = device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&g_scene.rootSig));
            if (FAILED(hrRS) || !g_scene.rootSig)
            {
                g_scene.initFailed = true;
                Logger::Log(LogLevel::Error, "CreateRootSignature failed", "[Scene]");
                return;
            }
        }

        if (!g_scene.skyboxPso)
        {
            ComPtr<ID3DBlob> skyboxVs;
            ComPtr<ID3DBlob> skyboxPs;
            try
            {
                skyboxVs = CompileShaderFromRelativeFile(L"shaders\\skybox_vs.hlsl", "main", "vs_5_1");
                skyboxPs = CompileShaderFromRelativeFile(L"shaders\\skybox_ps.hlsl", "main", "ps_5_1");
            }
            catch (const std::exception& e)
            {
                g_scene.initFailed = true;
                Logger::Log(LogLevel::Error, std::string("skybox shader compile failed: ") + e.what(), "[Scene]");
                return;
            }

            D3D12_BLEND_DESC blend{};
            blend.AlphaToCoverageEnable = FALSE;
            blend.IndependentBlendEnable = FALSE;
            auto& rt = blend.RenderTarget[0];
            rt.BlendEnable = FALSE;
            rt.LogicOpEnable = FALSE;
            rt.SrcBlend = D3D12_BLEND_ONE;
            rt.DestBlend = D3D12_BLEND_ZERO;
            rt.BlendOp = D3D12_BLEND_OP_ADD;
            rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlendAlpha = D3D12_BLEND_ZERO;
            rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            rt.LogicOp = D3D12_LOGIC_OP_NOOP;
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

            D3D12_RASTERIZER_DESC rast{};
            rast.FillMode = D3D12_FILL_MODE_SOLID;
            rast.CullMode = D3D12_CULL_MODE_NONE;
            rast.DepthClipEnable = TRUE;

            D3D12_DEPTH_STENCIL_DESC ds{};
            ds.DepthEnable = FALSE;
            ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            ds.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            ds.StencilEnable = FALSE;

            D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = g_scene.rootSig.Get();
            psoDesc.VS = { skyboxVs->GetBufferPointer(), skyboxVs->GetBufferSize() };
            psoDesc.PS = { skyboxPs->GetBufferPointer(), skyboxPs->GetBufferSize() };
            psoDesc.BlendState = blend;
            psoDesc.SampleMask = UINT_MAX;
            psoDesc.RasterizerState = rast;
            psoDesc.DepthStencilState = ds;
            psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            psoDesc.NumRenderTargets = 1;
            psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            psoDesc.SampleDesc.Count = 1;
            psoDesc.SampleDesc.Quality = 0;
            psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;

            const HRESULT hrPSO = device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&g_scene.skyboxPso));
            if (FAILED(hrPSO) || !g_scene.skyboxPso)
            {
                g_scene.initFailed = true;
                Logger::Log(LogLevel::Error, "CreateGraphicsPipelineState(skybox) failed", "[Scene]");
                return;
            }
        }

        if (!g_scene.skyboxCubemapPso)
        {
            ComPtr<ID3DBlob> skyboxVs;
            ComPtr<ID3DBlob> skyboxPs;
            try
            {
                skyboxVs = CompileShaderFromRelativeFile(L"shaders\\skybox_vs.hlsl", "main", "vs_5_1");
                skyboxPs = CompileShaderFromRelativeFile(L"shaders\\skybox_cube_ps.hlsl", "main", "ps_5_1");
            }
            catch (const std::exception& e)
            {
                g_scene.initFailed = true;
                Logger::Log(LogLevel::Error, std::string("skybox cubemap shader compile failed: ") + e.what(), "[Scene]");
                return;
            }

            D3D12_BLEND_DESC blend{};
            blend.AlphaToCoverageEnable = FALSE;
            blend.IndependentBlendEnable = FALSE;
            auto& rt = blend.RenderTarget[0];
            rt.BlendEnable = FALSE;
            rt.LogicOpEnable = FALSE;
            rt.SrcBlend = D3D12_BLEND_ONE;
            rt.DestBlend = D3D12_BLEND_ZERO;
            rt.BlendOp = D3D12_BLEND_OP_ADD;
            rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlendAlpha = D3D12_BLEND_ZERO;
            rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            rt.LogicOp = D3D12_LOGIC_OP_NOOP;
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

            D3D12_RASTERIZER_DESC rast{};
            rast.FillMode = D3D12_FILL_MODE_SOLID;
            rast.CullMode = D3D12_CULL_MODE_NONE;
            rast.DepthClipEnable = TRUE;

            D3D12_DEPTH_STENCIL_DESC ds{};
            ds.DepthEnable = FALSE;
            ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            ds.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            ds.StencilEnable = FALSE;

            D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = g_scene.rootSig.Get();
            psoDesc.VS = { skyboxVs->GetBufferPointer(), skyboxVs->GetBufferSize() };
            psoDesc.PS = { skyboxPs->GetBufferPointer(), skyboxPs->GetBufferSize() };
            psoDesc.BlendState = blend;
            psoDesc.SampleMask = UINT_MAX;
            psoDesc.RasterizerState = rast;
            psoDesc.DepthStencilState = ds;
            psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            psoDesc.NumRenderTargets = 1;
            psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            psoDesc.SampleDesc.Count = 1;
            psoDesc.SampleDesc.Quality = 0;
            psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;

            const HRESULT hrPSO = device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&g_scene.skyboxCubemapPso));
            if (FAILED(hrPSO) || !g_scene.skyboxCubemapPso)
            {
                g_scene.initFailed = true;
                Logger::Log(LogLevel::Error, "CreateGraphicsPipelineState(skybox cubemap) failed", "[Scene]");
                return;
            }
        }

        // ---------------------------
        // Root Signature (b0 + SRV t0 + b1 + SRV t1/t2/t3/t4)
        // ---------------------------
        if (!g_scene.rootSig)
        {
            CD3DX12_DESCRIPTOR_RANGE srvRanges[5]{};
            srvRanges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0); // t0
            srvRanges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1); // t1
            srvRanges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2); // t2
            srvRanges[3].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3); // t3
            srvRanges[4].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 4); // t4

            CD3DX12_ROOT_PARAMETER params[7]{};
            params[Graphics::SceneRootParamSceneCB].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_ALL); // b0
            params[Graphics::SceneRootParamInstanceSRV].InitAsDescriptorTable(1, &srvRanges[0], D3D12_SHADER_VISIBILITY_VERTEX); // t0
            params[Graphics::SceneRootParamMaterialCB].InitAsConstantBufferView(1, 0, D3D12_SHADER_VISIBILITY_PIXEL); // b1
            params[Graphics::SceneRootParamMaterialAlbedoSRV].InitAsDescriptorTable(1, &srvRanges[1], D3D12_SHADER_VISIBILITY_PIXEL); // t1
            params[Graphics::SceneRootParamMaterialNormalSRV].InitAsDescriptorTable(1, &srvRanges[2], D3D12_SHADER_VISIBILITY_PIXEL); // t2
            params[Graphics::SceneRootParamMaterialMetallicSRV].InitAsDescriptorTable(1, &srvRanges[3], D3D12_SHADER_VISIBILITY_PIXEL); // t3
            params[Graphics::SceneRootParamMaterialRoughnessSRV].InitAsDescriptorTable(1, &srvRanges[4], D3D12_SHADER_VISIBILITY_PIXEL); // t4

            CD3DX12_STATIC_SAMPLER_DESC samplerDesc(
                0,
                D3D12_FILTER_MIN_MAG_MIP_LINEAR,
                D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                0.0f,
                16,
                D3D12_COMPARISON_FUNC_ALWAYS,
                D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE,
                0.0f,
                D3D12_FLOAT32_MAX,
                D3D12_SHADER_VISIBILITY_PIXEL);

            CD3DX12_ROOT_SIGNATURE_DESC rsDesc{};
            rsDesc.Init(
                _countof(params), params,
                1, &samplerDesc,
                D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS);

            ComPtr<ID3DBlob> sigBlob;
            ComPtr<ID3DBlob> errBlob;
            const HRESULT hrSer = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob);
            if (FAILED(hrSer) || !sigBlob)
            {
                g_scene.initFailed = true;
                Logger::Log(LogLevel::Error, "D3D12SerializeRootSignature failed", "[Scene]");
                return;
            }

            const HRESULT hrRS = device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&g_scene.rootSig));
            if (FAILED(hrRS) || !g_scene.rootSig)
            {
                g_scene.initFailed = true;
                Logger::Log(LogLevel::Error, "CreateRootSignature failed", "[Scene]");
                return;
            }
        }

        // ---------------------------
        // Shaders
        // ---------------------------
        ComPtr<ID3DBlob> vs;
        ComPtr<ID3DBlob> ps;
        try
        {
            vs = CompileShaderFromRelativeFile(L"shaders\\scene_triangle_vs.hlsl", "main", "vs_5_1");
            ps = CompileShaderFromRelativeFile(L"shaders\\scene_triangle_ps.hlsl", "main", "ps_5_1");
        }
        catch (const std::exception& e)
        {
            g_scene.initFailed = true;
            Logger::Log(LogLevel::Error, std::string("shader compile failed: ") + e.what(), "[Scene]");
            return;
        }

        // ---------------------------
        // PSO (opaque, depth enabled)
        // ---------------------------
        if (!g_scene.pso)
        {
            D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
                { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, (UINT)offsetof(VertexPC, Position), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
                { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, (UINT)offsetof(VertexPC, Color), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
                { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, (UINT)offsetof(VertexPC, Normal), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
                { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, (UINT)offsetof(VertexPC, UV), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            };

            D3D12_BLEND_DESC blend{};
            blend.AlphaToCoverageEnable = FALSE;
            blend.IndependentBlendEnable = FALSE;
            {
                auto& rt = blend.RenderTarget[0];
                rt.BlendEnable = FALSE;
                rt.LogicOpEnable = FALSE;
                rt.SrcBlend = D3D12_BLEND_ONE;
                rt.DestBlend = D3D12_BLEND_ZERO;
                rt.BlendOp = D3D12_BLEND_OP_ADD;
                rt.SrcBlendAlpha = D3D12_BLEND_ONE;
                rt.DestBlendAlpha = D3D12_BLEND_ZERO;
                rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                rt.LogicOp = D3D12_LOGIC_OP_NOOP;
                rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            }

            D3D12_RASTERIZER_DESC rast{};
            rast.FillMode = D3D12_FILL_MODE_SOLID;
            rast.CullMode = D3D12_CULL_MODE_BACK;
            rast.FrontCounterClockwise = FALSE;
            rast.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
            rast.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
            rast.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
            rast.DepthClipEnable = TRUE;

            D3D12_DEPTH_STENCIL_DESC ds{};
            ds.DepthEnable = TRUE;
            ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            ds.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
            ds.StencilEnable = FALSE;

            D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = g_scene.rootSig.Get();
            psoDesc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
            psoDesc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
            psoDesc.BlendState = blend;
            psoDesc.SampleMask = UINT_MAX;
            psoDesc.RasterizerState = rast;
            psoDesc.DepthStencilState = ds;
            psoDesc.InputLayout = { inputLayout, _countof(inputLayout) };
            psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            psoDesc.NumRenderTargets = 1;
            psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            psoDesc.SampleDesc.Count = 1;
            psoDesc.SampleDesc.Quality = 0;
            psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;

            const HRESULT hrPSO = device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&g_scene.pso));
            if (FAILED(hrPSO) || !g_scene.pso)
            {
                g_scene.initFailed = true;
                Logger::Log(LogLevel::Error, "CreateGraphicsPipelineState failed", "[Scene]");
                return;
            }
        }

        // ---------------------------
        // Constant Buffer (scene-owned) removed.
        // CB data is uploaded via `Graphics::AllocateFrameCB()` per-frame.
        // ---------------------------
        if (!g_scene.cbData.sceneViewProjection[0])
        {
            g_scene.cbData = {};
            FillIdentity(g_scene.cbData.sceneView);
            FillIdentity(g_scene.cbData.sceneProjection);
            FillIdentity(g_scene.cbData.sceneViewProjection);
            FillIdentity(g_scene.cbData.sceneInvViewProjection);
            FillIdentity(g_scene.cbData.sceneShadowViewProjection);
            g_scene.cbData.sceneGridFadeDistance = g_SceneGridSettings.fadeDistance;
            g_scene.cbData.sceneGridVisibility = g_SceneGridSettings.visibility;
            g_scene.cbData.sceneGridMajorLineBoost = g_SceneGridSettings.majorLineBoost;
            g_scene.cbData.sceneGridAxisEmphasis = g_SceneGridSettings.axisEmphasis;
            g_scene.cbData.sceneRenderScale = 1.0f;

            const Graphics::DirectionalLight& light = Graphics::GetInstance().GetDirectionalLight();
            using namespace DirectX;
            XMFLOAT3 lightDir = light.direction;
            if (fabsf(lightDir.x) < 1e-4f && fabsf(lightDir.y) < 1e-4f && fabsf(lightDir.z) < 1e-4f)
                lightDir = { 0.5f, -1.0f, 0.3f };
            const XMVECTOR lightDirVec = XMVector3Normalize(XMLoadFloat3(&lightDir));
            XMStoreFloat3(&lightDir, lightDirVec);

            g_scene.cbData.sceneLightDirection[0] = lightDir.x;
            g_scene.cbData.sceneLightDirection[1] = lightDir.y;
            g_scene.cbData.sceneLightDirection[2] = lightDir.z;
            g_scene.cbData.sceneLightIntensity = light.intensity;
            g_scene.cbData.sceneLightColor[0] = light.color.x;
            g_scene.cbData.sceneLightColor[1] = light.color.y;
            g_scene.cbData.sceneLightColor[2] = light.color.z;
        const float skyTintAverage = (g_SceneSkyboxSettings.tint.x + g_SceneSkyboxSettings.tint.y + g_SceneSkyboxSettings.tint.z) / 3.0f;
        const float skyAmbientBoost = (g_SceneSkyboxSettings.enabled ? g_SceneSkyboxSettings.intensity * 0.08f * skyTintAverage : 0.0f);
        g_scene.cbData.sceneAmbientIntensity = light.ambient + skyAmbientBoost;
        g_scene.cbData.sceneShadowParams[0] = DirectX::XMConvertToRadians(g_SceneSkyboxSettings.rotationDegrees);
        g_scene.cbData.sceneShadowParams[1] = DirectX::XMConvertToRadians(g_SceneSkyboxSettings.verticalRotationDegrees);
        g_scene.cbData.sceneShadowParams[2] = g_SceneSkyboxSettings.horizonOffset;
        g_scene.cbData.sceneShadowParams[3] = g_SceneSkyboxSettings.exposure;
        g_scene.cbData.sceneReserved[0] = g_SceneSkyboxSettings.tint.x;
        g_scene.cbData.sceneReserved[1] = g_SceneSkyboxSettings.tint.y;
        g_scene.cbData.sceneReserved[2] = g_SceneSkyboxSettings.tint.z;
        g_scene.cbData.sceneReserved[3] = g_SceneSkyboxSettings.intensity;
        }

        // ---------------------------
        // Grid pass resources (separate PSO + VB)
        // ---------------------------
        if (!g_scene.gridPso)
        {
            ComPtr<ID3DBlob> gvs;
            ComPtr<ID3DBlob> gps;
            try
            {
                gvs = CompileShaderFromRelativeFile(L"shaders\\scene_grid_vs.hlsl", "main", "vs_5_1");
                gps = CompileShaderFromRelativeFile(L"shaders\\scene_grid_ps.hlsl", "main", "ps_5_1");
            }
            catch (const std::exception& e)
            {
                g_scene.initFailed = true;
                Logger::Log(LogLevel::Error, std::string("grid shader compile failed: ") + e.what(), "[Scene]");
                return;
            }

            D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
                { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, (UINT)offsetof(VertexPC, Position), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
                { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, (UINT)offsetof(VertexPC, Color), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            };

            D3D12_BLEND_DESC blend{};
            blend.AlphaToCoverageEnable = FALSE;
            blend.IndependentBlendEnable = FALSE;
            {
                auto& rt = blend.RenderTarget[0];
                rt.BlendEnable = TRUE;
                rt.LogicOpEnable = FALSE;
                rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
                rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
                rt.BlendOp = D3D12_BLEND_OP_ADD;
                rt.SrcBlendAlpha = D3D12_BLEND_ONE;
                rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
                rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                rt.LogicOp = D3D12_LOGIC_OP_NOOP;
                rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            }

            D3D12_RASTERIZER_DESC rast{};
            rast.FillMode = D3D12_FILL_MODE_SOLID;
            rast.CullMode = D3D12_CULL_MODE_NONE;
            rast.DepthClipEnable = TRUE;

            D3D12_DEPTH_STENCIL_DESC ds{};
            ds.DepthEnable = TRUE;
            ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            ds.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
            ds.StencilEnable = FALSE;

            D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = g_scene.rootSig.Get();
            psoDesc.VS = { gvs->GetBufferPointer(), gvs->GetBufferSize() };
            psoDesc.PS = { gps->GetBufferPointer(), gps->GetBufferSize() };
            psoDesc.BlendState = blend;
            psoDesc.SampleMask = UINT_MAX;
            psoDesc.RasterizerState = rast;
            psoDesc.DepthStencilState = ds;
            psoDesc.InputLayout = { inputLayout, _countof(inputLayout) };
            psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
            psoDesc.NumRenderTargets = 1;
            psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            psoDesc.SampleDesc.Count = 1;
            psoDesc.SampleDesc.Quality = 0;
            psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;

            const HRESULT hrPSO = device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&g_scene.gridPso));
            if (FAILED(hrPSO) || !g_scene.gridPso)
            {
                g_scene.initFailed = true;
                Logger::Log(LogLevel::Error, "CreateGraphicsPipelineState(grid) failed", "[Scene]");
                return;
            }
        }

        UpdateGridGeometry(device);
        RefreshSceneSkyboxTexture();
    }

    // Parses the project's compact scene/prefab JSON representation into one instance. Prefab records
    // omit runtime scene IDs and parents, while scene and multi-instance records require them.
    static bool ParseSceneInstanceFromJson(const std::string& content, SceneInstance& outInstance, bool readIdAndParent)
    {
        auto readNumber = [&](const std::string& key, float& outValue) -> bool
        {
            const size_t keyPos = content.find(key);
            if (keyPos == std::string::npos) return false;
            const size_t colon = content.find(':', keyPos);
            if (colon == std::string::npos) return false;
            const size_t begin = content.find_first_of("-0123456789", colon);
            if (begin == std::string::npos) return false;
            const size_t end = content.find_first_not_of("-+.0123456789eE", begin);
            try
            {
                outValue = std::stof(content.substr(begin, end - begin));
            }
            catch (...)
            {
                return false;
            }
            return true;
        };
        auto readBool = [&](const std::string& key, bool& outValue) -> bool
        {
            const size_t keyPos = content.find(key);
            if (keyPos == std::string::npos) return false;
            const size_t colon = content.find(':', keyPos);
            if (colon == std::string::npos) return false;
            const size_t begin = content.find_first_not_of(" \t\r\n", colon + 1);
            if (begin == std::string::npos) return false;
            if (content.compare(begin, 4, "true") == 0) { outValue = true; return true; }
            if (content.compare(begin, 5, "false") == 0) { outValue = false; return true; }
            return false;
        };
        auto readString = [&](const std::string& key, std::string& outValue) -> bool
        {
            const size_t keyPos = content.find(key);
            if (keyPos == std::string::npos) return false;
            const size_t colon = content.find(':', keyPos);
            const size_t begin = content.find('"', colon + 1);
            if (colon == std::string::npos || begin == std::string::npos) return false;
            size_t end = begin + 1;
            while ((end = content.find('"', end)) != std::string::npos)
            {
                if (content[end - 1] != '\\')
                    break;
                ++end;
            }
            if (end == std::string::npos) return false;
            outValue = UnescapeJsonString(content.substr(begin + 1, end - begin - 1));
            return true;
        };
        auto readVector3 = [&](const std::string& key, DirectX::XMFLOAT3& outValue) -> bool
        {
            const size_t keyPos = content.find(key);
            if (keyPos == std::string::npos) return false;
            const size_t open = content.find('[', keyPos);
            const size_t close = content.find(']', open);
            if (open == std::string::npos || close == std::string::npos) return false;
            std::string values = content.substr(open + 1, close - open - 1);
            std::replace(values.begin(), values.end(), ',', ' ');
            std::istringstream stream(values);
            stream >> outValue.x >> outValue.y >> outValue.z;
            return !stream.fail();
        };
        auto readVector4 = [&](const std::string& key, DirectX::XMFLOAT4& outValue) -> bool
        {
            const size_t keyPos = content.find(key);
            if (keyPos == std::string::npos) return false;
            const size_t open = content.find('[', keyPos);
            const size_t close = content.find(']', open);
            if (open == std::string::npos || close == std::string::npos) return false;
            std::string values = content.substr(open + 1, close - open - 1);
            std::replace(values.begin(), values.end(), ',', ' ');
            std::istringstream stream(values);
            stream >> outValue.x >> outValue.y >> outValue.z >> outValue.w;
            return !stream.fail();
        };

        float idValue = 0.0f;
        float parentValue = 0.0f;
        float prefabLocalIdValue = 0.0f;
        float materialValue = 0.0f;
        float primitiveValue = 0.0f;
        float vaultTypeValue = 0.0f;
        if (readIdAndParent && !readNumber("\"id\"", idValue))
            return false;
        if (readIdAndParent)
            readNumber("\"parent\"", parentValue);
        readNumber("\"prefabLocalId\"", prefabLocalIdValue);
        if (!readString("\"name\"", outInstance.name)) return false;
        readString("\"prefabSource\"", outInstance.prefabSourcePath);
        if (!readVector3("\"position\"", outInstance.position)) return false;
        if (!readVector3("\"rotation\"", outInstance.rotation)) return false;
        if (!readVector3("\"scale\"", outInstance.scale)) return false;
        readBool("\"active\"", outInstance.activeSelf);
        if (!readBool("\"visible\"", outInstance.visible)) return false;
        if (!readNumber("\"material\"", materialValue)) return false;
        readNumber("\"primitive\"", primitiveValue);
        readNumber("\"vaultType\"", vaultTypeValue);
        readBool("\"cameraEnabled\"", outInstance.camera.enabled);
        readBool("\"cameraMain\"", outInstance.camera.isMain);
        readNumber("\"cameraFovY\"", outInstance.camera.fovY);
        readNumber("\"cameraNearClip\"", outInstance.camera.nearClip);
        readNumber("\"cameraFarClip\"", outInstance.camera.farClip);
        readBool("\"worldLabelEnabled\"", outInstance.worldLabel.enabled);
        readString("\"worldLabelText\"", outInstance.worldLabel.text);
        readVector4("\"worldLabelColor\"", outInstance.worldLabel.color);
        readNumber("\"worldLabelScale\"", outInstance.worldLabel.worldScale);
        readVector3("\"worldLabelOffset\"", outInstance.worldLabel.localOffset);
        readBool("\"worldLabelVisible\"", outInstance.worldLabel.visible);
        outInstance.worldLabel.renderingMode = WorldLabelRenderingMode::UseGlobal;
        float worldLabelRenderModeValue = 0.0f;
        if (readNumber("\"worldLabelRenderingMode\"", worldLabelRenderModeValue) && std::isfinite(worldLabelRenderModeValue))
        {
            if (worldLabelRenderModeValue == static_cast<float>(WorldLabelRenderingMode::Raster))
                outInstance.worldLabel.renderingMode = WorldLabelRenderingMode::Raster;
            else if (worldLabelRenderModeValue == static_cast<float>(WorldLabelRenderingMode::Sdf))
                outInstance.worldLabel.renderingMode = WorldLabelRenderingMode::Sdf;
        }

        outInstance.instanceId = static_cast<uint32_t>(idValue);
        outInstance.parentInstanceId = static_cast<uint32_t>(parentValue);
        outInstance.prefabLocalInstanceId = static_cast<uint32_t>(prefabLocalIdValue);
        outInstance.materialIndex = static_cast<int>(materialValue);
        outInstance.primitive = ScenePrimitiveFromValue(static_cast<int>(primitiveValue));
        outInstance.vaultType = static_cast<VaultType>(static_cast<int>(vaultTypeValue));
        return true;
    }

    // Escapes the JSON characters supported by the hand-written serializer.
    static std::string EscapeJsonString(const std::string& value)
    {
        std::string escaped;
        escaped.reserve(value.size());
        for (char c : value)
        {
            switch (c)
            {
            case '\\': escaped += "\\\\"; break;
            case '"': escaped += "\\\""; break;
            case '\n': escaped += "\\n"; break;
            case '\r': escaped += "\\r"; break;
            case '\t': escaped += "\\t"; break;
            default: escaped += c; break;
            }
        }
        return escaped;
    }

    // Reverses EscapeJsonString for strings read from scene and prefab files.
    static std::string UnescapeJsonString(const std::string& value)
    {
        std::string result;
        result.reserve(value.size());
        for (size_t i = 0; i < value.size(); ++i)
        {
            if (value[i] == '\\' && i + 1 < value.size())
            {
                ++i;
                switch (value[i])
                {
                case '\\': result += '\\'; break;
                case '"': result += '"'; break;
                case 'n': result += '\n'; break;
                case 'r': result += '\r'; break;
                case 't': result += '\t'; break;
                default: result += value[i]; break;
                }
            }
            else
            {
                result += value[i];
            }
        }
        return result;
    }

    // Returns a copy with leading and trailing whitespace removed.
    static std::string TrimStringCopy(std::string value)
    {
        const auto isSpace = [](unsigned char c) { return std::isspace(c) != 0; };
        value.erase(value.begin(), std::find_if(value.begin(), value.end(), [&](char c) { return !isSpace(static_cast<unsigned char>(c)); }));
        value.erase(std::find_if(value.rbegin(), value.rend(), [&](char c) { return !isSpace(static_cast<unsigned char>(c)); }).base(), value.end());
        return value;
    }

    // Normalizes an asset category and supplies the on-disk default when it is empty.
    static std::string NormalizePrefabCategory(std::string category)
    {
        category = TrimStringCopy(std::move(category));
        if (category.empty())
            return "General";
        return category;
    }

    // Removes surrounding whitespace from one prefab tag.
    static std::string NormalizePrefabTag(std::string tag)
    {
        return TrimStringCopy(std::move(tag));
    }

    static bool TryReadJsonStringField(const std::string& content, const std::string& key, std::string& outValue);
    static bool TryLoadPrefabAssetText(const std::string& path, std::string& outContent);

    // Trims tags and removes empty or case-insensitive duplicates while preserving first spelling/order.
    static std::vector<std::string> NormalizePrefabTags(const std::vector<std::string>& tags)
    {
        std::vector<std::string> normalized;
        std::unordered_set<std::string> seen;
        for (const std::string& tag : tags)
        {
            std::string cleaned = NormalizePrefabTag(tag);
            if (cleaned.empty())
                continue;

            std::string lowered = cleaned;
            std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c)
            {
                return static_cast<char>(std::tolower(c));
            });
            if (!seen.insert(lowered).second)
                continue;
            normalized.push_back(std::move(cleaned));
        }
        return normalized;
    }

    struct PrefabVariantOverrides
    {
        bool Name = false;
        bool Position = false;
        bool Rotation = false;
        bool Scale = false;
        bool Visible = false;
        bool Material = false;
        bool VaultType = false;
        bool WorldLabelRenderingMode = false;

        bool Any() const
        {
            return Name || Position || Rotation || Scale || Visible || Material || VaultType || WorldLabelRenderingMode;
        }
    };

    struct PrefabVariantInstance
    {
        SceneInstance Instance;
        PrefabVariantOverrides Overrides;
    };

    // Derives a category from an Assets/Prefabs subdirectory, or returns General outside that tree.
    static std::string InferPrefabCategoryFromPath(const std::string& path)
    {
        const std::filesystem::path prefabPath(path);
        const std::filesystem::path prefabRoot = std::filesystem::path("Assets") / "Prefabs";
        std::error_code ec;
        const std::filesystem::path parent = prefabPath.parent_path();
        const std::filesystem::path relativeParent = parent.lexically_relative(prefabRoot);
        const std::string relativeParentString = relativeParent.generic_string();
        if (!relativeParent.empty() && relativeParentString != "." && relativeParentString.find("..") == std::string::npos)
            return NormalizePrefabCategory(relativeParentString);
        return "General";
    }

    // Resolves a relative base-prefab reference against the referencing asset's directory.
    static std::string ResolvePrefabReferencePath(const std::string& sourcePath, const std::string& referencePath)
    {
        if (referencePath.empty())
            return {};

        const std::filesystem::path reference(referencePath);
        if (reference.is_absolute())
            return reference.lexically_normal().string();

        const std::filesystem::path resolved = std::filesystem::path(sourcePath).parent_path() / reference;
        return resolved.lexically_normal().string();
    }

    // Reads and resolves a prefab's optional basePrefab field without loading inherited instances.
    static bool TryReadPrefabBaseReferenceRaw(const std::string& path, std::string& outBasePrefabPath)
    {
        outBasePrefabPath.clear();

        std::string content;
        if (!TryLoadPrefabAssetText(path, content))
            return false;

        std::string parsedBasePrefab;
        if (TryReadJsonStringField(content, "\"basePrefab\"", parsedBasePrefab))
            outBasePrefabPath = ResolvePrefabReferencePath(path, parsedBasePrefab);
        return true;
    }

    // Walks base-prefab references and rejects repeated normalized paths as an inheritance cycle.
    static bool TryCollectPrefabInheritanceChain(const std::string& path, std::string* outCyclePath)
    {
        std::unordered_set<std::string> visited;
        std::string currentPath = std::filesystem::path(path).lexically_normal().string();
        while (!currentPath.empty())
        {
            if (!visited.insert(currentPath).second)
            {
                if (outCyclePath)
                    *outCyclePath = currentPath;
                return false;
            }

            std::string nextBasePath;
            if (!TryReadPrefabBaseReferenceRaw(currentPath, nextBasePath) || nextBasePath.empty())
                return true;
            currentPath = std::filesystem::path(nextBasePath).lexically_normal().string();
        }

        return true;
    }

    // Reads one numeric JSON field using the same lightweight parser used by scene loading.
    static bool TryReadJsonFloatField(const std::string& content, const std::string& key, float& outValue)
    {
        const size_t keyPos = content.find(key);
        if (keyPos == std::string::npos)
            return false;
        const size_t colon = content.find(':', keyPos);
        if (colon == std::string::npos)
            return false;
        const size_t begin = content.find_first_of("-0123456789", colon + 1);
        if (begin == std::string::npos)
            return false;
        const size_t end = content.find_first_not_of("-+.0123456789eE", begin);
        outValue = std::stof(content.substr(begin, end - begin));
        return true;
    }

    // Reads a true/false JSON field and leaves the output unchanged when the field is absent/invalid.
    static bool TryReadJsonBoolField(const std::string& content, const std::string& key, bool& outValue)
    {
        const size_t keyPos = content.find(key);
        if (keyPos == std::string::npos)
            return false;
        const size_t colon = content.find(':', keyPos);
        if (colon == std::string::npos)
            return false;
        const size_t begin = content.find_first_not_of(" \t\r\n", colon + 1);
        if (begin == std::string::npos)
            return false;
        if (content.compare(begin, 4, "true") == 0)
        {
            outValue = true;
            return true;
        }
        if (content.compare(begin, 5, "false") == 0)
        {
            outValue = false;
            return true;
        }
        return false;
    }

    // Reads three comma-separated numeric values from a JSON array field.
    static bool TryReadJsonFloat3ArrayField(const std::string& content, const std::string& key, DirectX::XMFLOAT3& outValue)
    {
        const size_t keyPos = content.find(key);
        if (keyPos == std::string::npos)
            return false;
        const size_t open = content.find('[', keyPos);
        const size_t close = content.find(']', open + 1);
        if (open == std::string::npos || close == std::string::npos)
            return false;

        std::string values = content.substr(open + 1, close - open - 1);
        std::replace(values.begin(), values.end(), ',', ' ');
        std::stringstream stream(values);
        return (stream >> outValue.x >> outValue.y >> outValue.z) ? true : false;
    }

    // Tests a proposed base reference against the complete existing inheritance chain.
    static bool WouldPrefabReferenceCreateCycle(const std::string& prefabPath, const std::string& candidateBasePath, std::string* outCyclePath)
    {
        const std::string normalizedPrefabPath = std::filesystem::path(prefabPath).lexically_normal().string();
        std::string currentPath = std::filesystem::path(candidateBasePath).lexically_normal().string();
        std::unordered_set<std::string> visited;

        while (!currentPath.empty())
        {
            if (currentPath == normalizedPrefabPath)
            {
                if (outCyclePath)
                    *outCyclePath = currentPath;
                return true;
            }
            if (!visited.insert(currentPath).second)
            {
                if (outCyclePath)
                    *outCyclePath = currentPath;
                return true;
            }

            std::string nextBasePath;
            if (!TryReadPrefabBaseReferenceRaw(currentPath, nextBasePath) || nextBasePath.empty())
                return false;
            currentPath = std::filesystem::path(nextBasePath).lexically_normal().string();
        }

        return false;
    }

    // Reads and unescapes one quoted JSON string field.
    static bool TryReadJsonStringField(const std::string& content, const std::string& key, std::string& outValue)
    {
        const size_t keyPos = content.find(key);
        if (keyPos == std::string::npos)
            return false;
        const size_t colon = content.find(':', keyPos);
        if (colon == std::string::npos)
            return false;
        const size_t begin = content.find('"', colon + 1);
        if (begin == std::string::npos)
            return false;
        size_t end = begin + 1;
        while ((end = content.find('"', end)) != std::string::npos)
        {
            if (content[end - 1] != '\\')
                break;
            ++end;
        }
        if (end == std::string::npos)
            return false;
        outValue = UnescapeJsonString(content.substr(begin + 1, end - begin - 1));
        return true;
    }

    // Reads the per-property override flags stored in a prefab variant record.
    static PrefabVariantOverrides ParsePrefabVariantOverridesFromJson(const std::string& content)
    {
        PrefabVariantOverrides overrides{};

        auto readBool = [&](const std::string& key, bool& outValue) -> bool
        {
            const size_t keyPos = content.find(key);
            if (keyPos == std::string::npos) return false;
            const size_t colon = content.find(':', keyPos);
            if (colon == std::string::npos) return false;
            const size_t begin = content.find_first_not_of(" \t\r\n", colon + 1);
            if (begin == std::string::npos) return false;
            if (content.compare(begin, 4, "true") == 0) { outValue = true; return true; }
            if (content.compare(begin, 5, "false") == 0) { outValue = false; return true; }
            return false;
        };

        readBool("\"overrideName\"", overrides.Name);
        readBool("\"overridePosition\"", overrides.Position);
        readBool("\"overrideRotation\"", overrides.Rotation);
        readBool("\"overrideScale\"", overrides.Scale);
        readBool("\"overrideVisible\"", overrides.Visible);
        readBool("\"overrideMaterial\"", overrides.Material);
        readBool("\"overrideVaultType\"", overrides.VaultType);
        readBool("\"overrideWorldLabelRenderingMode\"", overrides.WorldLabelRenderingMode);
        return overrides;
    }

    // Reads a JSON array of quoted strings, returning false for malformed delimiters.
    static bool TryReadJsonStringArrayField(const std::string& content, const std::string& key, std::vector<std::string>& outValues)
    {
        outValues.clear();

        const size_t keyPos = content.find(key);
        if (keyPos == std::string::npos)
            return false;
        const size_t colon = content.find(':', keyPos);
        if (colon == std::string::npos)
            return false;
        const size_t open = content.find('[', colon + 1);
        if (open == std::string::npos)
            return false;
        const size_t close = content.find(']', open + 1);
        if (close == std::string::npos)
            return false;

        size_t pos = open + 1;
        while (pos < close)
        {
            pos = content.find('"', pos);
            if (pos == std::string::npos || pos >= close)
                break;

            const size_t begin = pos;
            size_t end = begin + 1;
            while ((end = content.find('"', end)) != std::string::npos)
            {
                if (content[end - 1] != '\\')
                    break;
                ++end;
            }
            if (end == std::string::npos || end > close)
                return false;

            outValues.push_back(UnescapeJsonString(content.substr(begin + 1, end - begin - 1)));
            pos = end + 1;
        }

        return true;
    }

    // Loads a prefab file as text; parsing is intentionally handled by the callers.
    static bool TryLoadPrefabAssetText(const std::string& path, std::string& outContent)
    {
        std::ifstream file(path);
        if (!file.is_open())
            return false;
        outContent.assign((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        return true;
    }

    // Replaces or inserts the normalized category field in an existing prefab document.
    static bool UpsertPrefabCategoryField(std::string& content, const std::string& category)
    {
        const std::string escapedCategory = EscapeJsonString(NormalizePrefabCategory(category));
        const std::string key = "\"category\"";
        const size_t keyPos = content.find(key);
        if (keyPos != std::string::npos)
        {
            const size_t colon = content.find(':', keyPos);
            if (colon == std::string::npos)
                return false;
            const size_t begin = content.find('"', colon + 1);
            if (begin == std::string::npos)
                return false;
            size_t end = begin + 1;
            while ((end = content.find('"', end)) != std::string::npos)
            {
                if (content[end - 1] != '\\')
                    break;
                ++end;
            }
            if (end == std::string::npos)
                return false;
            content.replace(begin + 1, end - begin - 1, escapedCategory);
            return true;
        }

        const size_t versionPos = content.find("\"prefabVersion\"");
        if (versionPos == std::string::npos)
            return false;
        const size_t lineEnd = content.find('\n', versionPos);
        if (lineEnd == std::string::npos)
            return false;
        content.insert(lineEnd + 1, std::format("  \"category\": \"{}\",\n", escapedCategory));
        return true;
    }

    // Serializes prefab tags as an escaped JSON string array.
    static std::string BuildPrefabTagsJsonArray(const std::vector<std::string>& tags)
    {
        std::string result = "[";
        for (size_t i = 0; i < tags.size(); ++i)
        {
            if (i > 0)
                result += ", ";
            result += std::format("\"{}\"", EscapeJsonString(tags[i]));
        }
        result += "]";
        return result;
    }

    // Replaces or inserts the normalized tags field without reformatting the rest of the asset.
    static bool UpsertPrefabTagsField(std::string& content, const std::vector<std::string>& tags)
    {
        const std::string serializedTags = BuildPrefabTagsJsonArray(NormalizePrefabTags(tags));
        const std::string key = "\"tags\"";
        const size_t keyPos = content.find(key);
        if (keyPos != std::string::npos)
        {
            const size_t colon = content.find(':', keyPos);
            if (colon == std::string::npos)
                return false;
            const size_t begin = content.find('[', colon + 1);
            if (begin == std::string::npos)
                return false;
            const size_t end = content.find(']', begin + 1);
            if (end == std::string::npos)
                return false;
            content.replace(begin, end - begin + 1, serializedTags);
            return true;
        }

        const size_t categoryPos = content.find("\"category\"");
        size_t insertAfterPos = categoryPos;
        if (insertAfterPos == std::string::npos)
            insertAfterPos = content.find("\"prefabVersion\"");
        if (insertAfterPos == std::string::npos)
            return false;
        const size_t lineEnd = content.find('\n', insertAfterPos);
        if (lineEnd == std::string::npos)
            return false;
        content.insert(lineEnd + 1, std::format("  \"tags\": {},\n", serializedTags));
        return true;
    }

    // Writes already serialized prefab text, truncating the target file.
    static bool SavePrefabAssetText(const std::string& path, const std::string& content)
    {
        std::ofstream file(path, std::ios::trunc);
        if (!file.is_open())
            return false;
        file << content;
        return file.good();
    }

    // Writes one scene/prefab instance using the shared field names and optional runtime IDs.
    static void WriteSceneInstanceJson(std::ostream& out, const SceneInstance& instance, bool includeIdAndParent, int indentSpaces)
    {
        const std::string indent(static_cast<size_t>(indentSpaces), ' ');
        out << indent << "{\n";
        if (includeIdAndParent)
        {
            out << indent << "  \"id\": " << instance.instanceId << ",\n";
            out << indent << "  \"parent\": " << instance.parentInstanceId << ",\n";
        }
        out << indent << "  \"prefabLocalId\": " << instance.prefabLocalInstanceId << ",\n";
        out << indent << "  \"name\": \"" << EscapeJsonString(instance.name) << "\",\n";
        out << indent << "  \"prefabSource\": \"" << EscapeJsonString(instance.prefabSourcePath) << "\",\n";
        out << indent << "  \"position\": [" << instance.position.x << ", " << instance.position.y << ", " << instance.position.z << "],\n";
        out << indent << "  \"rotation\": [" << instance.rotation.x << ", " << instance.rotation.y << ", " << instance.rotation.z << "],\n";
        out << indent << "  \"scale\": [" << instance.scale.x << ", " << instance.scale.y << ", " << instance.scale.z << "],\n";
        out << indent << "  \"active\": " << (instance.activeSelf ? "true" : "false") << ",\n";
        out << indent << "  \"visible\": " << (instance.visible ? "true" : "false") << ",\n";
        out << indent << "  \"material\": " << instance.materialIndex << ",\n";
        out << indent << "  \"primitive\": " << static_cast<int>(instance.primitive) << ",\n";
        out << indent << "  \"vaultType\": " << static_cast<int>(instance.vaultType) << ",\n";
        out << indent << "  \"cameraEnabled\": " << (instance.camera.enabled ? "true" : "false") << ",\n";
        out << indent << "  \"cameraMain\": " << (instance.camera.isMain ? "true" : "false") << ",\n";
        out << indent << "  \"cameraFovY\": " << instance.camera.fovY << ",\n";
        out << indent << "  \"cameraNearClip\": " << instance.camera.nearClip << ",\n";
        out << indent << "  \"cameraFarClip\": " << instance.camera.farClip << ",\n";
        out << indent << "  \"worldLabelEnabled\": " << (instance.worldLabel.enabled ? "true" : "false") << ",\n";
        out << indent << "  \"worldLabelText\": \"" << EscapeJsonString(instance.worldLabel.text) << "\",\n";
        out << indent << "  \"worldLabelColor\": [" << instance.worldLabel.color.x << ", " << instance.worldLabel.color.y << ", " << instance.worldLabel.color.z << ", " << instance.worldLabel.color.w << "],\n";
        out << indent << "  \"worldLabelScale\": " << instance.worldLabel.worldScale << ",\n";
        out << indent << "  \"worldLabelOffset\": [" << instance.worldLabel.localOffset.x << ", " << instance.worldLabel.localOffset.y << ", " << instance.worldLabel.localOffset.z << "],\n";
        out << indent << "  \"worldLabelVisible\": " << (instance.worldLabel.visible ? "true" : "false") << ",\n";
        out << indent << "  \"worldLabelRenderingMode\": " << static_cast<int>(instance.worldLabel.renderingMode) << "\n";
        out << indent << "}";
    }

    // Writes one variant record, including only the data and override flags consumed by variant loading.
    static void WritePrefabVariantInstanceJson(std::ostream& out, const PrefabVariantInstance& instance, int indentSpaces)
    {
        const std::string indent(static_cast<size_t>(indentSpaces), ' ');
        out << indent << "{\n";
        out << indent << "  \"id\": " << instance.Instance.instanceId << ",\n";
        out << indent << "  \"parent\": " << instance.Instance.parentInstanceId << ",\n";
        out << indent << "  \"prefabLocalId\": " << instance.Instance.prefabLocalInstanceId << ",\n";
        out << indent << "  \"name\": \"" << EscapeJsonString(instance.Instance.name) << "\",\n";
        out << indent << "  \"prefabSource\": \"\",\n";
        out << indent << "  \"position\": [" << instance.Instance.position.x << ", " << instance.Instance.position.y << ", " << instance.Instance.position.z << "],\n";
        out << indent << "  \"rotation\": [" << instance.Instance.rotation.x << ", " << instance.Instance.rotation.y << ", " << instance.Instance.rotation.z << "],\n";
        out << indent << "  \"scale\": [" << instance.Instance.scale.x << ", " << instance.Instance.scale.y << ", " << instance.Instance.scale.z << "],\n";
        out << indent << "  \"active\": " << (instance.Instance.activeSelf ? "true" : "false") << ",\n";
        out << indent << "  \"visible\": " << (instance.Instance.visible ? "true" : "false") << ",\n";
        out << indent << "  \"material\": " << instance.Instance.materialIndex << ",\n";
        out << indent << "  \"primitive\": " << static_cast<int>(instance.Instance.primitive) << ",\n";
        out << indent << "  \"vaultType\": " << static_cast<int>(instance.Instance.vaultType) << ",\n";
        out << indent << "  \"cameraEnabled\": " << (instance.Instance.camera.enabled ? "true" : "false") << ",\n";
        out << indent << "  \"cameraMain\": " << (instance.Instance.camera.isMain ? "true" : "false") << ",\n";
        out << indent << "  \"cameraFovY\": " << instance.Instance.camera.fovY << ",\n";
        out << indent << "  \"cameraNearClip\": " << instance.Instance.camera.nearClip << ",\n";
        out << indent << "  \"cameraFarClip\": " << instance.Instance.camera.farClip << ",\n";
        out << indent << "  \"overrideName\": " << (instance.Overrides.Name ? "true" : "false") << ",\n";
        out << indent << "  \"overridePosition\": " << (instance.Overrides.Position ? "true" : "false") << ",\n";
        out << indent << "  \"overrideRotation\": " << (instance.Overrides.Rotation ? "true" : "false") << ",\n";
        out << indent << "  \"overrideScale\": " << (instance.Overrides.Scale ? "true" : "false") << ",\n";
        out << indent << "  \"overrideVisible\": " << (instance.Overrides.Visible ? "true" : "false") << ",\n";
        out << indent << "  \"overrideMaterial\": " << (instance.Overrides.Material ? "true" : "false") << ",\n";
        out << indent << "  \"overrideVaultType\": " << (instance.Overrides.VaultType ? "true" : "false") << ",\n";
        out << indent << "  \"overrideWorldLabelRenderingMode\": " << (instance.Overrides.WorldLabelRenderingMode ? "true" : "false") << ",\n";
        out << indent << "  \"worldLabelRenderingMode\": " << static_cast<int>(instance.Instance.worldLabel.renderingMode) << "\n";
        out << indent << "}";
    }

    // Loads a base prefab without inheritance; supports both single-object and instances-array formats.
    static bool TryLoadPrefabAssetInstancesRaw(const std::string& path, std::vector<SceneInstance>& outInstances)
    {
        outInstances.clear();

        std::string content;
        if (!TryLoadPrefabAssetText(path, content))
            return false;

        const size_t instancesKeyPos = content.find("\"instances\"");
        if (instancesKeyPos == std::string::npos)
        {
            SceneInstance instance{};
            if (!ParseSceneInstanceFromJson(content, instance, false))
                return false;
            instance.instanceId = 1;
            instance.parentInstanceId = 0;
            outInstances.push_back(instance);
            return true;
        }

        const size_t arrayBegin = content.find('[', instancesKeyPos);
        if (arrayBegin == std::string::npos)
            return false;

        size_t pos = arrayBegin + 1;
        int depth = 0;
        size_t objectBegin = std::string::npos;
        while (pos < content.size())
        {
            const char c = content[pos];
            if (c == '{')
            {
                if (depth == 0)
                    objectBegin = pos;
                ++depth;
            }
            else if (c == '}')
            {
                --depth;
                if (depth == 0 && objectBegin != std::string::npos)
                {
                    SceneInstance instance{};
                    if (!ParseSceneInstanceFromJson(content.substr(objectBegin, pos - objectBegin + 1), instance, true))
                        return false;
                    outInstances.push_back(instance);
                    objectBegin = std::string::npos;
                }
            }
            else if (c == ']' && depth == 0)
            {
                break;
            }
            ++pos;
        }

        return !outInstances.empty();
    }

    // Matches a variant to its base record by local ID first, then progressively weaker identity fields.
    static SceneInstance* FindBestMatchingPrefabInstance(std::vector<SceneInstance>& instances, const PrefabVariantInstance& variant)
    {
        if (variant.Instance.prefabLocalInstanceId != 0)
        {
            auto it = std::find_if(instances.begin(), instances.end(), [&](const SceneInstance& instance)
            {
                return instance.instanceId == variant.Instance.prefabLocalInstanceId;
            });
            if (it != instances.end())
                return &(*it);
        }

        auto it = std::find_if(instances.begin(), instances.end(), [&](const SceneInstance& instance)
        {
            return instance.instanceId == variant.Instance.instanceId;
        });
        if (it != instances.end())
            return &(*it);

        it = std::find_if(instances.begin(), instances.end(), [&](const SceneInstance& instance)
        {
            return instance.parentInstanceId == variant.Instance.parentInstanceId &&
                instance.primitive == variant.Instance.primitive &&
                instance.vaultType == variant.Instance.vaultType &&
                instance.name == variant.Instance.name;
        });
        if (it != instances.end())
            return &(*it);

        it = std::find_if(instances.begin(), instances.end(), [&](const SceneInstance& instance)
        {
            return instance.parentInstanceId == variant.Instance.parentInstanceId &&
                instance.primitive == variant.Instance.primitive &&
                instance.vaultType == variant.Instance.vaultType;
        });
        if (it != instances.end())
            return &(*it);

        if (instances.size() == 1)
            return &instances.front();
        return nullptr;
    }

    // Loads variant records and their property override flags without applying them to a base.
    static bool TryLoadPrefabVariantInstancesRaw(const std::string& path, std::vector<PrefabVariantInstance>& outInstances)
    {
        outInstances.clear();

        std::string content;
        if (!TryLoadPrefabAssetText(path, content))
            return false;

        const size_t instancesKeyPos = content.find("\"instances\"");
        if (instancesKeyPos == std::string::npos)
        {
            PrefabVariantInstance instance{};
            if (!ParseSceneInstanceFromJson(content, instance.Instance, false))
                return false;
            instance.Instance.instanceId = 1;
            instance.Instance.parentInstanceId = 0;
            instance.Overrides = ParsePrefabVariantOverridesFromJson(content);
            outInstances.push_back(std::move(instance));
            return true;
        }

        const size_t arrayBegin = content.find('[', instancesKeyPos);
        if (arrayBegin == std::string::npos)
            return false;

        size_t pos = arrayBegin + 1;
        int depth = 0;
        size_t objectBegin = std::string::npos;
        while (pos < content.size())
        {
            const char c = content[pos];
            if (c == '{')
            {
                if (depth == 0)
                    objectBegin = pos;
                ++depth;
            }
            else if (c == '}')
            {
                --depth;
                if (depth == 0 && objectBegin != std::string::npos)
                {
                    const std::string objectJson = content.substr(objectBegin, pos - objectBegin + 1);
                    PrefabVariantInstance instance{};
                    if (!ParseSceneInstanceFromJson(objectJson, instance.Instance, true))
                        return false;
                    instance.Overrides = ParsePrefabVariantOverridesFromJson(objectJson);
                    outInstances.push_back(std::move(instance));
                    objectBegin = std::string::npos;
                }
            }
            else if (c == ']' && depth == 0)
            {
                break;
            }
            ++pos;
        }

        return !outInstances.empty();
    }

    // Resolves the full prefab inheritance chain, then applies this asset's explicit overrides in order.
    static bool TryLoadPrefabAssetInstances(const std::string& path, std::vector<SceneInstance>& outInstances)
    {
        outInstances.clear();

        std::string cyclePath;
        if (!TryCollectPrefabInheritanceChain(path, &cyclePath))
            return false;

        std::string basePrefabPath;
        if (!Scene::GetPrefabAssetBasePrefab(path, basePrefabPath) || basePrefabPath.empty())
            return TryLoadPrefabAssetInstancesRaw(path, outInstances);

        if (basePrefabPath == std::filesystem::path(path).lexically_normal().string())
            return false;

        if (!TryLoadPrefabAssetInstances(basePrefabPath, outInstances))
            return false;

        std::vector<PrefabVariantInstance> variantInstances;
        if (!TryLoadPrefabVariantInstancesRaw(path, variantInstances))
            return false;

        for (const PrefabVariantInstance& variant : variantInstances)
        {
            SceneInstance* it = FindBestMatchingPrefabInstance(outInstances, variant);
            if (!it)
                continue;

            if (variant.Overrides.Name)
                it->name = variant.Instance.name;
            if (variant.Overrides.Position)
                it->position = variant.Instance.position;
            if (variant.Overrides.Rotation)
                it->rotation = variant.Instance.rotation;
            if (variant.Overrides.Scale)
                it->scale = variant.Instance.scale;
            if (variant.Overrides.Visible)
                it->visible = variant.Instance.visible;
            if (variant.Overrides.Material)
                it->materialIndex = variant.Instance.materialIndex;
            if (variant.Overrides.VaultType)
                it->vaultType = variant.Instance.vaultType;
        }

        return !outInstances.empty();
    }

    // Loads the source prefab for an instantiated scene object and selects its matching local record.
    static bool TryLoadPrefabForInstance(const SceneInstance& instance, SceneInstance& outPrefab)
    {
        if (instance.prefabSourcePath.empty())
            return false;

        std::vector<SceneInstance> prefabInstances;
        if (!TryLoadPrefabAssetInstances(instance.prefabSourcePath, prefabInstances))
            return false;

        auto matchIt = std::find_if(prefabInstances.begin(), prefabInstances.end(), [&](const SceneInstance& candidate)
        {
            return (instance.prefabLocalInstanceId != 0 && candidate.instanceId == instance.prefabLocalInstanceId) ||
                (candidate.name == instance.name &&
                candidate.primitive == instance.primitive &&
                candidate.vaultType == instance.vaultType);
        });
        outPrefab = (matchIt != prefabInstances.end()) ? *matchIt : prefabInstances.front();
        return true;
    }

    // Serializes one instance as a version-1 prefab, preserving existing metadata when available.
    static bool SavePrefabAsset(const std::string& path, const SceneInstance& prefab)
    {
        std::filesystem::path outPath(path);
        if (outPath.has_parent_path())
            std::filesystem::create_directories(outPath.parent_path());

        std::ofstream file(outPath, std::ios::trunc);
        if (!file.is_open())
            return false;

        std::string category = InferPrefabCategoryFromPath(path);
        Scene::GetPrefabAssetCategory(path, category);
        std::vector<std::string> tags;
        Scene::GetPrefabAssetTags(path, tags);

        file << "{\n";
        file << "  \"prefabVersion\": 1,\n";
        file << "  \"category\": \"" << EscapeJsonString(category) << "\",\n";
        file << "  \"tags\": " << BuildPrefabTagsJsonArray(tags) << ",\n";
        file << "  \"name\": \"" << EscapeJsonString(prefab.name) << "\",\n";
        file << "  \"position\": [" << prefab.position.x << ", " << prefab.position.y << ", " << prefab.position.z << "],\n";
        file << "  \"rotation\": [" << prefab.rotation.x << ", " << prefab.rotation.y << ", " << prefab.rotation.z << "],\n";
        file << "  \"scale\": [" << prefab.scale.x << ", " << prefab.scale.y << ", " << prefab.scale.z << "],\n";
        file << "  \"active\": " << (prefab.activeSelf ? "true" : "false") << ",\n";
        file << "  \"visible\": " << (prefab.visible ? "true" : "false") << ",\n";
        file << "  \"material\": " << prefab.materialIndex << ",\n";
        file << "  \"primitive\": " << static_cast<int>(prefab.primitive) << ",\n";
        file << "  \"vaultType\": " << static_cast<int>(prefab.vaultType) << ",\n";
        file << "  \"cameraEnabled\": " << (prefab.camera.enabled ? "true" : "false") << ",\n";
        file << "  \"cameraMain\": " << (prefab.camera.isMain ? "true" : "false") << ",\n";
        file << "  \"cameraFovY\": " << prefab.camera.fovY << ",\n";
        file << "  \"cameraNearClip\": " << prefab.camera.nearClip << ",\n";
        file << "  \"cameraFarClip\": " << prefab.camera.farClip << ",\n";
        file << "  \"worldLabelEnabled\": " << (prefab.worldLabel.enabled ? "true" : "false") << ",\n";
        file << "  \"worldLabelText\": \"" << EscapeJsonString(prefab.worldLabel.text) << "\",\n";
        file << "  \"worldLabelColor\": [" << prefab.worldLabel.color.x << ", " << prefab.worldLabel.color.y << ", " << prefab.worldLabel.color.z << ", " << prefab.worldLabel.color.w << "],\n";
        file << "  \"worldLabelScale\": " << prefab.worldLabel.worldScale << ",\n";
        file << "  \"worldLabelOffset\": [" << prefab.worldLabel.localOffset.x << ", " << prefab.worldLabel.localOffset.y << ", " << prefab.worldLabel.localOffset.z << "],\n";
        file << "  \"worldLabelVisible\": " << (prefab.worldLabel.visible ? "true" : "false") << ",\n";
        file << "  \"worldLabelRenderingMode\": " << static_cast<int>(prefab.worldLabel.renderingMode) << "\n";
        file << "\n}\n";
        return file.good();
    }
}

std::vector<SceneInstance> Scene::s_SceneInstances;
std::vector<InstanceData> Scene::s_Instances;
SceneStats Scene::s_LastStats{};
uint32_t Scene::s_TargetInstanceCount = 25;
uint32_t Scene::s_NextInstanceId = 1;
bool Scene::s_SceneLayoutDirty = true;
std::vector<Sphere> Scene::s_InstanceBounds;
std::vector<UINT> Scene::s_VisibleInstanceIndices;
std::vector<InstanceData> Scene::s_VisibleInstancesScratch;
uint32_t Scene::s_SelectedInstanceId = 0;
uint32_t Scene::s_HoveredInstanceId = 0;
std::vector<uint32_t> Scene::s_SelectedInstanceIds;

// Returns the CPU-visible, frustum-filtered instance array without transferring ownership.
const InstanceData* Scene::GetVisibleInstancesCPU()
{
    return s_VisibleInstancesScratch.empty() ? nullptr : s_VisibleInstancesScratch.data();
}

UINT Scene::GetVisibleInstanceCount()
{
    return (UINT)s_VisibleInstancesScratch.size();
}

Microsoft::WRL::ComPtr<ID3D12Resource> Scene::s_InstanceBufferDefault;
UINT Scene::s_InstanceBufferCapacity = 0;

D3D12_CPU_DESCRIPTOR_HANDLE Scene::s_InstanceSRVCpu = {};
D3D12_GPU_DESCRIPTOR_HANDLE Scene::s_InstanceSRVGpu = {};

// CP9-B: dirty tracking
bool Scene::s_InstancesDirty = true;
uint64_t Scene::s_InstanceDataVersion = 1;
uint64_t Scene::s_InstanceUploadedVersion = 0;

// Returns the CPU render-instance array; the Scene class retains ownership.
const InstanceData* Scene::GetInstancesCPU() { return s_Instances.empty() ? nullptr : s_Instances.data(); }
UINT Scene::GetInstanceCount() { return (UINT)s_SceneInstances.size(); }
uint64_t Scene::GetInstanceDataVersion() { return s_InstanceDataVersion; }
uint64_t Scene::GetInstanceUploadedVersion() { return s_InstanceUploadedVersion; }
// Marks CPU instance data changed so the next upload can publish a new version.
void Scene::MarkInstancesDirty() { s_InstancesDirty = true; ++s_InstanceDataVersion; }
// Records the version that has been copied to the GPU instance buffer.
void Scene::MarkInstancesUploaded(uint64_t version) { s_InstancesDirty = false; s_InstanceUploadedVersion = version; }
ID3D12Resource* Scene::GetInstanceDefaultBuffer() { return s_InstanceBufferDefault.Get(); }
const std::vector<SceneInstance>& Scene::GetInstances() { return s_SceneInstances; }
SceneInstance* Scene::GetInstance(size_t index) { return index < s_SceneInstances.size() ? &s_SceneInstances[index] : nullptr; }

SceneInstance* Scene::GetMainCameraInstanceMutable()
{
    SceneInstance* firstEnabledCamera = nullptr;
    for (auto& instance : s_SceneInstances)
    {
        if (!instance.camera.enabled || !IsInstanceActiveInHierarchy(instance.instanceId))
            continue;
        if (!firstEnabledCamera)
            firstEnabledCamera = &instance;
        if (instance.camera.isMain)
            return &instance;
    }

    return firstEnabledCamera;
}

const SceneInstance* Scene::GetMainCameraInstance()
{
    const SceneInstance* firstEnabledCamera = nullptr;
    for (const auto& instance : s_SceneInstances)
    {
        if (!instance.camera.enabled || !IsInstanceActiveInHierarchy(instance.instanceId))
            continue;
        if (!firstEnabledCamera)
            firstEnabledCamera = &instance;
        if (instance.camera.isMain)
            return &instance;
    }

    return firstEnabledCamera;
}

// Builds render camera matrices from the active enabled scene camera and its
// world transform. Returns false when no active camera or world matrix exists.
bool Scene::TryBuildMainCameraData(float aspect, CameraData& outCameraData)
{
    using namespace DirectX;

    const SceneInstance* cameraInstance = GetMainCameraInstance();
    if (!cameraInstance)
        return false;

    XMFLOAT4X4 world{};
    if (!TryGetInstanceWorldMatrix(cameraInstance->instanceId, world))
        return false;

    const XMMATRIX worldMatrix = XMLoadFloat4x4(&world);
    const XMVECTOR eye = XMVector3TransformCoord(XMVectorZero(), worldMatrix);
    const XMVECTOR forward = XMVector3Normalize(XMVector3TransformNormal(XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f), worldMatrix));
    const XMVECTOR up = XMVector3Normalize(XMVector3TransformNormal(XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f), worldMatrix));

    const XMMATRIX view = XMMatrixLookToLH(eye, forward, up);
    const float resolvedAspect = (std::max)(aspect, 0.0001f);
    const float resolvedNear = (std::max)(cameraInstance->camera.nearClip, 0.001f);
    const float resolvedFar = (std::max)(cameraInstance->camera.farClip, resolvedNear + 0.001f);
    const XMMATRIX proj = XMMatrixPerspectiveFovLH(cameraInstance->camera.fovY, resolvedAspect, resolvedNear, resolvedFar);

    XMStoreFloat4x4(&outCameraData.view, view);
    XMStoreFloat4x4(&outCameraData.proj, proj);
    XMStoreFloat3(&outCameraData.position, eye);
    outCameraData.fovY = cameraInstance->camera.fovY;
    outCameraData.aspect = resolvedAspect;
    outCameraData.nearZ = resolvedNear;
    outCameraData.farZ = resolvedFar;
    return true;
}

SceneInstance* Scene::GetSelectedInstance()
{
    if (s_SelectedInstanceId == 0)
        return nullptr;

    for (auto& instance : s_SceneInstances)
    {
        if (instance.instanceId == s_SelectedInstanceId)
            return &instance;
    }

    return nullptr;
}

bool Scene::TryGetLastRenderCameraData(CameraData& outCamera)
{
    if (!g_HasLastRenderCameraData)
        return false;

    outCamera = g_LastRenderCameraData;
    return true;
}

void Scene::UpdateLastRenderCameraData(const CameraData& camera)
{
    g_LastRenderCameraData = camera;
    g_HasLastRenderCameraData = true;
}

// Ensures the upload-backed instance buffer and structured SRV can hold the
// requested count, growing capacity by powers of two and retaining the SRV slot.
void Scene::EnsureInstanceBufferDefault(ID3D12Device* device, UINT requiredCount)
{
    if (!device)
        return;

    const UINT required = (std::max)(requiredCount, 1u);
    if (s_InstanceBufferDefault && required <= s_InstanceBufferCapacity)
        return;

    auto NextPowerOfTwo = [](UINT v) -> UINT
    {
        if (v == 0)
            return 1;
        v--;
        v |= v >> 1;
        v |= v >> 2;
        v |= v >> 4;
        v |= v >> 8;
        v |= v >> 16;
        v++;
        return v;
    };

    const UINT minCap = (std::max)(required, 32u);
    const UINT newCapacity = NextPowerOfTwo(minCap);
    const size_t bufferSize = sizeof(InstanceData) * (size_t)newCapacity;

    Microsoft::WRL::ComPtr<ID3D12Resource> defaultBuf;
    {
        const CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_UPLOAD);
        const CD3DX12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(bufferSize, D3D12_RESOURCE_FLAG_NONE);

        const HRESULT hr = device->CreateCommittedResource(
            &heapProps,
            D3D12_HEAP_FLAG_NONE,
            &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr,
            IID_PPV_ARGS(defaultBuf.ReleaseAndGetAddressOf()));

        if (FAILED(hr) || !defaultBuf)
        {
            Logger::Log(LogLevel::Error, "EnsureInstanceBufferDefault: CreateCommittedResource(UPLOAD) failed", "[Scene]");
            return;
        }
    }

    // Allocate SRV descriptor once (engine-owned heap).
    if (s_InstanceSRVCpu.ptr == 0 || s_InstanceSRVGpu.ptr == 0)
    {
        s_InstanceSRVCpu = Graphics::AllocateSRV();

        const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = g_SRVHeap ? g_SRVHeap->GetGPUDescriptorHandleForHeapStart() : D3D12_GPU_DESCRIPTOR_HANDLE{};
        s_InstanceSRVGpu.ptr = gpuStart.ptr + (UINT64)(s_InstanceSRVCpu.ptr - (g_SRVHeap ? g_SRVHeap->GetCPUDescriptorHandleForHeapStart().ptr : 0)) / inc * inc;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srvDesc.Format = DXGI_FORMAT_UNKNOWN;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Buffer.FirstElement = 0;
    srvDesc.Buffer.NumElements = newCapacity;
    srvDesc.Buffer.StructureByteStride = sizeof(InstanceData);
    srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;

    device->CreateShaderResourceView(defaultBuf.Get(), &srvDesc, s_InstanceSRVCpu);

    s_InstanceBufferDefault = defaultBuf;
    s_InstanceBufferCapacity = newCapacity;

#ifndef NDEBUG
    static bool s_LoggedDefaultInstanceCapacity = false;
    if (!s_LoggedDefaultInstanceCapacity)
    {
        s_LoggedDefaultInstanceCapacity = true;
        char buf[256];
        sprintf_s(buf,
            "[Instancing] UPLOAD-backed instance buffer active | capacity=%u instances\n",
            s_InstanceBufferCapacity);
        OutputDebugStringA(buf);
    }
#endif

    Logger::Log(LogLevel::Info, std::format("[Scene] Instance upload buffer allocated | capacity={} bytes={}", s_InstanceBufferCapacity, bufferSize), "[Scene]");
}

namespace
{
    static float MaxBasisScaleFromWorld(const DirectX::XMMATRIX& W)
    {
        using namespace DirectX;

        const float sx = XMVectorGetX(XMVector3Length(W.r[0]));
        const float sy = XMVectorGetX(XMVector3Length(W.r[1]));
        const float sz = XMVectorGetX(XMVector3Length(W.r[2]));

        float s = (std::max)(sx, (std::max)(sy, sz));
        if (!std::isfinite(s) || s <= 0.0f)
            s = 1.0f;
        return s;
    }

    static Sphere ComputeInstanceSphereFromWorld(const DirectX::XMMATRIX& world, ScenePrimitive primitive)
    {
        Sphere s{};
        DirectX::XMStoreFloat3(&s.Center, world.r[3]);

        const float maxScale = MaxBasisScaleFromWorld(world);
        s.Radius = GetPrimitiveLocalBoundingRadius(primitive) * maxScale;
        return s;
    }

    static bool NearlyEqualFloat(float a, float b, float epsilon = 1e-4f)
    {
        return fabsf(a - b) <= epsilon;
    }

    static bool NearlyEqualFloat3(const DirectX::XMFLOAT3& a, const DirectX::XMFLOAT3& b, float epsilon = 1e-4f)
    {
        return NearlyEqualFloat(a.x, b.x, epsilon) &&
            NearlyEqualFloat(a.y, b.y, epsilon) &&
            NearlyEqualFloat(a.z, b.z, epsilon);
    }
}

// Converts authoring SceneInstance records into transposed render matrices and
// matching bounds. Selection/hover colors are applied here before GPU upload.
void Scene::RebuildRenderInstancesFromSceneData()
{
    using namespace DirectX;

    s_Instances.clear();
    s_Instances.reserve(s_SceneInstances.size());
    s_InstanceBounds.clear();
    s_InstanceBounds.reserve(s_SceneInstances.size());

    for (size_t i = 0; i < s_SceneInstances.size(); ++i)
    {
        const SceneInstance& sceneInstance = s_SceneInstances[i];
        const XMMATRIX world = BuildSceneInstanceWorld(sceneInstance);

        InstanceData inst{};
        XMStoreFloat4x4(&inst.World, XMMatrixTranspose(world));
        inst.Color = ComputeInstanceColor(i, s_SceneInstances.size());
        if (sceneInstance.instanceId == s_HoveredInstanceId)
            inst.Color = XMFLOAT4(1.0f, 0.92f, 0.35f, 1.0f);
        if (IsInstanceSelected(sceneInstance.instanceId))
            inst.Color = XMFLOAT4(1.0f, 0.62f, 0.20f, 2.0f);

        s_Instances.push_back(inst);
        s_InstanceBounds.push_back(ComputeInstanceSphereFromWorld(world, sceneInstance.primitive));
    }
}

// Creates the default scene layout when marked dirty, including a fallback main
// camera, then rebuilds render data and marks the instance version dirty.
void Scene::EnsureInstancesInitialized()
{
    if (!s_SceneLayoutDirty)
    {
        ValidateSelection();
        return;
    }

    const int targetInstanceCount = (int)(std::max)(1u, s_TargetInstanceCount);

    s_SceneInstances.clear();
    s_SceneInstances.reserve((size_t)targetInstanceCount);
    s_Instances.clear();
    s_InstanceBounds.clear();
    s_SelectedInstanceId = 0;
    s_NextInstanceId = 1;

    const int dim = (int)ceilf(sqrtf((float)targetInstanceCount));

    for (int x = 0; x < dim; ++x)
    {
        for (int z = 0; z < dim; ++z)
        {
            if ((int)s_SceneInstances.size() >= targetInstanceCount)
                break;

            const int gx = x - dim / 2;
            const int gz = z - dim / 2;

            SceneInstance instance{};
            instance.instanceId = s_NextInstanceId++;
            instance.parentInstanceId = 0;
            instance.name = MakeSceneInstanceName(instance.instanceId);
            instance.position = { float(gx) * 3.0f, 0.5f, float(gz) * 3.0f };
            instance.rotation = { 0.0f, 0.0f, 0.0f };
            instance.scale = { 1.0f, 1.0f, 1.0f };
            instance.visible = true;
            instance.materialIndex = 0;
            s_SceneInstances.push_back(instance);
        }
        if ((int)s_SceneInstances.size() >= targetInstanceCount)
            break;
    }

    if (!HasAnyEnabledCamera())
        s_SceneInstances.push_back(CreateDefaultMainCameraInstance(s_NextInstanceId++));

    s_SceneLayoutDirty = false;
    RebuildRenderInstancesFromSceneData();
    MarkInstancesDirty();

#ifndef NDEBUG
    static bool s_loggedBoundsOnce = false;
    if (!s_loggedBoundsOnce)
    {
        s_loggedBoundsOnce = true;
        const float r = s_InstanceBounds.empty() ? 0.0f : s_InstanceBounds.front().Radius;
        Logger::Log(LogLevel::Debug,
            "[Culling] Bounds built | instances=" + std::to_string(s_SceneInstances.size()) + " radius=" + std::to_string(r),
            "[Scene]");
    }
#endif
}

// Reports whether all scene PSOs, root signature, and grid resources are available for rendering.
bool Scene::IsReady()
{
    return !g_scene.initFailed && g_scene.rootSig && g_scene.pso && g_scene.skyboxPso && g_scene.skyboxCubemapPso && g_scene.gridPso && g_scene.gridVb;
}

// Returns statistics collected by the most recent render pass.
SceneStats Scene::GetLastStats()
{
    return s_LastStats;
}

// Stores clamped grid settings and invalidates grid geometry when its dimensions change.
void Scene::SetGridSettings(const SceneGridSettings& settings)
{
    const float clampedExtent = (std::clamp)(settings.extent, 1.0f, 200.0f);
    const int clampedDivisions = (std::clamp)(settings.divisions, 2, 200);
    if (fabsf(g_SceneGridSettings.extent - clampedExtent) > 1e-4f || g_SceneGridSettings.divisions != clampedDivisions)
        g_GridGeometryDirty = true;

    g_SceneGridSettings.fadeEnabled = settings.fadeEnabled;
    g_SceneGridSettings.majorLinesEnabled = settings.majorLinesEnabled;
    g_SceneGridSettings.fadeDistance = (std::max)(settings.fadeDistance, 1.0f);
    g_SceneGridSettings.visibility = (std::clamp)(settings.visibility, 0.1f, 2.0f);
    g_SceneGridSettings.majorLineBoost = (std::clamp)(settings.majorLineBoost, 1.0f, 3.0f);
    g_SceneGridSettings.axisEmphasis = (std::clamp)(settings.axisEmphasis, 1.0f, 3.0f);
    g_SceneGridSettings.extent = clampedExtent;
    g_SceneGridSettings.divisions = clampedDivisions;
}

// Returns the effective, clamped grid settings.
SceneGridSettings Scene::GetGridSettings()
{
    return g_SceneGridSettings;
}

// Stores clamped skybox settings and refreshes the selected cached sky texture.
void Scene::SetSkyboxSettings(const SceneSkyboxSettings& settings)
{
    g_SceneSkyboxSettings = settings;
    if (g_SceneSkyboxSettings.builtInPreset.empty())
        g_SceneSkyboxSettings.builtInPreset = "Sunset";
    g_SceneSkyboxSettings.intensity = (std::max)(0.0f, settings.intensity);
    g_SceneSkyboxSettings.tint.x = (std::clamp)(g_SceneSkyboxSettings.tint.x, 0.0f, 4.0f);
    g_SceneSkyboxSettings.tint.y = (std::clamp)(g_SceneSkyboxSettings.tint.y, 0.0f, 4.0f);
    g_SceneSkyboxSettings.tint.z = (std::clamp)(g_SceneSkyboxSettings.tint.z, 0.0f, 4.0f);
    g_SceneSkyboxSettings.rotationDegrees = std::fmod(g_SceneSkyboxSettings.rotationDegrees, 360.0f);
    if (g_SceneSkyboxSettings.rotationDegrees < 0.0f)
        g_SceneSkyboxSettings.rotationDegrees += 360.0f;
    g_SceneSkyboxSettings.verticalRotationDegrees = (std::clamp)(g_SceneSkyboxSettings.verticalRotationDegrees, -89.0f, 89.0f);
    g_SceneSkyboxSettings.horizonOffset = (std::clamp)(g_SceneSkyboxSettings.horizonOffset, -0.5f, 0.5f);
    g_SceneSkyboxSettings.exposure = (std::clamp)(g_SceneSkyboxSettings.exposure, -8.0f, 8.0f);
    RefreshSceneSkyboxTexture();
}

// Returns the effective skybox settings.
SceneSkyboxSettings Scene::GetSkyboxSettings()
{
    return g_SceneSkyboxSettings;
}

// Stores gameplay decay settings after enforcing valid duration and count ranges.
void Scene::SetVaultGameplaySettings(const VaultGameplaySettings& settings)
{
    g_VaultGameplaySettings.nodeDecayDuration = (std::max)(settings.nodeDecayDuration, 0.5f);
    g_VaultGameplaySettings.nodeDecayWarningSeconds = (std::clamp)(settings.nodeDecayWarningSeconds, 0.1f, g_VaultGameplaySettings.nodeDecayDuration - 0.1f);
    g_VaultGameplaySettings.maxDecayedNodes = (std::max)(1, settings.maxDecayedNodes);
}

// Returns the effective vault gameplay settings.
VaultGameplaySettings Scene::GetVaultGameplaySettings()
{
    return g_VaultGameplaySettings;
}

// Sets the requested generated-scene size and defers rebuilding until initialization.
void Scene::SetTargetInstanceCount(uint32_t count)
{
    s_TargetInstanceCount = (std::max)(1u, count);
    s_SceneLayoutDirty = true;
}

// Returns the requested generated-scene size.
uint32_t Scene::GetTargetInstanceCount()
{
    return s_TargetInstanceCount;
}

// Removes invalid/cyclic parents and selection IDs after scene edits or deserialization.
void Scene::ValidateSelection()
{
    for (auto& instance : s_SceneInstances)
    {
        if (instance.parentInstanceId == instance.instanceId ||
            (instance.parentInstanceId != 0 && !FindSceneInstanceByIdConst(instance.parentInstanceId)) ||
            IsDescendantOf(instance.parentInstanceId, instance.instanceId))
        {
            instance.parentInstanceId = 0;
        }
    }

    s_SelectedInstanceIds.erase(
        std::remove_if(s_SelectedInstanceIds.begin(), s_SelectedInstanceIds.end(), [](uint32_t id)
            {
                return std::none_of(s_SceneInstances.begin(), s_SceneInstances.end(), [id](const SceneInstance& instance)
                    {
                        return instance.instanceId == id;
                    });
            }),
        s_SelectedInstanceIds.end());
}

// Selects an instance by vector index, clearing selection for an invalid index.
void Scene::SetSelectedInstanceIndex(int index)
{
    if (index < 0 || static_cast<size_t>(index) >= s_SceneInstances.size())
    {
        ClearSelection();
        return;
    }

    SetSelectedInstanceId(s_SceneInstances[(size_t)index].instanceId);
}

// Returns the active selection's current vector index, or -1 when none exists.
int Scene::GetSelectedInstanceIndex()
{
    if (s_SelectedInstanceId == 0)
        return -1;

    for (size_t i = 0; i < s_SceneInstances.size(); ++i)
    {
        if (s_SceneInstances[i].instanceId == s_SelectedInstanceId)
            return static_cast<int>(i);
    }

    return -1;
}

// Replaces the active and multi-selection state and emits the selection event.
void Scene::SetSelectedInstanceId(uint32_t instanceId)
{
    s_SelectedInstanceId = instanceId;
    s_SelectedInstanceIds.clear();
    if (instanceId != 0)
        s_SelectedInstanceIds.push_back(instanceId);
    ValidateSelection();
    EmitSceneEvent(SceneEventType::EntitySelected, GetSelectedInstance(), 0.6f);
}

// Returns the active selection ID, or zero when no instance is active.
uint32_t Scene::GetSelectedInstanceId()
{
    return s_SelectedInstanceId;
}

// Tests membership in the multi-selection list.
bool Scene::IsInstanceSelected(uint32_t instanceId)
{
    return std::find(s_SelectedInstanceIds.begin(), s_SelectedInstanceIds.end(), instanceId) != s_SelectedInstanceIds.end();
}

// Adds a valid unselected ID and makes it the active selection.
void Scene::AddSelectedInstanceId(uint32_t instanceId)
{
    if (instanceId == 0 || IsInstanceSelected(instanceId))
        return;

    s_SelectedInstanceIds.push_back(instanceId);
    s_SelectedInstanceId = instanceId;
    ValidateSelection();
    EmitSceneEvent(SceneEventType::EntitySelected, GetSelectedInstance(), 0.6f);
}

// Removes an ID and promotes the last remaining ID if it was active.
void Scene::RemoveSelectedInstanceId(uint32_t instanceId)
{
    if (instanceId == 0)
        return;

    s_SelectedInstanceIds.erase(std::remove(s_SelectedInstanceIds.begin(), s_SelectedInstanceIds.end(), instanceId), s_SelectedInstanceIds.end());
    if (s_SelectedInstanceId == instanceId)
        s_SelectedInstanceId = s_SelectedInstanceIds.empty() ? 0 : s_SelectedInstanceIds.back();
    ValidateSelection();
}

// Adds or removes an ID according to its current selection state.
void Scene::ToggleSelectedInstanceId(uint32_t instanceId)
{
    if (instanceId == 0)
        return;

    if (IsInstanceSelected(instanceId))
        RemoveSelectedInstanceId(instanceId);
    else
        AddSelectedInstanceId(instanceId);
}

// Clears both active and multi-selection state.
void Scene::ClearSelection()
{
    s_SelectedInstanceId = 0;
    s_SelectedInstanceIds.clear();
}

// Restores editor selection IDs, discarding IDs no longer present in the scene.
void Scene::RestoreSelectionState(uint32_t activeInstanceId, const std::vector<uint32_t>& selectedInstanceIds)
{
    s_SelectedInstanceId = activeInstanceId;
    s_SelectedInstanceIds = selectedInstanceIds;
    ValidateSelection();

    if (s_SelectedInstanceId != 0 && !IsInstanceSelected(s_SelectedInstanceId))
        s_SelectedInstanceIds.push_back(s_SelectedInstanceId);

    EmitSceneEvent(SceneEventType::EntitySelected, GetSelectedInstance(), 0.6f);
}

// Returns a read-only reference to the current multi-selection IDs.
const std::vector<uint32_t>& Scene::GetSelectedInstanceIds()
{
    return s_SelectedInstanceIds;
}

// Computes the average world position of selected instances.
bool Scene::TryGetSelectionCenter(DirectX::XMFLOAT3& outCenter)
{
    if (s_SelectedInstanceIds.empty())
        return false;

    DirectX::XMFLOAT3 sum{ 0.0f, 0.0f, 0.0f };
    size_t count = 0;
    for (uint32_t id : s_SelectedInstanceIds)
    {
        const DirectX::XMFLOAT3 worldPos = GetInstanceWorldPosition(id);
        if (id == 0)
            continue;

        sum.x += worldPos.x;
        sum.y += worldPos.y;
        sum.z += worldPos.z;
        ++count;
    }

    if (count == 0)
        return false;

    const float invCount = 1.0f / static_cast<float>(count);
    outCenter = { sum.x * invCount, sum.y * invCount, sum.z * invCount };
    return true;
}

// Computes a sphere enclosing selected world-space bounds for camera focus/navigation.
bool Scene::TryGetSelectionBounds(DirectX::XMFLOAT3& outCenter, float& outRadius)
{
    outCenter = {};
    outRadius = 0.0f;

    if (!TryGetSelectionCenter(outCenter))
        return false;

    bool any = false;
    for (size_t i = 0; i < s_SceneInstances.size() && i < s_InstanceBounds.size(); ++i)
    {
        const SceneInstance& instance = s_SceneInstances[i];
        if (!IsInstanceSelected(instance.instanceId))
            continue;

        const Sphere& bounds = s_InstanceBounds[i];
        const float dx = bounds.Center.x - outCenter.x;
        const float dy = bounds.Center.y - outCenter.y;
        const float dz = bounds.Center.z - outCenter.z;
        const float distanceToCenter = std::sqrt(dx * dx + dy * dy + dz * dz);
        outRadius = (std::max)(outRadius, distanceToCenter + bounds.Radius);
        any = true;
    }

    if (!any)
        return false;

    outRadius = (std::max)(outRadius, 0.5f);
    return true;
}

// Returns the selection center, falling back to the active instance world position.
DirectX::XMFLOAT3 Scene::GetSelectionCenterOrActivePosition()
{
    DirectX::XMFLOAT3 center{};
    if (TryGetSelectionCenter(center))
        return center;

    return GetInstanceWorldPosition(s_SelectedInstanceId);
}

// Removes selected descendants whose parent is also selected, leaving subtree roots.
void Scene::FilterRootInstanceIds(const std::vector<uint32_t>& instanceIds, std::vector<uint32_t>& outRootIds)
{
    outRootIds.clear();
    std::unordered_set<uint32_t> inputIds(instanceIds.begin(), instanceIds.end());
    std::unordered_set<uint32_t> emittedIds;

    for (const SceneInstance& instance : s_SceneInstances)
    {
        if (!inputIds.contains(instance.instanceId))
            continue;
        if (instance.parentInstanceId != 0 && inputIds.contains(instance.parentInstanceId))
            continue;
        if (emittedIds.insert(instance.instanceId).second)
            outRootIds.push_back(instance.instanceId);
    }
}

// Captures parent/local/world state for hierarchy-edit undo or restoration.
void Scene::CaptureParentTransformState(const std::vector<uint32_t>& instanceIds, std::vector<ParentTransformState>& outStates)
{
    outStates.clear();
    std::unordered_set<uint32_t> seenIds;
    outStates.reserve(instanceIds.size());

    for (uint32_t instanceId : instanceIds)
    {
        if (instanceId == 0 || seenIds.contains(instanceId))
            continue;

        const SceneInstance* instance = FindSceneInstanceByIdConst(instanceId);
        if (!instance)
            continue;

        ParentTransformState state{};
        state.instanceId = instanceId;
        state.parentInstanceId = instance->parentInstanceId;
        state.localPosition = instance->position;
        state.localRotation = instance->rotation;
        state.localScale = instance->scale;
        TryGetInstanceWorldMatrix(instanceId, state.worldMatrix);
        outStates.push_back(state);
        seenIds.insert(instanceId);
    }
}

// Restores captured parent and local-transform state, then rebuilds render data.
bool Scene::RestoreParentTransformState(const std::vector<ParentTransformState>& states)
{
    if (states.empty())
        return false;

    bool restoredAny = false;
    for (const ParentTransformState& state : states)
    {
        SceneInstance* instance = FindSceneInstanceByIdMutable(state.instanceId);
        if (!instance)
            continue;
        instance->parentInstanceId = state.parentInstanceId;
        restoredAny = true;
    }

    if (!restoredAny)
        return false;

    for (const ParentTransformState& state : states)
    {
        SceneInstance* instance = FindSceneInstanceByIdMutable(state.instanceId);
        if (!instance)
            continue;
        instance->position = state.localPosition;
        instance->rotation = state.localRotation;
        instance->scale = state.localScale;
    }

    ValidateSelection();
    RebuildRenderInstancesFromSceneData();
    MarkInstancesDirty();
    return true;
}

// Serializes selected root subtrees, retaining IDs and parent links for clipboard/paste restoration.
bool Scene::SerializeInstances(const std::vector<uint32_t>& instanceIds, std::string& outData)
{
    outData.clear();

    std::vector<uint32_t> rootIds;
    FilterRootInstanceIds(instanceIds, rootIds);
    if (rootIds.empty())
        return false;

    std::vector<uint32_t> orderedIds;
    for (uint32_t rootId : rootIds)
        AppendSubtreeInstanceIds(rootId, orderedIds);
    if (orderedIds.empty())
        return false;

    std::ostringstream out;
    out << "{\n  \"sceneVersion\": 1,\n  \"instances\": [\n";
    for (size_t i = 0; i < orderedIds.size(); ++i)
    {
        const SceneInstance* instance = FindSceneInstanceByIdConst(orderedIds[i]);
        if (!instance)
            continue;

        WriteSceneInstanceJson(out, *instance, true, 4);
        if (i + 1 < orderedIds.size())
            out << ",";
        out << "\n";
    }
    out << "  ]\n}\n";
    outData = out.str();
    return true;
}

// Appends serialized instances when their IDs do not collide, then rebuilds render data.
bool Scene::DeserializeInstances(const std::string& data, std::vector<uint32_t>& outRestoredIds)
{
    outRestoredIds.clear();
    if (data.empty())
        return false;

    std::vector<SceneInstance> restoredInstances;
    size_t searchPos = 0;
    while ((searchPos = data.find("\"id\"", searchPos)) != std::string::npos)
    {
        const size_t objectBegin = data.rfind('{', searchPos);
        const size_t objectEnd = data.find('}', searchPos);
        if (objectBegin == std::string::npos || objectEnd == std::string::npos)
            break;

        SceneInstance instance{};
        if (!ParseSceneInstanceFromJson(data.substr(objectBegin, objectEnd - objectBegin + 1), instance, true))
            return false;
        if (FindSceneInstanceByIdConst(instance.instanceId))
            return false;

        restoredInstances.push_back(instance);
        searchPos = objectEnd + 1;
    }

    if (restoredInstances.empty())
        return false;

    uint32_t maxId = s_NextInstanceId;
    for (const SceneInstance& instance : restoredInstances)
    {
        s_SceneInstances.push_back(instance);
        outRestoredIds.push_back(instance.instanceId);
        maxId = (std::max)(maxId, instance.instanceId + 1u);
    }

    s_NextInstanceId = maxId;
    s_TargetInstanceCount = static_cast<uint32_t>(s_SceneInstances.size());
    ValidateSelection();
    RebuildRenderInstancesFromSceneData();
    MarkInstancesDirty();
    return true;
}

// Validates that a proposed parent exists and would not create a self-parent or cycle.
bool Scene::CanParentInstance(uint32_t childInstanceId, uint32_t parentInstanceId)
{
    if (childInstanceId == 0)
        return false;
    if (parentInstanceId == 0)
        return true;
    if (childInstanceId == parentInstanceId)
        return false;
    if (!FindSceneInstanceByIdConst(childInstanceId) || !FindSceneInstanceByIdConst(parentInstanceId))
        return false;
    return !IsDescendantOf(parentInstanceId, childInstanceId);
}

// Checks whether the child's world matrix can be decomposed into local TRS under a new parent.
bool Scene::CanPreserveWorldTransformOnReparent(uint32_t childInstanceId, uint32_t parentInstanceId, std::string* outReason)
{
    if (outReason)
        outReason->clear();

    SceneInstance* child = FindSceneInstanceByIdMutable(childInstanceId);
    if (!child || !CanParentInstance(childInstanceId, parentInstanceId))
    {
        if (outReason)
            *outReason = "Invalid parent/child relationship.";
        return false;
    }

    const DirectX::XMMATRIX childWorldBefore = BuildSceneInstanceWorld(*child);
    DirectX::XMMATRIX local = childWorldBefore;
    if (parentInstanceId != 0)
    {
        if (const SceneInstance* parent = FindSceneInstanceByIdConst(parentInstanceId))
        {
            const DirectX::XMMATRIX parentWorld = BuildSceneInstanceWorld(*parent);
            local = XMMatrixMultiply(childWorldBefore, XMMatrixInverse(nullptr, parentWorld));
        }
    }

    SceneInstance probe = *child;
    if (!DecomposeWorldToLocal(local, probe))
    {
        if (outReason)
            *outReason = "Cannot preserve world transform under this parent. Try Keep Local instead.";
        return false;
    }

    return true;
}

// Changes hierarchy membership and optionally recomputes local TRS so the child's world transform stays fixed.
bool Scene::SetParentInstance(uint32_t childInstanceId, uint32_t parentInstanceId, bool keepWorldTransform)
{
    SceneInstance* child = FindSceneInstanceByIdMutable(childInstanceId);
    if (!child || !CanParentInstance(childInstanceId, parentInstanceId))
        return false;

    if (keepWorldTransform)
    {
        const DirectX::XMMATRIX childWorldBefore = BuildSceneInstanceWorld(*child);
        DirectX::XMMATRIX local = childWorldBefore;
        if (parentInstanceId != 0)
        {
            if (const SceneInstance* parent = FindSceneInstanceByIdConst(parentInstanceId))
            {
                const DirectX::XMMATRIX parentWorld = BuildSceneInstanceWorld(*parent);
                local = XMMatrixMultiply(childWorldBefore, XMMatrixInverse(nullptr, parentWorld));
            }
        }

        SceneInstance updatedChild = *child;
        if (!DecomposeWorldToLocal(local, updatedChild))
        {
            Logger::Log(LogLevel::Error, std::format("Failed to preserve world transform while parenting instance {} under {}.", childInstanceId, parentInstanceId), "[Scene]");
            return false;
        }

        updatedChild.parentInstanceId = parentInstanceId;
        *child = updatedChild;
    }
    else
    {
        child->parentInstanceId = parentInstanceId;
    }

    RebuildRenderInstancesFromSceneData();
    MarkInstancesDirty();
    return true;
}

// Returns an instance's parent ID, or zero for missing/root instances.
uint32_t Scene::GetParentInstanceId(uint32_t instanceId)
{
    if (const SceneInstance* instance = FindSceneInstanceByIdConst(instanceId))
        return instance->parentInstanceId;
    return 0;
}

// Returns false when the instance or any ancestor is inactive or the chain is malformed.
bool Scene::IsInstanceActiveInHierarchy(uint32_t instanceId)
{
    const SceneInstance* current = FindSceneInstanceByIdConst(instanceId);
    int guard = 0;
    while (current && guard++ < 64)
    {
        if (!current->activeSelf)
            return false;
        if (current->parentInstanceId == 0)
            return true;
        current = FindSceneInstanceByIdConst(current->parentInstanceId);
    }
    return false;
}

// Extracts the translation from an instance's recursively composed world transform.
DirectX::XMFLOAT3 Scene::GetInstanceWorldPosition(uint32_t instanceId)
{
    if (const SceneInstance* instance = FindSceneInstanceByIdConst(instanceId))
    {
        DirectX::XMFLOAT4X4 world{};
        XMStoreFloat4x4(&world, BuildSceneInstanceWorld(*instance));
        return { world._41, world._42, world._43 };
    }
    return {};
}

// Writes an instance's recursively composed world matrix and reports whether the ID exists.
bool Scene::TryGetInstanceWorldMatrix(uint32_t instanceId, DirectX::XMFLOAT4X4& outWorld)
{
    if (const SceneInstance* instance = FindSceneInstanceByIdConst(instanceId))
    {
        XMStoreFloat4x4(&outWorld, BuildSceneInstanceWorld(*instance));
        return true;
    }
    return false;
}

// Returns the direct children of a parent in scene storage order.
std::vector<uint32_t> Scene::GetChildInstanceIds(uint32_t parentInstanceId)
{
    std::vector<uint32_t> result;
    for (const auto& instance : s_SceneInstances)
    {
        if (instance.parentInstanceId == parentInstanceId)
            result.push_back(instance.instanceId);
    }
    return result;
}

// Converts a viewport point through the last render camera and performs replacement selection.
bool Scene::TrySelectInstanceAtViewportPoint(float mouseX, float mouseY, float viewportWidth, float viewportHeight)
{
    return TrySelectInstanceAtViewportPoint(mouseX, mouseY, viewportWidth, viewportHeight, false, false);
}

// Performs replacement selection using a world-space picking ray.
bool Scene::TrySelectInstanceFromRay(const DirectX::XMFLOAT3& rayOrigin, const DirectX::XMFLOAT3& rayDir)
{
    return TrySelectInstanceFromRay(rayOrigin, rayDir, false, false);
}

// Performs additive/toggle selection after converting the viewport point to a world-space ray.
bool Scene::TrySelectInstanceAtViewportPoint(float mouseX, float mouseY, float viewportWidth, float viewportHeight, bool additive, bool toggle)
{
    if (!g_HasLastRenderCameraData)
        return false;

    const Ray ray = ScreenPointToWorldRay(mouseX, mouseY, viewportWidth, viewportHeight, g_LastRenderCameraData);
    return TrySelectInstanceFromRay(ray.origin, ray.direction, additive, toggle);
}

// Selects the closest active/renderable hit, optionally preserving or toggling existing selection.
bool Scene::TrySelectInstanceFromRay(const DirectX::XMFLOAT3& rayOrigin, const DirectX::XMFLOAT3& rayDir, bool additive, bool toggle)
{
    Ray ray{};
    ray.origin = rayOrigin;
    ray.direction = rayDir;

    int bestIndex = -1;
    float bestT = FLT_MAX;
    FindClosestInstanceHit(ray, bestIndex, bestT);

    if (bestIndex == -1)
    {
        if (!additive && !toggle)
            ClearSelection();
        return false;
    }

    const uint32_t instanceId = s_SceneInstances[(size_t)bestIndex].instanceId;
    if (toggle)
        ToggleSelectedInstanceId(instanceId);
    else if (additive)
        AddSelectedInstanceId(instanceId);
    else
        SetSelectedInstanceId(instanceId);

    return s_SelectedInstanceId != 0;
}

// Converts a viewport point through the last render camera and updates hover state.
bool Scene::TryHoverInstanceAtViewportPoint(float mouseX, float mouseY, float viewportWidth, float viewportHeight)
{
    if (!g_HasLastRenderCameraData)
        return false;

    const Ray ray = ScreenPointToWorldRay(mouseX, mouseY, viewportWidth, viewportHeight, g_LastRenderCameraData);
    return TryHoverInstanceFromRay(ray.origin, ray.direction);
}

// Updates the hovered ID to the closest active/renderable ray hit.
bool Scene::TryHoverInstanceFromRay(const DirectX::XMFLOAT3& rayOrigin, const DirectX::XMFLOAT3& rayDir)
{
    Ray ray{};
    ray.origin = rayOrigin;
    ray.direction = rayDir;

    int bestIndex = -1;
    float bestT = FLT_MAX;
    if (!FindClosestInstanceHit(ray, bestIndex, bestT))
    {
        ClearHoveredInstance();
        return false;
    }

    s_HoveredInstanceId = s_SceneInstances[(size_t)bestIndex].instanceId;
    return true;
}

// Clears the hover ID used by picking feedback and render coloring.
void Scene::ClearHoveredInstance()
{
    s_HoveredInstanceId = 0;
}

// Returns the currently hovered instance ID, or zero.
uint32_t Scene::GetHoveredInstanceId()
{
    return s_HoveredInstanceId;
}

// Copies the active instance's local transform for editor manipulation.
bool Scene::GetSelectedInstanceTransform(DirectX::XMFLOAT3& outPosition, DirectX::XMFLOAT3& outRotation, DirectX::XMFLOAT3& outScale)
{
    SceneInstance* selected = GetSelectedInstance();
    if (!selected)
        return false;

    outPosition = selected->position;
    outRotation = selected->rotation;
    outScale = selected->scale;
    return true;
}

// Deletes all selected IDs, including the active ID when it is the only selection.
void Scene::DeleteSelectedInstance()
{
    std::vector<uint32_t> selectedIds = s_SelectedInstanceIds;
    if (selectedIds.empty() && s_SelectedInstanceId != 0)
        selectedIds.push_back(s_SelectedInstanceId);
    if (selectedIds.empty())
        return;

    DeleteInstances(selectedIds);
}

// Deletes requested instances, unparents surviving children while preserving their world transforms, and refreshes render data.
bool Scene::DeleteInstances(const std::vector<uint32_t>& instanceIds)
{
    std::unordered_set<uint32_t> idsToDelete;
    for (uint32_t instanceId : instanceIds)
    {
        if (instanceId != 0)
            idsToDelete.insert(instanceId);
    }
    if (idsToDelete.empty())
        return false;

    const auto shouldDeleteId = [&idsToDelete](uint32_t id)
    {
        return idsToDelete.contains(id);
    };

    std::vector<uint32_t> childrenToUnparent;
    for (const auto& instance : s_SceneInstances)
    {
        if (instance.parentInstanceId != 0 && shouldDeleteId(instance.parentInstanceId) && !shouldDeleteId(instance.instanceId))
            childrenToUnparent.push_back(instance.instanceId);
    }

    for (uint32_t childId : childrenToUnparent)
        SetParentInstance(childId, 0, true);

    s_SceneInstances.erase(
        std::remove_if(s_SceneInstances.begin(), s_SceneInstances.end(), [&shouldDeleteId](const SceneInstance& instance)
            {
                return shouldDeleteId(instance.instanceId);
            }),
        s_SceneInstances.end());

    if (shouldDeleteId(s_HoveredInstanceId))
        s_HoveredInstanceId = 0;

    s_SelectedInstanceIds.erase(
        std::remove_if(s_SelectedInstanceIds.begin(), s_SelectedInstanceIds.end(), shouldDeleteId),
        s_SelectedInstanceIds.end());
    if (shouldDeleteId(s_SelectedInstanceId))
        s_SelectedInstanceId = s_SelectedInstanceIds.empty() ? 0 : s_SelectedInstanceIds.front();
    ValidateSelection();
    s_TargetInstanceCount = static_cast<uint32_t>(s_SceneInstances.size());
    RebuildRenderInstancesFromSceneData();
    MarkInstancesDirty();
    return true;
}

// Deletes one nonzero instance ID through the common multi-delete path.
bool Scene::DeleteInstanceById(uint32_t instanceId)
{
    if (instanceId == 0)
        return false;

    return DeleteInstances({ instanceId });
}

// Duplicates selected root subtrees with fresh monotonic IDs and remapped internal parent links.
bool Scene::DuplicateInstances(const std::vector<uint32_t>& sourceInstanceIds, std::vector<uint32_t>& outCreatedInstanceIds)
{
    outCreatedInstanceIds.clear();

    std::vector<uint32_t> rootSourceIds;
    FilterRootInstanceIds(sourceInstanceIds, rootSourceIds);
    if (rootSourceIds.empty())
        return false;

    std::vector<uint32_t> orderedSourceIds;
    for (uint32_t rootId : rootSourceIds)
        AppendSubtreeInstanceIds(rootId, orderedSourceIds);
    if (orderedSourceIds.empty())
        return false;

    std::unordered_map<uint32_t, uint32_t> duplicatedIdMap;
    for (uint32_t sourceId : orderedSourceIds)
    {
        SceneInstance* source = FindSceneInstanceByIdMutable(sourceId);
        if (!source)
            continue;

        SceneInstance copy = *source;
        copy.instanceId = s_NextInstanceId++;
        copy.parentInstanceId = source->parentInstanceId;
        copy.name += "_Copy";
        s_SceneInstances.push_back(copy);
        duplicatedIdMap[sourceId] = copy.instanceId;
        outCreatedInstanceIds.push_back(copy.instanceId);
    }

    if (outCreatedInstanceIds.empty())
        return false;

    for (uint32_t sourceId : orderedSourceIds)
    {
        const auto duplicatedIt = duplicatedIdMap.find(sourceId);
        if (duplicatedIt == duplicatedIdMap.end())
            continue;

        SceneInstance* duplicate = FindSceneInstanceByIdMutable(duplicatedIt->second);
        SceneInstance* source = FindSceneInstanceByIdMutable(sourceId);
        if (!duplicate || !source)
            continue;

        const auto parentIt = duplicatedIdMap.find(source->parentInstanceId);
        if (parentIt != duplicatedIdMap.end())
            duplicate->parentInstanceId = parentIt->second;
    }

    s_SelectedInstanceId = outCreatedInstanceIds.front();
    s_SelectedInstanceIds = outCreatedInstanceIds;
    s_TargetInstanceCount = static_cast<uint32_t>(s_SceneInstances.size());
    RebuildRenderInstancesFromSceneData();
    MarkInstancesDirty();
    return true;
}

// Duplicates the current selection and selects all newly created instances.
void Scene::DuplicateSelectedInstance()
{
    std::vector<uint32_t> selectedIds = s_SelectedInstanceIds;
    if (selectedIds.empty() && s_SelectedInstanceId != 0)
        selectedIds.push_back(s_SelectedInstanceId);

    std::vector<uint32_t> createdIds;
    DuplicateInstances(selectedIds, createdIds);
}

// Creates an unrendered empty scene instance at the supplied local/root position.
void Scene::CreateEmpty(const DirectX::XMFLOAT3& position)
{
    CreatePrimitive(ScenePrimitive::Empty, position);
}

// Creates a hidden camera instance and makes it main only when no explicit main camera exists.
void Scene::CreateCamera(const DirectX::XMFLOAT3& position)
{
    SceneInstance instance{};
    instance.instanceId = s_NextInstanceId++;
    instance.parentInstanceId = 0;
    instance.name = std::format("Camera {}", instance.instanceId);
    instance.position = position;
    instance.rotation = { DirectX::XMConvertToRadians(20.0f), 0.0f, 0.0f };
    instance.scale = { 1.0f, 1.0f, 1.0f };
    instance.visible = false;
    instance.materialIndex = 0;
    instance.primitive = ScenePrimitive::Empty;
    instance.camera.enabled = true;
    instance.camera.isMain = !HasExplicitMainCamera();
    instance.camera.fovY = DirectX::XMConvertToRadians(60.0f);
    instance.camera.nearClip = 0.1f;
    instance.camera.farClip = 1000.0f;

    s_SceneInstances.push_back(instance);
    s_SelectedInstanceId = instance.instanceId;
    s_SelectedInstanceIds = { instance.instanceId };
    s_TargetInstanceCount = static_cast<uint32_t>(s_SceneInstances.size());
    RebuildRenderInstancesFromSceneData();
    MarkInstancesDirty();

    SceneInstance* createdInstance = s_SceneInstances.empty() ? nullptr : &s_SceneInstances.back();
    EmitSceneEvent(SceneEventType::EntityCreated, createdInstance, 1.3f);
    EmitSceneEvent(SceneEventType::EntitySelected, createdInstance, 0.8f);
}

// Replaces an existing instance name when both ID and name are valid.
bool Scene::RenameInstance(uint32_t instanceId, const std::string& newName)
{
    if (instanceId == 0 || newName.empty())
        return false;

    SceneInstance* instance = FindSceneInstanceByIdMutable(instanceId);
    if (!instance)
        return false;

    instance->name = newName;
    return true;
}

// Creates and selects a cube primitive.
void Scene::CreateCube(const DirectX::XMFLOAT3& position)
{
    CreatePrimitive(ScenePrimitive::Cube, position);
}

// Creates and selects a sphere primitive.
void Scene::CreateSphere(const DirectX::XMFLOAT3& position)
{
    CreatePrimitive(ScenePrimitive::Sphere, position);
}

// Creates and selects a plane primitive.
void Scene::CreatePlane(const DirectX::XMFLOAT3& position)
{
    CreatePrimitive(ScenePrimitive::Plane, position);
}

// Creates and selects a cylinder primitive.
void Scene::CreateCylinder(const DirectX::XMFLOAT3& position)
{
    CreatePrimitive(ScenePrimitive::Cylinder, position);
}

// Creates and selects a capsule primitive.
void Scene::CreateCapsule(const DirectX::XMFLOAT3& position)
{
    CreatePrimitive(ScenePrimitive::Capsule, position);
}

// Creates and selects a torus primitive.
void Scene::CreateTorus(const DirectX::XMFLOAT3& position)
{
    CreatePrimitive(ScenePrimitive::Torus, position);
}

// Creates and selects a cone primitive.
void Scene::CreateCone(const DirectX::XMFLOAT3& position)
{
    CreatePrimitive(ScenePrimitive::Cone, position);
}

// Creates a root primitive with a fresh ID, rebuilds instance data, and emits creation/selection events.
void Scene::CreatePrimitive(ScenePrimitive primitive, const DirectX::XMFLOAT3& position)
{
    SceneInstance instance{};
    instance.instanceId = s_NextInstanceId++;
    instance.parentInstanceId = 0;
    instance.name = std::format("{} {}", ScenePrimitiveToString(primitive), instance.instanceId);
    instance.position = position;
    instance.rotation = { 0.0f, 0.0f, 0.0f };
    instance.scale = { 1.0f, 1.0f, 1.0f };
    instance.visible = true;
    instance.materialIndex = 0;
    instance.primitive = primitive;

    s_SceneInstances.push_back(instance);
    s_SelectedInstanceId = instance.instanceId;
    s_SelectedInstanceIds = { instance.instanceId };
    s_TargetInstanceCount = static_cast<uint32_t>(s_SceneInstances.size());
    RebuildRenderInstancesFromSceneData();
    MarkInstancesDirty();

    SceneInstance* createdInstance = s_SceneInstances.empty() ? nullptr : &s_SceneInstances.back();
    EmitSceneEvent(SceneEventType::EntityCreated, createdInstance, 1.3f);
    EmitSceneEvent(SceneEventType::EntitySelected, createdInstance, 0.8f);
}

// Resets scene/settings state and creates one default main camera with ID allocation restarted at one.
void Scene::NewScene()
{
    SetSkyboxSettings({});
    SetVaultGameplaySettings({});
    s_SceneInstances.clear();
    s_Instances.clear();
    s_InstanceBounds.clear();
    s_VisibleInstanceIndices.clear();
    s_VisibleInstancesScratch.clear();
    s_SelectedInstanceId = 0;
    s_HoveredInstanceId = 0;
    s_SelectedInstanceIds.clear();
    s_TargetInstanceCount = 0;
    s_NextInstanceId = 1;
    s_SceneLayoutDirty = false;
    s_LastStats = {};
    s_SceneInstances.push_back(CreateDefaultMainCameraInstance(s_NextInstanceId++));
    MarkInstancesDirty();

    Logger::Log(LogLevel::Info, "Created new empty scene", "[Scene]");
}

// Converts the current selection into prefab-local records, preserving selected internal hierarchy and world-relative roots.
static bool BuildSelectedPrefabInstances(std::vector<SceneInstance>& outPrefabInstances)
{
    outPrefabInstances.clear();

    SceneInstance* selected = Scene::GetSelectedInstance();
    if (!selected)
        return false;

    const std::vector<uint32_t>& selectionIds = Scene::GetSelectedInstanceIds();
    std::vector<uint32_t> orderedSelectedIds;
    orderedSelectedIds.reserve(selectionIds.empty() ? 1u : selectionIds.size());
    const std::unordered_set<uint32_t> selectedIdSet(selectionIds.begin(), selectionIds.end());
    for (const SceneInstance& instance : Scene::GetInstances())
    {
        if ((selectionIds.empty() && instance.instanceId == selected->instanceId) ||
            (!selectionIds.empty() && selectedIdSet.contains(instance.instanceId)))
        {
            orderedSelectedIds.push_back(instance.instanceId);
        }
    }
    if (orderedSelectedIds.empty())
        orderedSelectedIds.push_back(selected->instanceId);

    DirectX::XMFLOAT3 anchorPosition = selected->position;
    if (selected->instanceId != 0)
    {
        DirectX::XMFLOAT4X4 anchorWorld{};
        SceneInstance anchorDecomposed = *selected;
        if (Scene::TryGetInstanceWorldMatrix(selected->instanceId, anchorWorld) &&
            DecomposeWorldToLocal(DirectX::XMLoadFloat4x4(&anchorWorld), anchorDecomposed))
        {
            anchorPosition = anchorDecomposed.position;
        }
    }

    std::unordered_map<uint32_t, uint32_t> prefabIdBySceneId;
    std::unordered_set<uint32_t> reservedPrefabIds;
    uint32_t nextPrefabId = 1;
    for (uint32_t sceneId : orderedSelectedIds)
    {
        SceneInstance* source = FindSceneInstanceByIdMutable(sceneId);
        if (source && source->prefabLocalInstanceId != 0 && reservedPrefabIds.insert(source->prefabLocalInstanceId).second)
            prefabIdBySceneId[sceneId] = source->prefabLocalInstanceId;
    }
    while (reservedPrefabIds.contains(nextPrefabId))
        ++nextPrefabId;
    for (uint32_t sceneId : orderedSelectedIds)
    {
        if (prefabIdBySceneId.contains(sceneId))
            continue;
        while (reservedPrefabIds.contains(nextPrefabId))
            ++nextPrefabId;
        prefabIdBySceneId[sceneId] = nextPrefabId;
        reservedPrefabIds.insert(nextPrefabId);
        ++nextPrefabId;
    }

    outPrefabInstances.reserve(orderedSelectedIds.size());
    for (uint32_t sceneId : orderedSelectedIds)
    {
        SceneInstance* source = FindSceneInstanceByIdMutable(sceneId);
        if (!source)
            continue;

        SceneInstance prefab = *source;
        prefab.prefabSourcePath.clear();
        prefab.instanceId = prefabIdBySceneId[sceneId];
        prefab.prefabLocalInstanceId = prefab.instanceId;

        const bool parentIsSelected = source->parentInstanceId != 0 && prefabIdBySceneId.contains(source->parentInstanceId);
        prefab.parentInstanceId = parentIsSelected ? prefabIdBySceneId[source->parentInstanceId] : 0;

        if (!parentIsSelected)
        {
            DirectX::XMFLOAT4X4 world{};
            SceneInstance worldDecomposed = prefab;
            if (Scene::TryGetInstanceWorldMatrix(sceneId, world) &&
                DecomposeWorldToLocal(DirectX::XMLoadFloat4x4(&world), worldDecomposed))
            {
                prefab.position = {
                    worldDecomposed.position.x - anchorPosition.x,
                    worldDecomposed.position.y - anchorPosition.y,
                    worldDecomposed.position.z - anchorPosition.z
                };
                prefab.rotation = worldDecomposed.rotation;
                prefab.scale = worldDecomposed.scale;
            }
        }

        outPrefabInstances.push_back(std::move(prefab));
    }

    return !outPrefabInstances.empty();
}

// Writes the current selection as a version-1 single-object or version-2 multi-instance prefab asset.
bool Scene::SaveSelectedAsPrefab(const std::string& path)
{
    SceneInstance* selected = GetSelectedInstance();
    if (!selected)
        return false;

    std::filesystem::path outPath(path);
    if (outPath.has_parent_path())
        std::filesystem::create_directories(outPath.parent_path());

    std::ofstream file(outPath, std::ios::trunc);
    if (!file.is_open())
        return false;

    std::vector<SceneInstance> prefabInstances;
    if (!BuildSelectedPrefabInstances(prefabInstances))
        return false;

    std::string category = InferPrefabCategoryFromPath(path);
    Scene::GetPrefabAssetCategory(path, category);
    std::vector<std::string> tags;
    Scene::GetPrefabAssetTags(path, tags);

    file << "{\n";
    file << "  \"prefabVersion\": " << (prefabInstances.size() > 1 ? 2 : 1) << ",\n";
    file << "  \"category\": \"" << EscapeJsonString(category) << "\",\n";
    file << "  \"tags\": " << BuildPrefabTagsJsonArray(tags) << ",\n";
    if (prefabInstances.size() == 1)
    {
        const SceneInstance& prefab = prefabInstances.front();
        file << "  \"name\": \"" << EscapeJsonString(prefab.name) << "\",\n";
        file << "  \"position\": [" << prefab.position.x << ", " << prefab.position.y << ", " << prefab.position.z << "],\n";
        file << "  \"rotation\": [" << prefab.rotation.x << ", " << prefab.rotation.y << ", " << prefab.rotation.z << "],\n";
        file << "  \"scale\": [" << prefab.scale.x << ", " << prefab.scale.y << ", " << prefab.scale.z << "],\n";
        file << "  \"active\": " << (prefab.activeSelf ? "true" : "false") << ",\n";
        file << "  \"visible\": " << (prefab.visible ? "true" : "false") << ",\n";
        file << "  \"material\": " << prefab.materialIndex << ",\n";
        file << "  \"primitive\": " << static_cast<int>(prefab.primitive) << ",\n";
        file << "  \"vaultType\": " << static_cast<int>(prefab.vaultType) << ",\n";
        file << "  \"cameraEnabled\": " << (prefab.camera.enabled ? "true" : "false") << ",\n";
        file << "  \"cameraMain\": " << (prefab.camera.isMain ? "true" : "false") << ",\n";
        file << "  \"cameraFovY\": " << prefab.camera.fovY << ",\n";
        file << "  \"cameraNearClip\": " << prefab.camera.nearClip << ",\n";
        file << "  \"cameraFarClip\": " << prefab.camera.farClip << "\n";
    }
    else
    {
        file << "  \"instances\": [\n";
        for (size_t i = 0; i < prefabInstances.size(); ++i)
        {
            WriteSceneInstanceJson(file, prefabInstances[i], true, 4);
            if (i + 1 < prefabInstances.size())
                file << ",";
            file << "\n";
        }
        file << "  ]\n";
    }
    file << "}\n";
    return file.good();
}

// Loads a prefab and resolves all inherited records into standalone instance data.
bool Scene::LoadPrefabAssetInstances(const std::string& path, std::vector<SceneInstance>& outInstances)
{
    return TryLoadPrefabAssetInstances(path, outInstances);
}

// Returns the normalized path of a prefab's optional base asset.
bool Scene::GetPrefabAssetBasePrefab(const std::string& path, std::string& outBasePrefabPath)
{
    return TryReadPrefabBaseReferenceRaw(path, outBasePrefabPath);
}

// Validates the asset's inheritance chain and optionally reports the repeated path.
bool Scene::HasCircularPrefabInheritance(const std::string& path, std::string* outCyclePath)
{
    return TryCollectPrefabInheritanceChain(path, outCyclePath);
}

// Reads a prefab category, falling back to its Assets/Prefabs directory-derived category.
bool Scene::GetPrefabAssetCategory(const std::string& path, std::string& outCategory)
{
    outCategory = InferPrefabCategoryFromPath(path);

    std::string content;
    if (!TryLoadPrefabAssetText(path, content))
        return false;

    std::string parsedCategory;
    if (TryReadJsonStringField(content, "\"category\"", parsedCategory))
        outCategory = NormalizePrefabCategory(std::move(parsedCategory));
    return true;
}

// Reads and normalizes a prefab's tags; output is cleared before attempting the load.
bool Scene::GetPrefabAssetTags(const std::string& path, std::vector<std::string>& outTags)
{
    outTags.clear();

    std::string content;
    if (!TryLoadPrefabAssetText(path, content))
        return false;

    std::vector<std::string> parsedTags;
    if (TryReadJsonStringArrayField(content, "\"tags\"", parsedTags))
        outTags = NormalizePrefabTags(parsedTags);
    return true;
}

// Updates only the category field in an existing prefab file.
bool Scene::SetPrefabAssetCategory(const std::string& path, const std::string& category)
{
    std::string content;
    if (!TryLoadPrefabAssetText(path, content))
        return false;
    if (!UpsertPrefabCategoryField(content, category))
        return false;
    return SavePrefabAssetText(path, content);
}

// Updates only the normalized tags field in an existing prefab file.
bool Scene::SetPrefabAssetTags(const std::string& path, const std::vector<std::string>& tags)
{
    std::string content;
    if (!TryLoadPrefabAssetText(path, content))
        return false;
    if (!UpsertPrefabTagsField(content, tags))
        return false;
    return SavePrefabAssetText(path, content);
}

// Writes a version-3 variant containing only properties that differ from its resolved base records.
bool Scene::SaveSelectedAsPrefabVariant(const std::string& path, const std::string& basePrefabPath)
{
    if (basePrefabPath.empty())
        return false;

    const std::string resolvedBasePrefabPath = std::filesystem::path(basePrefabPath).lexically_normal().string();
    std::string cyclePath;
    if (WouldPrefabReferenceCreateCycle(path, resolvedBasePrefabPath, &cyclePath))
        return false;

    std::vector<SceneInstance> prefabInstances;
    if (!BuildSelectedPrefabInstances(prefabInstances))
        return false;

    std::vector<SceneInstance> baseInstances;
    if (!TryLoadPrefabAssetInstances(resolvedBasePrefabPath, baseInstances) || baseInstances.empty())
        return false;

    std::vector<PrefabVariantInstance> variantInstances;
    for (const SceneInstance& prefabInstance : prefabInstances)
    {
        PrefabVariantInstance matchProbe{};
        matchProbe.Instance = prefabInstance;
        matchProbe.Instance.prefabLocalInstanceId = prefabInstance.instanceId;
        SceneInstance* baseIt = FindBestMatchingPrefabInstance(baseInstances, matchProbe);
        if (!baseIt)
            continue;

        PrefabVariantInstance variant{};
        variant.Instance = prefabInstance;
        variant.Instance.prefabSourcePath.clear();
        variant.Overrides.Name = (prefabInstance.name != baseIt->name);
        variant.Overrides.Position = !NearlyEqualFloat3(prefabInstance.position, baseIt->position);
        variant.Overrides.Rotation = !NearlyEqualFloat3(prefabInstance.rotation, baseIt->rotation);
        variant.Overrides.Scale = !NearlyEqualFloat3(prefabInstance.scale, baseIt->scale);
        variant.Overrides.Visible = (prefabInstance.visible != baseIt->visible);
        variant.Overrides.Material = (prefabInstance.materialIndex != baseIt->materialIndex);
        variant.Overrides.VaultType = (prefabInstance.vaultType != baseIt->vaultType);
        variant.Overrides.WorldLabelRenderingMode = prefabInstance.worldLabel.renderingMode != baseIt->worldLabel.renderingMode;
        variantInstances.push_back(std::move(variant));
    }

    if (variantInstances.empty())
        return false;

    std::filesystem::path outPath(path);
    if (outPath.has_parent_path())
        std::filesystem::create_directories(outPath.parent_path());

    std::ofstream file(outPath, std::ios::trunc);
    if (!file.is_open())
        return false;

    std::string category = InferPrefabCategoryFromPath(path);
    Scene::GetPrefabAssetCategory(path, category);
    std::vector<std::string> tags;
    Scene::GetPrefabAssetTags(path, tags);

    std::string relativeBasePrefab = std::filesystem::relative(std::filesystem::path(resolvedBasePrefabPath), outPath.parent_path()).generic_string();
    if (relativeBasePrefab.empty())
        relativeBasePrefab = resolvedBasePrefabPath;

    file << "{\n";
    file << "  \"prefabVersion\": 3,\n";
    file << "  \"category\": \"" << EscapeJsonString(category) << "\",\n";
    file << "  \"tags\": " << BuildPrefabTagsJsonArray(tags) << ",\n";
    file << "  \"basePrefab\": \"" << EscapeJsonString(relativeBasePrefab) << "\",\n";
    file << "  \"instances\": [\n";
    for (size_t i = 0; i < variantInstances.size(); ++i)
    {
        WritePrefabVariantInstanceJson(file, variantInstances[i], 4);
        if (i + 1 < variantInstances.size())
            file << ",";
        file << "\n";
    }
    file << "  ]\n";
    file << "}\n";
    return file.good();
}

// Loads prefab records, assigns fresh scene IDs, remaps internal parents, offsets roots, and selects the result.
bool Scene::InstantiatePrefab(const std::string& path, const DirectX::XMFLOAT3& position)
{
    std::vector<SceneInstance> prefabInstances;
    if (!TryLoadPrefabAssetInstances(path, prefabInstances) || prefabInstances.empty())
        return false;

    std::unordered_map<uint32_t, uint32_t> instantiatedIdByPrefabId;
    std::vector<uint32_t> newSelection;
    newSelection.reserve(prefabInstances.size());
    const size_t newInstancesBegin = s_SceneInstances.size();

    for (size_t i = 0; i < prefabInstances.size(); ++i)
    {
        SceneInstance instance = prefabInstances[i];
        const uint32_t prefabId = instance.instanceId != 0 ? instance.instanceId : static_cast<uint32_t>(i + 1u);
        instance.instanceId = s_NextInstanceId++;
        instance.prefabLocalInstanceId = prefabId;
        instantiatedIdByPrefabId[prefabId] = instance.instanceId;
        newSelection.push_back(instance.instanceId);
        instance.prefabSourcePath = path;
        if (instance.parentInstanceId == 0)
        {
            instance.position.x += position.x;
            instance.position.y += position.y;
            instance.position.z += position.z;
        }
        if (instance.name.empty())
            instance.name = MakeSceneInstanceName(instance.instanceId);
        s_SceneInstances.push_back(instance);
    }

    for (size_t i = newInstancesBegin; i < s_SceneInstances.size(); ++i)
    {
        SceneInstance& instance = s_SceneInstances[i];
        if (instance.prefabSourcePath != path)
            continue;
        auto it = instantiatedIdByPrefabId.find(instance.parentInstanceId);
        if (it != instantiatedIdByPrefabId.end())
            instance.parentInstanceId = it->second;
    }

    s_SelectedInstanceId = newSelection.empty() ? 0 : newSelection.front();
    s_SelectedInstanceIds = std::move(newSelection);
    s_TargetInstanceCount = static_cast<uint32_t>(s_SceneInstances.size());
    RebuildRenderInstancesFromSceneData();
    MarkInstancesDirty();
    Logger::Log(LogLevel::Info, std::format("Instantiated prefab: {}", path), "[Scene]");
    return true;
}

// Saves the selected prefab instance back to its source, preserving variant inheritance when applicable.
bool Scene::ApplySelectedToPrefab()
{
    SceneInstance* selected = GetSelectedInstance();
    if (!selected || selected->prefabSourcePath.empty())
        return false;

    std::string basePrefabPath;
    if (GetPrefabAssetBasePrefab(selected->prefabSourcePath, basePrefabPath) && !basePrefabPath.empty())
        return SaveSelectedAsPrefabVariant(selected->prefabSourcePath, basePrefabPath);

    return SaveSelectedAsPrefab(selected->prefabSourcePath);
}

// Applies one supported property to the selected source prefab or variant and rewrites that asset.
bool Scene::ApplySelectedPrefabProperty(PrefabProperty property)
{
    SceneInstance* selected = GetSelectedInstance();
    if (!selected || selected->prefabSourcePath.empty())
        return false;

    SceneInstance prefab{};
    if (!TryLoadPrefabForInstance(*selected, prefab))
        return false;

    std::string basePrefabPath;
    const bool isVariant = GetPrefabAssetBasePrefab(selected->prefabSourcePath, basePrefabPath) && !basePrefabPath.empty();

    switch (property)
    {
    case PrefabProperty::Name:
        prefab.name = selected->name;
        break;
    case PrefabProperty::Rotation:
        prefab.rotation = selected->rotation;
        break;
    case PrefabProperty::Scale:
        prefab.scale = selected->scale;
        break;
    case PrefabProperty::Visible:
        prefab.visible = selected->visible;
        break;
    case PrefabProperty::Material:
        prefab.materialIndex = selected->materialIndex;
        break;
    case PrefabProperty::VaultType:
        prefab.vaultType = selected->vaultType;
        break;
    case PrefabProperty::WorldLabelRenderingMode:
        prefab.worldLabel.renderingMode = selected->worldLabel.renderingMode;
        break;
    default:
        return false;
    }

    if (isVariant)
    {
        if (!SaveSelectedAsPrefabVariant(selected->prefabSourcePath, basePrefabPath))
            return false;

        Logger::Log(LogLevel::Info, std::format("Applied prefab property to variant: {}", selected->prefabSourcePath), "[Scene]");
        return true;
    }

    if (!SavePrefabAsset(selected->prefabSourcePath, prefab))
        return false;

    Logger::Log(LogLevel::Info, std::format("Applied prefab property to: {}", selected->prefabSourcePath), "[Scene]");
    return true;
}

// Replaces the selected instance with its source values while retaining runtime ID, parent, source path, and position.
bool Scene::RevertSelectedToPrefab()
{
    SceneInstance* selected = GetSelectedInstance();
    if (!selected || selected->prefabSourcePath.empty())
        return false;

    SceneInstance prefab{};
    if (!TryLoadPrefabForInstance(*selected, prefab))
        return false;

    const uint32_t instanceId = selected->instanceId;
    const uint32_t parentId = selected->parentInstanceId;
    const std::string prefabPath = selected->prefabSourcePath;
    const DirectX::XMFLOAT3 preservedPosition = selected->position;

    *selected = prefab;
    selected->instanceId = instanceId;
    selected->parentInstanceId = parentId;
    selected->prefabSourcePath = prefabPath;
    selected->position = preservedPosition;

    RebuildRenderInstancesFromSceneData();
    MarkInstancesDirty();
    return true;
}

// Restores one property from the selected instance's resolved source prefab.
bool Scene::RevertSelectedPrefabProperty(PrefabProperty property)
{
    SceneInstance* selected = GetSelectedInstance();
    if (!selected || selected->prefabSourcePath.empty())
        return false;

    SceneInstance prefab{};
    if (!TryLoadPrefabForInstance(*selected, prefab))
        return false;

    switch (property)
    {
    case PrefabProperty::Name:
        selected->name = prefab.name;
        break;
    case PrefabProperty::Rotation:
        selected->rotation = prefab.rotation;
        break;
    case PrefabProperty::Scale:
        selected->scale = prefab.scale;
        break;
    case PrefabProperty::Visible:
        selected->visible = prefab.visible;
        break;
    case PrefabProperty::Material:
        selected->materialIndex = prefab.materialIndex;
        break;
    case PrefabProperty::VaultType:
        selected->vaultType = prefab.vaultType;
        break;
    case PrefabProperty::WorldLabelRenderingMode:
        selected->worldLabel.renderingMode = prefab.worldLabel.renderingMode;
        break;
    default:
        return false;
    }

    RebuildRenderInstancesFromSceneData();
    MarkInstancesDirty();
    return true;
}

// Removes prefab source links from selected instances and their descendants without changing their transforms.
bool Scene::UnpackSelectedPrefabs()
{
    if (s_SelectedInstanceIds.empty() && s_SelectedInstanceId == 0)
        return false;

    std::unordered_set<uint32_t> unpackIds(s_SelectedInstanceIds.begin(), s_SelectedInstanceIds.end());
    if (s_SelectedInstanceId != 0)
        unpackIds.insert(s_SelectedInstanceId);

    for (const SceneInstance& instance : s_SceneInstances)
    {
        for (uint32_t selectedId : s_SelectedInstanceIds)
        {
            if (selectedId != 0 && IsDescendantOf(instance.instanceId, selectedId))
            {
                unpackIds.insert(instance.instanceId);
                break;
            }
        }
    }

    bool changed = false;
    for (SceneInstance& instance : s_SceneInstances)
    {
        if (!unpackIds.contains(instance.instanceId) || instance.prefabSourcePath.empty())
            continue;
        instance.prefabSourcePath.clear();
        changed = true;
    }

    if (!changed)
        return false;

    RebuildRenderInstancesFromSceneData();
    MarkInstancesDirty();
    return true;
}

// Compares an instantiated record with its resolved source and reports property-level overrides.
bool Scene::TryGetPrefabOverrideState(uint32_t instanceId, PrefabOverrideState& outState)
{
    outState = {};

    const SceneInstance* instance = FindSceneInstanceByIdConst(instanceId);
    if (!instance || instance->prefabSourcePath.empty())
        return false;

    SceneInstance prefab{};
    if (!TryLoadPrefabForInstance(*instance, prefab))
        return false;

    outState.name = (instance->name != prefab.name);
    outState.rotation = !NearlyEqualFloat3(instance->rotation, prefab.rotation);
    outState.scale = !NearlyEqualFloat3(instance->scale, prefab.scale);
    outState.visible = (instance->visible != prefab.visible);
    outState.material = (instance->materialIndex != prefab.materialIndex);
    outState.vaultType = (instance->vaultType != prefab.vaultType);
    outState.worldLabelRenderingMode = instance->worldLabel.renderingMode != prefab.worldLabel.renderingMode;
    return true;
}

// Serializes settings and every scene instance, including stable IDs, parent IDs, and local transforms.
std::string Scene::SerializeToString()
{
    std::ostringstream out;
    out << "{\n  \"sceneVersion\": 1,\n";
    out << "  \"skyboxEnabled\": " << (g_SceneSkyboxSettings.enabled ? "true" : "false") << ",\n";
    out << "  \"skyboxUseCubemap\": " << (g_SceneSkyboxSettings.useCubemap ? "true" : "false") << ",\n";
    out << "  \"skyboxBuiltInPreset\": \"" << EscapeJsonString(g_SceneSkyboxSettings.builtInPreset) << "\",\n";
    out << "  \"skyboxTexture\": \"" << EscapeJsonString(g_SceneSkyboxSettings.texturePath) << "\",\n";
    out << "  \"skyboxCubemapPosX\": \"" << EscapeJsonString(g_SceneSkyboxSettings.cubemapFacePaths[0]) << "\",\n";
    out << "  \"skyboxCubemapNegX\": \"" << EscapeJsonString(g_SceneSkyboxSettings.cubemapFacePaths[1]) << "\",\n";
    out << "  \"skyboxCubemapPosY\": \"" << EscapeJsonString(g_SceneSkyboxSettings.cubemapFacePaths[2]) << "\",\n";
    out << "  \"skyboxCubemapNegY\": \"" << EscapeJsonString(g_SceneSkyboxSettings.cubemapFacePaths[3]) << "\",\n";
    out << "  \"skyboxCubemapPosZ\": \"" << EscapeJsonString(g_SceneSkyboxSettings.cubemapFacePaths[4]) << "\",\n";
    out << "  \"skyboxCubemapNegZ\": \"" << EscapeJsonString(g_SceneSkyboxSettings.cubemapFacePaths[5]) << "\",\n";
    out << "  \"skyboxTint\": [" << g_SceneSkyboxSettings.tint.x << ", " << g_SceneSkyboxSettings.tint.y << ", " << g_SceneSkyboxSettings.tint.z << "],\n";
    out << "  \"skyboxIntensity\": " << g_SceneSkyboxSettings.intensity << ",\n";
    out << "  \"skyboxExposure\": " << g_SceneSkyboxSettings.exposure << ",\n";
    out << "  \"skyboxRotationDegrees\": " << g_SceneSkyboxSettings.rotationDegrees << ",\n";
    out << "  \"skyboxVerticalRotationDegrees\": " << g_SceneSkyboxSettings.verticalRotationDegrees << ",\n";
    out << "  \"skyboxHorizonOffset\": " << g_SceneSkyboxSettings.horizonOffset << ",\n";
    out << "  \"vaultNodeDecayDuration\": " << g_VaultGameplaySettings.nodeDecayDuration << ",\n";
    out << "  \"vaultNodeDecayWarningSeconds\": " << g_VaultGameplaySettings.nodeDecayWarningSeconds << ",\n";
    out << "  \"vaultMaxDecayedNodes\": " << g_VaultGameplaySettings.maxDecayedNodes << ",\n";
    out << "  \"instances\": [\n";
    for (size_t i = 0; i < s_SceneInstances.size(); ++i)
    {
        const SceneInstance& inst = s_SceneInstances[i];
        out << "    {\n";
        out << "      \"id\": " << inst.instanceId << ",\n";
        out << "      \"parent\": " << inst.parentInstanceId << ",\n";
        out << "      \"prefabLocalId\": " << inst.prefabLocalInstanceId << ",\n";
        out << "      \"name\": \"" << EscapeJsonString(inst.name) << "\",\n";
        out << "      \"prefabSource\": \"" << EscapeJsonString(inst.prefabSourcePath) << "\",\n";
        out << "      \"position\": [" << inst.position.x << ", " << inst.position.y << ", " << inst.position.z << "],\n";
        out << "      \"rotation\": [" << inst.rotation.x << ", " << inst.rotation.y << ", " << inst.rotation.z << "],\n";
        out << "      \"scale\": [" << inst.scale.x << ", " << inst.scale.y << ", " << inst.scale.z << "],\n";
        out << "      \"active\": " << (inst.activeSelf ? "true" : "false") << ",\n";
        out << "      \"visible\": " << (inst.visible ? "true" : "false") << ",\n";
        out << "      \"material\": " << inst.materialIndex << ",\n";
        out << "      \"primitive\": " << static_cast<int>(inst.primitive) << ",\n";
        out << "      \"vaultType\": " << static_cast<int>(inst.vaultType) << ",\n";
        out << "      \"cameraEnabled\": " << (inst.camera.enabled ? "true" : "false") << ",\n";
        out << "      \"cameraMain\": " << (inst.camera.isMain ? "true" : "false") << ",\n";
        out << "      \"cameraFovY\": " << inst.camera.fovY << ",\n";
        out << "      \"cameraNearClip\": " << inst.camera.nearClip << ",\n";
        out << "      \"cameraFarClip\": " << inst.camera.farClip << ",\n";
        out << "      \"worldLabelEnabled\": " << (inst.worldLabel.enabled ? "true" : "false") << ",\n";
        out << "      \"worldLabelText\": \"" << EscapeJsonString(inst.worldLabel.text) << "\",\n";
        out << "      \"worldLabelColor\": [" << inst.worldLabel.color.x << ", " << inst.worldLabel.color.y << ", " << inst.worldLabel.color.z << ", " << inst.worldLabel.color.w << "],\n";
        out << "      \"worldLabelScale\": " << inst.worldLabel.worldScale << ",\n";
        out << "      \"worldLabelOffset\": [" << inst.worldLabel.localOffset.x << ", " << inst.worldLabel.localOffset.y << ", " << inst.worldLabel.localOffset.z << "],\n";
        out << "      \"worldLabelVisible\": " << (inst.worldLabel.visible ? "true" : "false") << ",\n";
        out << "      \"worldLabelRenderingMode\": " << static_cast<int>(inst.worldLabel.renderingMode) << "\n";
        out << "    }";
        if (i + 1 < s_SceneInstances.size())
            out << ",";
        out << "\n";
    }
    out << "  ]\n}\n";
    return out.str();
}

// Replaces scene state from serialized content, restores settings, repairs IDs, and supplies a fallback camera.
bool Scene::LoadFromString(const std::string& content)
{
    SceneSkyboxSettings loadedSkyboxSettings{};
    TryReadJsonStringField(content, "\"skyboxBuiltInPreset\"", loadedSkyboxSettings.builtInPreset);
    TryReadJsonStringField(content, "\"skyboxTexture\"", loadedSkyboxSettings.texturePath);
    TryReadJsonBoolField(content, "\"skyboxEnabled\"", loadedSkyboxSettings.enabled);
    TryReadJsonBoolField(content, "\"skyboxUseCubemap\"", loadedSkyboxSettings.useCubemap);
    TryReadJsonStringField(content, "\"skyboxCubemapPosX\"", loadedSkyboxSettings.cubemapFacePaths[0]);
    TryReadJsonStringField(content, "\"skyboxCubemapNegX\"", loadedSkyboxSettings.cubemapFacePaths[1]);
    TryReadJsonStringField(content, "\"skyboxCubemapPosY\"", loadedSkyboxSettings.cubemapFacePaths[2]);
    TryReadJsonStringField(content, "\"skyboxCubemapNegY\"", loadedSkyboxSettings.cubemapFacePaths[3]);
    TryReadJsonStringField(content, "\"skyboxCubemapPosZ\"", loadedSkyboxSettings.cubemapFacePaths[4]);
    TryReadJsonStringField(content, "\"skyboxCubemapNegZ\"", loadedSkyboxSettings.cubemapFacePaths[5]);
    TryReadJsonFloatField(content, "\"skyboxIntensity\"", loadedSkyboxSettings.intensity);
    TryReadJsonFloatField(content, "\"skyboxExposure\"", loadedSkyboxSettings.exposure);
    TryReadJsonFloatField(content, "\"skyboxRotationDegrees\"", loadedSkyboxSettings.rotationDegrees);
    TryReadJsonFloatField(content, "\"skyboxVerticalRotationDegrees\"", loadedSkyboxSettings.verticalRotationDegrees);
    TryReadJsonFloatField(content, "\"skyboxHorizonOffset\"", loadedSkyboxSettings.horizonOffset);
    TryReadJsonFloat3ArrayField(content, "\"skyboxTint\"", loadedSkyboxSettings.tint);
    SetSkyboxSettings(loadedSkyboxSettings);

    VaultGameplaySettings loadedVaultGameplaySettings{};
    TryReadJsonFloatField(content, "\"vaultNodeDecayDuration\"", loadedVaultGameplaySettings.nodeDecayDuration);
    TryReadJsonFloatField(content, "\"vaultNodeDecayWarningSeconds\"", loadedVaultGameplaySettings.nodeDecayWarningSeconds);
    float maxDecayedNodesAsFloat = static_cast<float>(loadedVaultGameplaySettings.maxDecayedNodes);
    if (TryReadJsonFloatField(content, "\"vaultMaxDecayedNodes\"", maxDecayedNodesAsFloat))
        loadedVaultGameplaySettings.maxDecayedNodes = static_cast<int>(std::round(maxDecayedNodesAsFloat));
    SetVaultGameplaySettings(loadedVaultGameplaySettings);

    s_SceneInstances.clear();
    s_SelectedInstanceId = 0;
    s_HoveredInstanceId = 0;
    s_SelectedInstanceIds.clear();

    size_t searchPos = 0;
    uint32_t maxId = 0;
    while ((searchPos = content.find("\"id\"", searchPos)) != std::string::npos)
    {
        const size_t objectBegin = content.rfind('{', searchPos);
        const size_t objectEnd = content.find('}', searchPos);
        if (objectBegin == std::string::npos || objectEnd == std::string::npos)
            break;

        SceneInstance inst{};
        if (!ParseSceneInstanceFromJson(content.substr(objectBegin, objectEnd - objectBegin + 1), inst, true))
            break;

        s_SceneInstances.push_back(inst);
        maxId = (std::max)(maxId, inst.instanceId);
        searchPos = objectEnd + 1;
    }

    s_NextInstanceId = maxId + 1;
    if (!HasAnyEnabledCamera())
        s_SceneInstances.push_back(CreateDefaultMainCameraInstance(s_NextInstanceId++));
    s_TargetInstanceCount = static_cast<uint32_t>(s_SceneInstances.size());
    s_SceneLayoutDirty = false;
    ValidateSelection();
    RebuildRenderInstancesFromSceneData();
    MarkInstancesDirty();
    return true;
}

// Creates parent directories and writes SerializeToString() to a scene file.
bool Scene::SaveToFile(const std::string& path)
{
    std::filesystem::path outPath(path);
    if (outPath.has_parent_path())
        std::filesystem::create_directories(outPath.parent_path());

    std::ofstream file(outPath, std::ios::trunc);
    if (!file.is_open())
    {
        Logger::Log(LogLevel::Error, std::format("Failed to open scene file for save: {}", path), "[Scene]");
        return false;
    }

    file << SerializeToString();
    if (!file.good())
        return false;

    Logger::Log(LogLevel::Info, std::format("Saved scene: {}", path), "[Scene]");
    return true;
}

// Reads a scene file and delegates parsing/state replacement to LoadFromString().
bool Scene::LoadFromFile(const std::string& path)
{
    std::ifstream file(path);
    if (!file.is_open())
    {
        Logger::Log(LogLevel::Error, std::format("Failed to open scene file for load: {}", path), "[Scene]");
        return false;
    }

    const std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (!LoadFromString(content))
        return false;

    Logger::Log(LogLevel::Info, std::format("Loaded scene: {}", path), "[Scene]");
    return true;
}

// Initializes non-render scene resources, instance storage, default textures/materials, and PSOs.
void Scene::InitializeResources(ID3D12Device* device)
{
    Graphics::GetInstance().AssertNotInRender("Scene::InitializeResources()");

    if (!device)
        return;

    EnsureInstancesInitialized();
    RebuildRenderInstancesFromSceneData();
    EnsureInstanceBufferDefault(device, (UINT)s_Instances.size());
    (void)TextureManager::GetInstance().GetWhiteTexture();
    EnsureTestSceneMaterial();
    EnsureSceneResources(device);
}

// Records scene rendering into the caller-owned open command list; it does not own list lifecycle,
// render-target transitions, fences, or camera lifetime.
void Scene::Render(const SceneRenderContext& ctx)
{
    s_LastStats = {};

    // ====================================================================
    // Phase 4A: PASS BOUNDARY & OWNERSHIP NOTES
    // ====================================================================

    // This function is a CONSUMER of the command list, not an owner.
    // It must NOT:
    //   - Open or close the command list
    //   - Transition the main window backbuffer
    //   - Signal fences or flush the GPU
    //   - Assume any specific GPU state (PSO, heaps, viewports)
    //
    // Ownership:
    //   - Scene RT transitions: owned by Graphics::RenderSceneToTarget()
    //   - Command list lifecycle: owned by Graphics::BeginFrame/EndFrame()
    //   - Camera data: owned by CameraSystem, read-only here via ctx.camera
    //
    // State assumptions:
    //   - Command list is open and recording
    //   - Scene RT is in RENDER_TARGET state (set by caller)
    //   - g_SRVHeap may or may not be bound (we re-bind defensively)
    //
    // ImGui bleed: ImGui may have left PSO/heap/viewport bound. We reset all.
       // ====================================================================

    if (!ctx.device || !ctx.commandList)
    {
        if (!g_loggedInvalidCtx)
        {
            Logger::Log(LogLevel::Error, "Scene::Render called with null device/commandList", "[Scene]");
            g_loggedInvalidCtx = true;
        }
        return;
    }

    if (!ctx.camera)
    {
        if (!g_loggedMissingCamera)
        {
            Logger::Log(LogLevel::Error, "Phase 3C: Scene::Render missing ctx.camera (camera ownership not wired)", "[Scene]");
            g_loggedMissingCamera = true;
        }
        return;
    }

    g_LastRenderCameraData = *ctx.camera;
    g_HasLastRenderCameraData = true;

    EnsureInstancesInitialized();
    RebuildRenderInstancesFromSceneData();
    UpdateGridGeometry(ctx.device);

#ifndef NDEBUG
    {
        static auto s_initLogLast = std::chrono::steady_clock::now() - std::chrono::seconds(10);
        const auto nowInit = std::chrono::steady_clock::now();
        if (nowInit - s_initLogLast >= std::chrono::seconds(1))
        {
            s_initLogLast = nowInit;
            Logger::Log(LogLevel::Debug,
                std::format("[Scene] EnsureInstancesInitialized | instances={} bounds={}", s_Instances.size(), s_InstanceBounds.size()),
                "[Scene]");
        }
    }
#endif

    EnsureSceneObjectsInitialized();
    if (!g_loggedPhase45)
    {
        g_loggedPhase45 = true;
        Logger::Log(LogLevel::Info, "[Scene] Phase 4A.5 multi-instance rendering active");
    }

    // Clamp to guard against accidental invalid sizes.
    constexpr uint32_t kMin = 1u;
    constexpr uint32_t kMax = 16384u;

    const uint32_t w = (std::min)(kMax, (std::max)(kMin, ctx.viewportWidth));
    const uint32_t h = (std::min)(kMax, (std::max)(kMin, ctx.viewportHeight));

    // Never create GPU resources during the render phase.
    // Scene resources must be created from a non-render phase (e.g. Graphics::Initialize / BeginFrame).
    if (!IsReady())
        return;

    // Phase 4A.5: compute view-projection (NOT transposed).
    DirectX::XMMATRIX viewProj;
    DirectX::XMFLOAT4X4 viewProjF{};
    {
        using namespace DirectX;
        const XMMATRIX view = XMLoadFloat4x4(&ctx.camera->view);
        const XMMATRIX proj = XMLoadFloat4x4(&ctx.camera->proj);
        viewProj = XMMatrixMultiply(view, proj);

        XMStoreFloat4x4(&viewProjF, viewProj);

        DirectX::XMFLOAT4X4 viewStore{};
        DirectX::XMFLOAT4X4 projStore{};
        DirectX::XMFLOAT4X4 viewProjStore{};
        DirectX::XMFLOAT4X4 invViewProjStore{};
        XMStoreFloat4x4(&viewStore, XMMatrixTranspose(view));
        XMStoreFloat4x4(&projStore, XMMatrixTranspose(proj));
        XMStoreFloat4x4(&viewProjStore, XMMatrixTranspose(viewProj));
        XMStoreFloat4x4(&invViewProjStore, XMMatrixTranspose(XMMatrixInverse(nullptr, viewProj)));

        memcpy(g_scene.cbData.sceneView, &viewStore, sizeof(float) * 16);
        memcpy(g_scene.cbData.sceneProjection, &projStore, sizeof(float) * 16);
        memcpy(g_scene.cbData.sceneViewProjection, &viewProjStore, sizeof(float) * 16);
        memcpy(g_scene.cbData.sceneInvViewProjection, &invViewProjStore, sizeof(float) * 16);

        g_scene.cbData.sceneCameraPosition[0] = ctx.camera->position.x;
        g_scene.cbData.sceneCameraPosition[1] = ctx.camera->position.y;
        g_scene.cbData.sceneCameraPosition[2] = ctx.camera->position.z;
        g_scene.cbData.sceneNearZ = ctx.camera->nearZ;
        g_scene.cbData.sceneFarZ = ctx.camera->farZ;
        g_scene.cbData.sceneFovY = ctx.camera->fovY;
        g_scene.cbData.sceneAspect = ctx.camera->aspect;
        g_scene.cbData.sceneViewportSize[0] = (float)(ctx.viewportWidth ? ctx.viewportWidth : 1u);
        g_scene.cbData.sceneViewportSize[1] = (float)(ctx.viewportHeight ? ctx.viewportHeight : 1u);
        g_scene.cbData.sceneInvViewportSize[0] = 1.0f / g_scene.cbData.sceneViewportSize[0];
        g_scene.cbData.sceneInvViewportSize[1] = 1.0f / g_scene.cbData.sceneViewportSize[1];
        g_scene.cbData.sceneGridFadeDistance = g_SceneGridSettings.fadeDistance;
        g_scene.cbData.sceneGridVisibility = g_SceneGridSettings.visibility;
        g_scene.cbData.sceneGridMajorLineBoost = g_SceneGridSettings.majorLineBoost;
        g_scene.cbData.sceneGridAxisEmphasis = g_SceneGridSettings.axisEmphasis;
        g_scene.cbData.sceneFlags = 0;
        if (g_SceneGridSettings.fadeEnabled)
            g_scene.cbData.sceneFlags |= 1u << 0;
        if (g_SceneGridSettings.majorLinesEnabled)
            g_scene.cbData.sceneFlags |= 1u << 1;
        g_scene.cbData.sceneDebugParams[0] = g_engineInstance ? (float)g_engineInstance->GetEditorState().sceneDebugViewMode : 0.0f;

        const Graphics::DirectionalLight& light = Graphics::GetInstance().GetDirectionalLight();
        using namespace DirectX;
        XMFLOAT3 lightDir = light.direction;
        if (fabsf(lightDir.x) < 1e-4f && fabsf(lightDir.y) < 1e-4f && fabsf(lightDir.z) < 1e-4f)
            lightDir = { 0.5f, -1.0f, 0.3f };
        const XMVECTOR lightDirVec = XMVector3Normalize(XMLoadFloat3(&lightDir));
        XMStoreFloat3(&lightDir, lightDirVec);

        g_scene.cbData.sceneLightDirection[0] = lightDir.x;
        g_scene.cbData.sceneLightDirection[1] = lightDir.y;
        g_scene.cbData.sceneLightDirection[2] = lightDir.z;
        g_scene.cbData.sceneLightIntensity = light.intensity;
        g_scene.cbData.sceneLightColor[0] = light.color.x;
        g_scene.cbData.sceneLightColor[1] = light.color.y;
        g_scene.cbData.sceneLightColor[2] = light.color.z;
        const float skyTintAverage = (g_SceneSkyboxSettings.tint.x + g_SceneSkyboxSettings.tint.y + g_SceneSkyboxSettings.tint.z) / 3.0f;
        const float skyAmbientBoost = (g_SceneSkyboxSettings.enabled ? g_SceneSkyboxSettings.intensity * 0.08f * skyTintAverage : 0.0f);
        g_scene.cbData.sceneAmbientIntensity = light.ambient + skyAmbientBoost;
        g_scene.cbData.sceneShadowParams[0] = DirectX::XMConvertToRadians(g_SceneSkyboxSettings.rotationDegrees);
        g_scene.cbData.sceneReserved[0] = g_SceneSkyboxSettings.tint.x;
        g_scene.cbData.sceneReserved[1] = g_SceneSkyboxSettings.tint.y;
        g_scene.cbData.sceneReserved[2] = g_SceneSkyboxSettings.tint.z;
        g_scene.cbData.sceneReserved[3] = g_SceneSkyboxSettings.intensity;
    }

    (void)viewProjF;

    // Editor scene view: prefer stable authoring visibility over aggressive frustum culling.
    // Hidden objects still stay hidden, but visible scene objects are all rendered so they do
    // not pop in/out while moving the camera or editing transforms.
    const bool useEditorAuthoringVisibility = !g_engineInstance || !g_engineInstance->GetEditorState().enableSceneViewCulling;

    s_VisibleInstanceIndices.clear();
    s_VisibleInstanceIndices.reserve(s_InstanceBounds.size());

    if (useEditorAuthoringVisibility)
    {
        // Editor scene view: prefer stable authoring visibility over aggressive frustum culling.
        // Hidden objects still stay hidden, but visible scene objects are all rendered so they do
        // not pop in/out while moving the camera or editing transforms.
        for (UINT i = 0; i < (UINT)s_InstanceBounds.size(); ++i)
        {
            if (i >= s_SceneInstances.size() || !s_SceneInstances[i].visible ||
                !IsInstanceActiveInHierarchy(s_SceneInstances[i].instanceId))
                continue;
            s_VisibleInstanceIndices.push_back(i);
        }
    }
    else
    {
        const Frustum fr = BuildFrustumFromViewProj(viewProjF);
        constexpr float kCullingRadiusPadding = 0.08f;
        constexpr float kCullingMinPadding = 0.05f;

        for (UINT i = 0; i < (UINT)s_InstanceBounds.size(); ++i)
        {
            if (i >= s_SceneInstances.size() || !s_SceneInstances[i].visible ||
                !IsInstanceActiveInHierarchy(s_SceneInstances[i].instanceId))
                continue;

            const uint32_t instanceId = s_SceneInstances[i].instanceId;
            if (IsInstanceSelected(instanceId))
            {
                s_VisibleInstanceIndices.push_back(i);
                continue;
            }

            Sphere cullSphere = s_InstanceBounds[i];
            cullSphere.Radius += (std::max)(kCullingMinPadding, cullSphere.Radius * kCullingRadiusPadding);
            if (SphereInsideFrustum(cullSphere, fr))
                s_VisibleInstanceIndices.push_back(i);
        }
    }

#ifndef NDEBUG
    static auto s_lastVisibleLog = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    const auto nowVis = std::chrono::steady_clock::now();
    if (nowVis - s_lastVisibleLog >= std::chrono::seconds(1))
    {
        s_lastVisibleLog = nowVis;
        Logger::Log(LogLevel::Debug,
            "[Culling] Visible instances = " + std::to_string(s_VisibleInstanceIndices.size()) +
            " / " + std::to_string(s_InstanceBounds.size()),
            "[Scene]");
    }
#endif

    // CP11-D: build contiguous visible instance buffer (CPU scratch)
    s_VisibleInstancesScratch.clear();
    s_VisibleInstancesScratch.reserve(s_VisibleInstanceIndices.size());
    for (UINT idx : s_VisibleInstanceIndices)
    {
        if (idx < s_Instances.size())
        {
            InstanceData inst = s_Instances[idx];
            s_VisibleInstancesScratch.push_back(inst);
        }
    }

    s_LastStats.totalObjects = static_cast<uint32_t>(s_SceneInstances.size());
    s_LastStats.visibleObjects = static_cast<uint32_t>(s_VisibleInstancesScratch.size());

    if (s_InstanceBufferDefault && !s_VisibleInstancesScratch.empty())
    {
        void* mapped = nullptr;
        const HRESULT hrMap = s_InstanceBufferDefault->Map(0, nullptr, &mapped);
        if (SUCCEEDED(hrMap) && mapped)
        {
            const size_t bytes = sizeof(InstanceData) * s_VisibleInstancesScratch.size();
            std::memcpy(mapped, s_VisibleInstancesScratch.data(), bytes);
            s_InstanceBufferDefault->Unmap(0, nullptr);
        }
        else
        {
            Logger::Log(LogLevel::Error, std::format(
                "[Scene] Failed to map instance buffer for visible upload HR=0x{:08X}",
                (UINT)hrMap), "[Scene]");
        }
    }

    // ---------------------------
    // Explicit state setup (no ImGui bleed)
    // ---------------------------
    ID3D12DescriptorHeap* heaps[] = { g_SRVHeap };
    if (g_SRVHeap)
        ctx.commandList->SetDescriptorHeaps(1, heaps);

    D3D12_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = (float)w;
    vp.Height = (float)h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    D3D12_RECT sc{};
    sc.left = 0;
    sc.top = 0;
    sc.right = (LONG)w;
    sc.bottom = (LONG)h;

    ctx.commandList->RSSetViewports(1, &vp);
    ctx.commandList->RSSetScissorRects(1, &sc);

    // Bind shared root signature once (both PSOs compatible).
    ctx.commandList->SetGraphicsRootSignature(g_scene.rootSig.Get());

    // Bind instance SRV table (t0) at root param 1.
    if (s_InstanceSRVGpu.ptr != 0)
        ctx.commandList->SetGraphicsRootDescriptorTable(Graphics::SceneRootParamInstanceSRV, s_InstanceSRVGpu);

    // Fully define dynamic state that can bleed between draws.
    const float blendFactor[4] = { 0, 0, 0, 0 };
    ctx.commandList->OMSetBlendFactor(blendFactor);
    ctx.commandList->OMSetStencilRef(0);

    // Common CB data (shared fields). Per-draw instance offsets are bound inside the draw loop.
    {
        g_scene.cbData.sceneInstanceOffset = 0;
    }

    // Materials are bound per-object in the draw loop so each scene instance can use
    // its own assigned material.

    if (g_SceneSkyboxSettings.enabled)
    {
        Graphics& gfx = Graphics::GetInstance();
        g_scene.cbData.sceneInstanceOffset = 0;
        const auto alloc = gfx.AllocateFrameCB(sizeof(SceneCB));
        std::memcpy(alloc.CpuPtr, &g_scene.cbData, sizeof(SceneCB));
        ctx.commandList->SetGraphicsRootConstantBufferView(Graphics::SceneRootParamSceneCB, alloc.GpuAddress);

        Texture* skyTexture = nullptr;
        ID3D12PipelineState* skyPso = nullptr;
        if (g_SceneSkyboxSettings.useCubemap && g_SceneSkyboxCubemapTexture && g_SceneSkyboxCubemapTexture->srvGPU.ptr != 0)
        {
            skyTexture = g_SceneSkyboxCubemapTexture;
            skyPso = g_scene.skyboxCubemapPso.Get();
        }
        else if (g_SceneSkyboxTexture && g_SceneSkyboxTexture->srvGPU.ptr != 0)
        {
            skyTexture = g_SceneSkyboxTexture;
            skyPso = g_scene.skyboxPso.Get();
        }

        if (skyTexture && skyPso)
        {
            ctx.commandList->SetGraphicsRootDescriptorTable(Graphics::SceneRootParamMaterialAlbedoSRV, skyTexture->srvGPU);
            ctx.commandList->SetPipelineState(skyPso);
            ctx.commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx.commandList->DrawInstanced(3, 1, 0, 0);

            ID3D12DescriptorHeap* heaps[] = { g_SRVHeap };
            if (g_SRVHeap)
                ctx.commandList->SetDescriptorHeaps(1, heaps);
            ctx.commandList->SetGraphicsRootSignature(g_scene.rootSig.Get());
            if (s_InstanceSRVGpu.ptr != 0)
                ctx.commandList->SetGraphicsRootDescriptorTable(Graphics::SceneRootParamInstanceSRV, s_InstanceSRVGpu);
        }
    }

#ifndef NDEBUG
    static auto s_lastInstancingCountsLog = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    const auto nowInst = std::chrono::steady_clock::now();
    if (nowInst - s_lastInstancingCountsLog >= std::chrono::seconds(1))
    {
        s_lastInstancingCountsLog = nowInst;
        Logger::Log(LogLevel::Debug,
            "[Instancing] Counts | total=" + std::to_string(s_Instances.size()) +
            " visible=" + std::to_string(s_VisibleInstanceIndices.size()) +
            " scratch=" + std::to_string(s_VisibleInstancesScratch.size()),
            "[Scene]");
    }
#endif

    // ====================================================================
    // Phase 4A: OPAQUE GEOMETRY PASS (engine-owned primitive meshes)
    // ====================================================================
    ctx.commandList->SetPipelineState(g_scene.pso.Get());
    ctx.commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    const UINT instanceCount = (UINT)s_VisibleInstancesScratch.size();
#ifndef NDEBUG
    {
        static auto s_drawLast = std::chrono::steady_clock::now() - std::chrono::seconds(10);
        const auto nowDraw = std::chrono::steady_clock::now();
        if (nowDraw - s_drawLast >= std::chrono::seconds(1))
        {
            s_drawLast = nowDraw;
            Logger::Log(LogLevel::Debug, std::format("[Scene] Draw primitives | visible={}", (size_t)instanceCount), "[Scene]");
        }
    }
#endif
    MaterialManager& materialManager = MaterialManager::GetInstance();
    Material* fallbackMaterial = materialManager.GetMaterial(kSceneTestMaterialName);
    if (!fallbackMaterial)
        fallbackMaterial = materialManager.CreateMaterial(kSceneTestMaterialName);

    for (UINT visibleIndex = 0; visibleIndex < instanceCount; ++visibleIndex)
    {
        if (visibleIndex >= s_VisibleInstanceIndices.size())
            break;
        const UINT sceneIndex = s_VisibleInstanceIndices[visibleIndex];
        if (sceneIndex >= s_SceneInstances.size())
            continue;

        Graphics& gfx = Graphics::GetInstance();
            g_scene.cbData.sceneInstanceOffset = visibleIndex;
        const auto alloc = gfx.AllocateFrameCB(sizeof(SceneCB));
        std::memcpy(alloc.CpuPtr, &g_scene.cbData, sizeof(SceneCB));
        ctx.commandList->SetGraphicsRootConstantBufferView(Graphics::SceneRootParamSceneCB, alloc.GpuAddress);

        const SceneInstance& sceneInstance = s_SceneInstances[sceneIndex];
        if (!IsRenderablePrimitive(sceneInstance.primitive))
            continue;
        Material* material = materialManager.GetMaterialByIndex(sceneInstance.materialIndex);
        gfx.BindMaterial(material ? material : fallbackMaterial);

        const MeshData& mesh = GetMeshForPrimitive(sceneInstance.primitive);
        if (mesh.IndexCount == 0)
            continue;

        ctx.commandList->IASetVertexBuffers(0, 1, &mesh.VBV);
        ctx.commandList->IASetIndexBuffer(&mesh.IBV);
        ctx.commandList->DrawIndexedInstanced(mesh.IndexCount, 1, 0, 0, 0);
        s_LastStats.drawCalls++;
    }

    // For subsequent passes (grid), re-bind a fresh slice.
    {
        Graphics& gfx = Graphics::GetInstance();
        g_scene.cbData.sceneInstanceOffset = 0;
        const auto alloc = gfx.AllocateFrameCB(sizeof(SceneCB));
        std::memcpy(alloc.CpuPtr, &g_scene.cbData, sizeof(SceneCB));

#ifndef NDEBUG
        if ((alloc.GpuAddress & 0xFFull) != 0)
        {
            Logger::Log(LogLevel::Error,
                std::format("[CBV] Misaligned CB GPU VA for b0 (grid rebind): 0x{:X}", (uint64_t)alloc.GpuAddress),
                "[Scene]");
        }
        else
        {
            Logger::Log(LogLevel::Debug,
                std::format("[CBV] b0 GPU VA (grid rebind): 0x{:X}", (uint64_t)alloc.GpuAddress),
                "[Scene]");
        }
#endif

        ctx.commandList->SetGraphicsRootConstantBufferView(Graphics::SceneRootParamSceneCB, alloc.GpuAddress);
    }

    // ====================================================================
    // Phase 4A: GRID OVERLAY PASS (Lines)
    // ====================================================================
#ifndef NDEBUG
    constexpr bool kDisableGridOverlayForDiag = false;
#else
    constexpr bool kDisableGridOverlayForDiag = false;
#endif

    if (!kDisableGridOverlayForDiag)
    {
        ctx.commandList->SetPipelineState(g_scene.gridPso.Get());
        ctx.commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST);
        ctx.commandList->IASetVertexBuffers(0, 1, &g_scene.gridVbv);
        ctx.commandList->DrawInstanced(g_scene.gridVbv.SizeInBytes / g_scene.gridVbv.StrideInBytes, 1, 0, 0);
    }

#ifndef NDEBUG
    {
        static auto s_lastSceneStatsLog = std::chrono::steady_clock::now() - std::chrono::seconds(10);
        const auto nowStats = std::chrono::steady_clock::now();
        if (nowStats - s_lastSceneStatsLog >= std::chrono::seconds(1))
        {
            s_lastSceneStatsLog = nowStats;
            Logger::Log(LogLevel::Debug, std::format(
                "SceneStats: total={} visible={} draws={}",
                s_LastStats.totalObjects,
                s_LastStats.visibleObjects,
                s_LastStats.drawCalls),
                "ScenePass");
        }
    }
#endif

    (void)ctx.frameIndex;
}
