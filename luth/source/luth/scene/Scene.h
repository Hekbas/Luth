#pragma once

#include "luth/core/UUID.h"
#include "luth/resources/Asset.h"
#include "luth/scene/SceneEnvironment.h"
#include <string>
#include <unordered_map>
#include <memory>
#include <entt/entt.hpp>

namespace Luth
{
    class Entity;
    class Model;

    // Owns the EnTT registry, the root-entity list, the hierarchy version counter, and the
    // HoldAsset shared_ptr cache that keeps in-use assets pinned across AssetManager Trim cycles.
    // Mutations land on the main thread between frames; ECS systems read it on game / render
    // fibers without taking a lock; the frame fence orders writer and readers.
    class Scene
    {
    public:
        Scene();
        ~Scene();

        Entity CreateEntity(const std::string& name = "Entity");
        void DestroyEntity(Entity entity);
        void Clear();
        void ClearPreservingAssets();
        Entity DuplicateEntity(Entity original);

        // Build a scene-entity tree from a loaded Model. Static models reconstruct the V4 node graph
        // (local transforms + cameras + lights); skinned models get root + meshes + bone hierarchy.
        // Returns the root entity (engine-side so a runtime load path can reuse it; no editor deps).
        Entity InstantiateModel(const std::shared_ptr<Model>& model, Entity parent);

        void ReorderEntity(Entity entity, Entity target, bool after);

        entt::registry& Registry() { return m_Registry; }
        const entt::registry& Registry() const { return m_Registry; }
        std::shared_ptr<entt::registry> RegistryPtr() {
            return std::shared_ptr<entt::registry>(&m_Registry, [](entt::registry*) {});
        }

        template<typename Func>
        void EachEntity(Func func) {
            auto view = m_Registry.view<entt::entity>();
            view.each([this, func](entt::entity entityID) {
                func(Entity{ entityID, this });
            });
        }

        template<typename... Components>
        auto GetAllEntitiesWith() { return m_Registry.view<Components...>(); }

        const std::vector<Entity>& GetRootEntities() const { return m_RootEntities; }

        SceneEnvironment& GetEnvironment() { return m_Environment; }
        const SceneEnvironment& GetEnvironment() const { return m_Environment; }

        u32 GetHierarchyVersion() const { return m_HierarchyVersion; }

        // Content epoch: bumps whenever the entity set is replaced wholesale (load, new, play stop). The render
        // snapshot carries it, so every view and scene-global resource resets with the frame that shows the new
        // content. RequestHistoryReset bumps a second epoch for a gameplay camera cut. see arch/rendering-pipeline.md
        u64  GetContentEpoch() const { return m_ContentEpoch; }
        u64  GetHistoryResetEpoch() const { return m_HistoryResetEpoch; }
        void RequestHistoryReset() { ++m_HistoryResetEpoch; }

        // Teleport: a transform change that is not motion (respawn, checkpoint warp). The frame that shows the new
        // pose gives the entity and its descendants zero motion instead of a smear from the old pose. Gizmo drags and
        // animation are motion, not teleports.
        void MarkTeleported(entt::entity e) { m_TeleportEpochs[e] = ++m_TeleportCounter; }
        // Sum of the teleport epochs of e and its ancestors: changes on the frame any of them teleports.
        u64  GetTeleportEpoch(entt::entity e) const;
        bool HasTeleports() const { return !m_TeleportEpochs.empty(); }
        void IncrementHierarchyVersion() { m_HierarchyVersion++; }

        // Asset lifetime: keeps shared_ptrs alive so Trim() won't evict in-use assets
        void HoldAsset(UUID uuid, std::shared_ptr<Asset> asset);
        void ReleaseAsset(UUID uuid);
        void ReleaseAllAssets();

        // UUID lookup (O(n); editor-only, used by undo/redo)
        Entity FindEntityByUUID(UUID uuid) const;

        // Root entity list management (public for undo/redo command utils)
        void AddToRoots(Entity entity);
        void RemoveFromRoots(Entity entity);

    private:
        std::string GenerateUniqueName(Entity entity);

    private:
        entt::registry m_Registry;
        std::vector<Entity> m_RootEntities;
        u32 m_HierarchyVersion = 0;
        u64 m_ContentEpoch = 0;
        u64 m_HistoryResetEpoch = 0;
        std::unordered_map<entt::entity, u64> m_TeleportEpochs;
        u64 m_TeleportCounter = 0;
        SceneEnvironment m_Environment;
        std::unordered_map<UUID, std::shared_ptr<Asset>, UUIDHash> m_HeldAssets;
        
        friend class Entity;
    };
}
