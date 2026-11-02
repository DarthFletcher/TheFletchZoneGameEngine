#include "RuntimeWorld.h"

#include "Scene.h"

#include <algorithm>
#include <cctype>
#include <utility>

// Destroys all runtime entities, component stores, source mappings, and resets ID allocation.
void RuntimeWorld::Clear()
{
    nextEntityId = 1;
    entities.clear();
    entityIndexById.clear();
    sourceSceneInstanceToRuntime.clear();
    transforms.clear();
    cameras.clear();
    meshRenderers.clear();
    playerControllers.clear();
    triggerVolumes.clear();
    vaultNodes.clear();
    vaultCores.clear();
    vaultRings.clear();
    vaultExits.clear();
    vaultLords.clear();
}

// Rebuilds the runtime world from active scene instances, creates component records, and restores parent links.
bool RuntimeWorld::CloneFromScene()
{
    Clear();

    const std::vector<SceneInstance>& sceneInstances = Scene::GetInstances();
    entities.reserve(sceneInstances.size());
    bool coreAssigned = false;

    for (const SceneInstance& sceneInstance : sceneInstances)
    {
        if (!Scene::IsInstanceActiveInHierarchy(sceneInstance.instanceId))
            continue;

        const RuntimeEntityId entityId = CreateEntity(sceneInstance.name, sceneInstance.instanceId);

        RuntimeTransformComponent transform{};
        transform.position = sceneInstance.position;
        transform.rotation = sceneInstance.rotation;
        transform.scale = sceneInstance.scale;
        AddTransform(entityId, transform);

        if (sceneInstance.primitive != ScenePrimitive::Empty)
        {
            RuntimeMeshRendererComponent meshRenderer{};
            meshRenderer.visible = sceneInstance.visible;
            meshRenderer.materialIndex = sceneInstance.materialIndex;
            meshRenderer.primitive = sceneInstance.primitive;
            AddMeshRenderer(entityId, meshRenderer);
        }

        if (sceneInstance.camera.enabled)
        {
            RuntimeCameraComponent camera{};
            camera.enabled = sceneInstance.camera.enabled;
            camera.isMain = sceneInstance.camera.isMain;
            camera.fovY = sceneInstance.camera.fovY;
            camera.nearClip = sceneInstance.camera.nearClip;
            camera.farClip = sceneInstance.camera.farClip;
            AddCamera(entityId, camera);
        }

        AddGameplayComponentsFromSceneInstance(entityId, sceneInstance, coreAssigned);
    }

    for (const SceneInstance& sceneInstance : sceneInstances)
    {
        const RuntimeEntityId entityId = FindBySourceSceneInstanceId(sceneInstance.instanceId);
        if (entityId == kInvalidRuntimeEntityId)
            continue;

        const RuntimeEntityId parentId = FindBySourceSceneInstanceId(sceneInstance.parentInstanceId);
        if (RuntimeEntity* entity = GetEntity(entityId))
            entity->parent = parentId;
        if (RuntimeTransformComponent* transform = GetTransform(entityId))
            transform->parent = parentId;
    }

    return true;
}

// Allocates a monotonic runtime ID and optionally maps it back to an authoring scene instance.
RuntimeEntityId RuntimeWorld::CreateEntity(const std::string& name, uint32_t sourceSceneInstanceId)
{
    const RuntimeEntityId entityId = AllocateEntityId();

    RuntimeEntity entity{};
    entity.id = entityId;
    entity.sourceSceneInstanceId = sourceSceneInstanceId;
    entity.name = name;

    entityIndexById[entityId] = entities.size();
    entities.push_back(std::move(entity));

    if (sourceSceneInstanceId != 0)
        sourceSceneInstanceToRuntime[sourceSceneInstanceId] = entityId;

    return entityId;
}

// Removes an entity and every component, detaching surviving children and repairing the packed index map.
bool RuntimeWorld::DestroyEntity(RuntimeEntityId entityId)
{
    const auto indexIt = entityIndexById.find(entityId);
    if (indexIt == entityIndexById.end())
        return false;

    const size_t removedIndex = indexIt->second;
    const RuntimeEntity removedEntity = entities[removedIndex];
    const RuntimeEntity movedEntity = entities.back();

    if (removedIndex != entities.size() - 1)
    {
        entities[removedIndex] = movedEntity;
        entityIndexById[movedEntity.id] = removedIndex;
    }

    entities.pop_back();
    entityIndexById.erase(entityId);
    if (removedEntity.sourceSceneInstanceId != 0)
        sourceSceneInstanceToRuntime.erase(removedEntity.sourceSceneInstanceId);

    for (RuntimeEntity& entity : entities)
    {
        if (entity.parent == entityId)
            entity.parent = kInvalidRuntimeEntityId;
    }
    for (auto& [id, transform] : transforms)
    {
        if (transform.parent == entityId)
            transform.parent = kInvalidRuntimeEntityId;
    }

    RemoveComponents(entityId);
    return true;
}

// Tests whether an ID currently exists in the runtime entity index.
bool RuntimeWorld::IsAlive(RuntimeEntityId entityId) const
{
    return entityIndexById.find(entityId) != entityIndexById.end();
}

// Returns the number of runtime entities currently owned by this world.
size_t RuntimeWorld::GetEntityCount() const
{
    return entities.size();
}

// Counts entities and each component store for diagnostics and play-mode logging.
RuntimeWorldStats RuntimeWorld::GetStats() const
{
    RuntimeWorldStats stats{};
    stats.entities = entities.size();
    stats.transforms = transforms.size();
    stats.cameras = cameras.size();
    stats.meshRenderers = meshRenderers.size();
    stats.playerControllers = playerControllers.size();
    stats.triggerVolumes = triggerVolumes.size();
    stats.vaultNodes = vaultNodes.size();
    stats.vaultCores = vaultCores.size();
    stats.vaultRings = vaultRings.size();
    stats.vaultExits = vaultExits.size();
    stats.vaultLords = vaultLords.size();
    return stats;
}

// Returns a read-only view of the packed runtime entity records.
const std::vector<RuntimeEntity>& RuntimeWorld::GetEntities() const
{
    return entities;
}

// Returns a mutable entity record or null when the ID is not alive.
RuntimeEntity* RuntimeWorld::GetEntity(RuntimeEntityId entityId)
{
    const auto it = entityIndexById.find(entityId);
    if (it == entityIndexById.end())
        return nullptr;
    return &entities[it->second];
}

// Returns a const entity record or null when the ID is not alive.
const RuntimeEntity* RuntimeWorld::GetEntity(RuntimeEntityId entityId) const
{
    const auto it = entityIndexById.find(entityId);
    if (it == entityIndexById.end())
        return nullptr;
    return &entities[it->second];
}

// Resolves an authoring scene ID to its non-owning runtime entity ID.
RuntimeEntityId RuntimeWorld::FindBySourceSceneInstanceId(uint32_t sceneInstanceId) const
{
    const auto it = sourceSceneInstanceToRuntime.find(sceneInstanceId);
    return it != sourceSceneInstanceToRuntime.end() ? it->second : kInvalidRuntimeEntityId;
}

// Returns the first enabled runtime camera marked as main, or the invalid ID.
RuntimeEntityId RuntimeWorld::FindMainCameraEntity() const
{
    for (const auto& [entityId, camera] : cameras)
    {
        if (camera.enabled && camera.isMain)
            return entityId;
    }
    return kInvalidRuntimeEntityId;
}

// Returns an arbitrary first player-controller entity from the component store.
RuntimeEntityId RuntimeWorld::FindFirstPlayerControllerEntity() const
{
    return playerControllers.empty() ? kInvalidRuntimeEntityId : playerControllers.begin()->first;
}

// Copies a runtime transform back to its source SceneInstance without altering runtime ownership.
bool RuntimeWorld::SyncTransformToScene(RuntimeEntityId entityId) const
{
    const RuntimeEntity* entity = GetEntity(entityId);
    if (!entity || entity->sourceSceneInstanceId == 0)
        return false;

    const RuntimeTransformComponent* transform = GetTransform(entityId);
    if (!transform)
        return false;

    for (UINT instanceIndex = 0; instanceIndex < Scene::GetInstanceCount(); ++instanceIndex)
    {
        SceneInstance* sceneInstance = Scene::GetInstance(instanceIndex);
        if (!sceneInstance || sceneInstance->instanceId != entity->sourceSceneInstanceId)
            continue;

        sceneInstance->position = transform->position;
        sceneInstance->rotation = transform->rotation;
        sceneInstance->scale = transform->scale;
        return true;
    }

    return false;
}

// Copies every runtime transform with a valid source instance back to editor scene data.
size_t RuntimeWorld::SyncAllTransformsToScene() const
{
    size_t syncedCount = 0;
    for (const auto& [entityId, transform] : transforms)
    {
        (void)transform;
        if (SyncTransformToScene(entityId))
            ++syncedCount;
    }
    return syncedCount;
}

// Replaces or inserts an entity transform and returns the world-owned component.
RuntimeTransformComponent& RuntimeWorld::AddTransform(RuntimeEntityId entityId, const RuntimeTransformComponent& component)
{
    return transforms[entityId] = component;
}

// Replaces or inserts an entity camera and returns the world-owned component.
RuntimeCameraComponent& RuntimeWorld::AddCamera(RuntimeEntityId entityId, const RuntimeCameraComponent& component)
{
    return cameras[entityId] = component;
}

// Replaces or inserts an entity mesh-renderer component.
RuntimeMeshRendererComponent& RuntimeWorld::AddMeshRenderer(RuntimeEntityId entityId, const RuntimeMeshRendererComponent& component)
{
    return meshRenderers[entityId] = component;
}

// Replaces or inserts an entity player-controller component.
PlayerControllerComponent& RuntimeWorld::AddPlayerController(RuntimeEntityId entityId, const PlayerControllerComponent& component)
{
    return playerControllers[entityId] = component;
}

// Replaces or inserts an entity trigger-volume component.
TriggerVolumeComponent& RuntimeWorld::AddTriggerVolume(RuntimeEntityId entityId, const TriggerVolumeComponent& component)
{
    return triggerVolumes[entityId] = component;
}

// Replaces or inserts an entity vault-node component.
VaultNodeComponent& RuntimeWorld::AddVaultNode(RuntimeEntityId entityId, const VaultNodeComponent& component)
{
    return vaultNodes[entityId] = component;
}

// Replaces or inserts an entity vault-core component.
VaultCoreComponent& RuntimeWorld::AddVaultCore(RuntimeEntityId entityId, const VaultCoreComponent& component)
{
    return vaultCores[entityId] = component;
}

// Replaces or inserts an entity vault-ring component.
VaultRingComponent& RuntimeWorld::AddVaultRing(RuntimeEntityId entityId, const VaultRingComponent& component)
{
    return vaultRings[entityId] = component;
}

// Replaces or inserts an entity vault-exit component.
VaultExitComponent& RuntimeWorld::AddVaultExit(RuntimeEntityId entityId, const VaultExitComponent& component)
{
    return vaultExits[entityId] = component;
}

// Replaces or inserts an entity Vault Lord component.
VaultLordComponent& RuntimeWorld::AddVaultLord(RuntimeEntityId entityId, const VaultLordComponent& component)
{
    return vaultLords[entityId] = component;
}

// Returns a mutable transform pointer owned by the runtime world, or null.
RuntimeTransformComponent* RuntimeWorld::GetTransform(RuntimeEntityId entityId)
{
    const auto it = transforms.find(entityId);
    return it != transforms.end() ? &it->second : nullptr;
}

// Returns a const transform pointer owned by the runtime world, or null.
const RuntimeTransformComponent* RuntimeWorld::GetTransform(RuntimeEntityId entityId) const
{
    const auto it = transforms.find(entityId);
    return it != transforms.end() ? &it->second : nullptr;
}

// Returns a mutable camera component pointer, or null when absent.
RuntimeCameraComponent* RuntimeWorld::GetCamera(RuntimeEntityId entityId)
{
    const auto it = cameras.find(entityId);
    return it != cameras.end() ? &it->second : nullptr;
}

// Returns a const camera component pointer, or null when absent.
const RuntimeCameraComponent* RuntimeWorld::GetCamera(RuntimeEntityId entityId) const
{
    const auto it = cameras.find(entityId);
    return it != cameras.end() ? &it->second : nullptr;
}

// Returns a mutable mesh-renderer component pointer, or null when absent.
RuntimeMeshRendererComponent* RuntimeWorld::GetMeshRenderer(RuntimeEntityId entityId)
{
    const auto it = meshRenderers.find(entityId);
    return it != meshRenderers.end() ? &it->second : nullptr;
}

// Returns a const mesh-renderer component pointer, or null when absent.
const RuntimeMeshRendererComponent* RuntimeWorld::GetMeshRenderer(RuntimeEntityId entityId) const
{
    const auto it = meshRenderers.find(entityId);
    return it != meshRenderers.end() ? &it->second : nullptr;
}

// Returns a mutable player-controller component pointer, or null when absent.
PlayerControllerComponent* RuntimeWorld::GetPlayerController(RuntimeEntityId entityId)
{
    const auto it = playerControllers.find(entityId);
    return it != playerControllers.end() ? &it->second : nullptr;
}

// Returns a const player-controller component pointer, or null when absent.
const PlayerControllerComponent* RuntimeWorld::GetPlayerController(RuntimeEntityId entityId) const
{
    const auto it = playerControllers.find(entityId);
    return it != playerControllers.end() ? &it->second : nullptr;
}

// Returns a mutable trigger-volume component pointer, or null when absent.
TriggerVolumeComponent* RuntimeWorld::GetTriggerVolume(RuntimeEntityId entityId)
{
    const auto it = triggerVolumes.find(entityId);
    return it != triggerVolumes.end() ? &it->second : nullptr;
}

// Returns a const trigger-volume component pointer, or null when absent.
const TriggerVolumeComponent* RuntimeWorld::GetTriggerVolume(RuntimeEntityId entityId) const
{
    const auto it = triggerVolumes.find(entityId);
    return it != triggerVolumes.end() ? &it->second : nullptr;
}

// Returns a mutable vault-node component pointer, or null when absent.
VaultNodeComponent* RuntimeWorld::GetVaultNode(RuntimeEntityId entityId)
{
    const auto it = vaultNodes.find(entityId);
    return it != vaultNodes.end() ? &it->second : nullptr;
}

// Returns a const vault-node component pointer, or null when absent.
const VaultNodeComponent* RuntimeWorld::GetVaultNode(RuntimeEntityId entityId) const
{
    const auto it = vaultNodes.find(entityId);
    return it != vaultNodes.end() ? &it->second : nullptr;
}

// Returns a mutable vault-core component pointer, or null when absent.
VaultCoreComponent* RuntimeWorld::GetVaultCore(RuntimeEntityId entityId)
{
    const auto it = vaultCores.find(entityId);
    return it != vaultCores.end() ? &it->second : nullptr;
}

// Returns a const vault-core component pointer, or null when absent.
const VaultCoreComponent* RuntimeWorld::GetVaultCore(RuntimeEntityId entityId) const
{
    const auto it = vaultCores.find(entityId);
    return it != vaultCores.end() ? &it->second : nullptr;
}

// Returns a mutable vault-ring component pointer, or null when absent.
VaultRingComponent* RuntimeWorld::GetVaultRing(RuntimeEntityId entityId)
{
    const auto it = vaultRings.find(entityId);
    return it != vaultRings.end() ? &it->second : nullptr;
}

// Returns a const vault-ring component pointer, or null when absent.
const VaultRingComponent* RuntimeWorld::GetVaultRing(RuntimeEntityId entityId) const
{
    const auto it = vaultRings.find(entityId);
    return it != vaultRings.end() ? &it->second : nullptr;
}

// Returns a mutable vault-exit component pointer, or null when absent.
VaultExitComponent* RuntimeWorld::GetVaultExit(RuntimeEntityId entityId)
{
    const auto it = vaultExits.find(entityId);
    return it != vaultExits.end() ? &it->second : nullptr;
}

// Returns a const vault-exit component pointer, or null when absent.
const VaultExitComponent* RuntimeWorld::GetVaultExit(RuntimeEntityId entityId) const
{
    const auto it = vaultExits.find(entityId);
    return it != vaultExits.end() ? &it->second : nullptr;
}

// Returns a mutable Vault Lord component pointer, or null when absent.
VaultLordComponent* RuntimeWorld::GetVaultLord(RuntimeEntityId entityId)
{
    const auto it = vaultLords.find(entityId);
    return it != vaultLords.end() ? &it->second : nullptr;
}

// Returns a const Vault Lord component pointer, or null when absent.
const VaultLordComponent* RuntimeWorld::GetVaultLord(RuntimeEntityId entityId) const
{
    const auto it = vaultLords.find(entityId);
    return it != vaultLords.end() ? &it->second : nullptr;
}

// Returns a read-only view of all runtime transforms keyed by entity ID.
const std::unordered_map<RuntimeEntityId, RuntimeTransformComponent>& RuntimeWorld::GetTransforms() const
{
    return transforms;
}

// Returns a read-only view of all runtime cameras keyed by entity ID.
const std::unordered_map<RuntimeEntityId, RuntimeCameraComponent>& RuntimeWorld::GetCameras() const
{
    return cameras;
}

// Returns a read-only view of all runtime mesh renderers keyed by entity ID.
const std::unordered_map<RuntimeEntityId, RuntimeMeshRendererComponent>& RuntimeWorld::GetMeshRenderers() const
{
    return meshRenderers;
}

// Returns a read-only view of all player-controller components.
const std::unordered_map<RuntimeEntityId, PlayerControllerComponent>& RuntimeWorld::GetPlayerControllers() const
{
    return playerControllers;
}

// Returns a read-only view of all trigger-volume components.
const std::unordered_map<RuntimeEntityId, TriggerVolumeComponent>& RuntimeWorld::GetTriggerVolumes() const
{
    return triggerVolumes;
}

// Returns a read-only view of all vault-node components.
const std::unordered_map<RuntimeEntityId, VaultNodeComponent>& RuntimeWorld::GetVaultNodes() const
{
    return vaultNodes;
}

// Returns a read-only view of all vault-core components.
const std::unordered_map<RuntimeEntityId, VaultCoreComponent>& RuntimeWorld::GetVaultCores() const
{
    return vaultCores;
}

// Returns a read-only view of all vault-ring components.
const std::unordered_map<RuntimeEntityId, VaultRingComponent>& RuntimeWorld::GetVaultRings() const
{
    return vaultRings;
}

// Returns a read-only view of all vault-exit components.
const std::unordered_map<RuntimeEntityId, VaultExitComponent>& RuntimeWorld::GetVaultExits() const
{
    return vaultExits;
}

// Returns mutable access to Vault Lord components for per-frame presence updates.
std::unordered_map<RuntimeEntityId, VaultLordComponent>& RuntimeWorld::GetVaultLords()
{
    return vaultLords;
}

// Returns a read-only view of Vault Lord components.
const std::unordered_map<RuntimeEntityId, VaultLordComponent>& RuntimeWorld::GetVaultLords() const
{
    return vaultLords;
}

// Returns the next runtime ID; IDs are monotonic until Clear resets the world.
RuntimeEntityId RuntimeWorld::AllocateEntityId()
{
    return nextEntityId++;
}

// Erases every component-store entry belonging to an entity.
void RuntimeWorld::RemoveComponents(RuntimeEntityId entityId)
{
    transforms.erase(entityId);
    cameras.erase(entityId);
    meshRenderers.erase(entityId);
    playerControllers.erase(entityId);
    triggerVolumes.erase(entityId);
    vaultNodes.erase(entityId);
    vaultCores.erase(entityId);
    vaultRings.erase(entityId);
    vaultExits.erase(entityId);
    vaultLords.erase(entityId);
}

// Classifies scene naming, prefab, and explicit VaultType data into runtime gameplay components.
void RuntimeWorld::AddGameplayComponentsFromSceneInstance(RuntimeEntityId entityId, const SceneInstance& sceneInstance, bool& coreAssigned)
{
    auto toLower = [](std::string value)
    {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c)
        {
            return static_cast<char>(std::tolower(c));
        });
        return value;
    };

    const std::string loweredName = toLower(sceneInstance.name);
    const std::string loweredPrefabPath = toLower(sceneInstance.prefabSourcePath);

    if (loweredName.find("vaultlord") != std::string::npos ||
        loweredPrefabPath.find("vaultlord") != std::string::npos)
    {
        AddVaultLord(entityId);
        return;
    }

    if (!sceneInstance.camera.enabled &&
        (loweredName == "vaultrunner" || loweredName == "player"))
    {
        AddPlayerController(entityId);
    }

    if (loweredName.find("exit") != std::string::npos ||
        loweredName.find("door") != std::string::npos ||
        loweredName.find("gate") != std::string::npos ||
        loweredName.find("barrier") != std::string::npos)
    {
        AddVaultExit(entityId);
        AddTriggerVolume(entityId);
        return;
    }

    VaultType vaultType = sceneInstance.vaultType;
    if (vaultType == VaultType::None)
    {
        if (loweredName.find("vaultcore") != std::string::npos)
            vaultType = VaultType::Core;
        else if (loweredName.find("vaultnode") != std::string::npos)
            vaultType = VaultType::Node;
        else if (loweredName.find("vaultring") != std::string::npos)
            vaultType = VaultType::Ring;
    }

    if (vaultType == VaultType::None && !loweredPrefabPath.empty())
    {
        if (loweredPrefabPath.find("vaultcore") != std::string::npos)
            vaultType = VaultType::Core;
        else if (loweredPrefabPath.find("vaultnode") != std::string::npos)
            vaultType = VaultType::Node;
        else if (loweredPrefabPath.find("vaultring") != std::string::npos)
            vaultType = VaultType::Ring;
    }

    if (vaultType == VaultType::None && sceneInstance.primitive == ScenePrimitive::Sphere)
        vaultType = coreAssigned ? VaultType::Node : VaultType::Core;

    if (vaultType == VaultType::Core)
    {
        if (!coreAssigned)
        {
            AddVaultCore(entityId);
            coreAssigned = true;
        }
        else
        {
            AddVaultNode(entityId);
        }
    }
    else if (vaultType == VaultType::Node)
    {
        VaultNodeComponent node{};
        if (loweredName.find("fragile") != std::string::npos)
        {
            node.type = VaultNodeComponent::Type::Fragile;
            node.decayDuration = 9.0f * 0.65f;
        }
        else if (loweredName.find("corrupt") != std::string::npos)
        {
            node.type = VaultNodeComponent::Type::Corrupted;
        }
        else if (loweredName.find("relay") != std::string::npos)
        {
            node.type = VaultNodeComponent::Type::Relay;
        }
        else if (loweredName.find("hidden") != std::string::npos || loweredName.find("weak") != std::string::npos)
        {
            node.type = VaultNodeComponent::Type::Hidden;
        }
        else if (loweredName.find("slow") != std::string::npos || loweredName.find("stabilize") != std::string::npos)
        {
            node.type = VaultNodeComponent::Type::SlowStabilize;
            node.stabilizeDuration = 1.8f;
        }
        AddVaultNode(entityId, node);
    }
    else if (vaultType == VaultType::Ring)
    {
        AddVaultRing(entityId);
    }
}
