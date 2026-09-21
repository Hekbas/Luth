#include "lepch.h"
#include "luthien/commands/EntityCommands.h"
#include "luth/scene/SceneSerializer.h"
#include "luth/events/EventBus.h"
#include "luth/scene/Scene.h"
#include "luth/scene/Components.h"
#include "luthien/EditorSelection.h"
#include "luthien/events/EditorSignals.h"

namespace Luth
{
    using namespace Component;
    using json = nlohmann::json;

    // Every Entity*Command::Execute / Undo publishes a typed HierarchyChangedSignal so panels react
    // via OnEvent instead of polling Scene::GetHierarchyVersion. UUID-based so handles stay valid
    // across destroy-undo cycles.
    namespace
    {
        using HOp = HierarchyChangedSignal::Op;

        void PublishHierarchy(HOp op, UUID entity, UUID parent = UUID::Invalid())
        {
            EventBus::Enqueue<HierarchyChangedSignal>(BusType::MainThread,
                                                      op, entity, parent);
        }
    }

    // ---- CommandUtil: serialization helpers ----

    namespace CommandUtil
    {
        i32 GetSiblingIndex(Entity entity)
        {
            Scene* scene = entity.GetScene();
            if (!scene) return -1;

            const std::vector<Entity>* list = nullptr;
            if (entity.HasParent()) {
                Entity parent = entity.GetParent();
                if (parent.HasComponent<Children>())
                    list = &parent.GetComponent<Children>().Value;
            } else {
                list = &scene->GetRootEntities();
            }

            if (!list) return -1;
            for (i32 i = 0; i < (i32)list->size(); i++) {
                if ((*list)[i] == entity)
                    return i;
            }
            return -1;
        }

        void InsertAtSiblingIndex(Scene& scene, Entity entity, Entity parent, i32 index)
        {
            if (parent.IsValid()) {
                entity.SetParent(parent);

                auto& children = parent.GetComponent<Children>().Value;
                children.erase(std::remove(children.begin(), children.end(), entity), children.end());
                i32 idx = std::min(index, (i32)children.size());
                children.insert(children.begin() + idx, entity);
            }
            else {
                entity.RemoveParent();

                auto& roots = const_cast<std::vector<Entity>&>(scene.GetRootEntities());
                roots.erase(std::remove(roots.begin(), roots.end(), entity), roots.end());
                i32 idx = std::min(index, (i32)roots.size());
                roots.insert(roots.begin() + idx, entity);
            }
        }

    } // namespace CommandUtil

    // ---- GizmoTransformCommand ----

    GizmoTransformCommand::GizmoTransformCommand(Scene* scene, entt::entity entity,
        Vec3 oldPos, Vec3 oldRot, Vec3 oldScale,
        Vec3 newPos, Vec3 newRot, Vec3 newScale)
        : m_Scene(scene),
          m_OldPos(oldPos), m_OldRot(oldRot), m_OldScale(oldScale),
          m_NewPos(newPos), m_NewRot(newRot), m_NewScale(newScale)
    {
        Entity e{ entity, scene };
        m_EntityUUID = e.GetComponent<Component::ID>().Value;
    }

    void GizmoTransformCommand::Execute() { Apply(m_NewPos, m_NewRot, m_NewScale); }
    void GizmoTransformCommand::Undo()    { Apply(m_OldPos, m_OldRot, m_OldScale); }
    void GizmoTransformCommand::Redo()    { Apply(m_NewPos, m_NewRot, m_NewScale); }

    void GizmoTransformCommand::Apply(const Vec3& pos, const Vec3& rot, const Vec3& scale)
    {
        Entity e = m_Scene->FindEntityByUUID(m_EntityUUID);
        if (!e.IsValid()) return;
        auto& tc = e.GetComponent<Transform>();
        tc.Position = pos;
        tc.Rotation = rot;
        tc.Scale = scale;
        tc.IsDirty = true;
    }

    // ---- EntityCreateCommand ----

    EntityCreateCommand::EntityCreateCommand(Scene* scene, const std::string& name, UUID parentUUID)
        : m_Scene(scene), m_EntityName(name), m_ParentUUID(parentUUID) {}

    void EntityCreateCommand::Execute()
    {
        if (m_FirstExecution)
        {
            Entity entity = m_Scene->CreateEntity(m_EntityName);
            m_CreatedUUID = entity.GetComponent<ID>().Value;

            if (m_ParentUUID.IsValid()) {
                Entity parent = m_Scene->FindEntityByUUID(m_ParentUUID);
                if (parent.IsValid())
                    entity.SetParent(parent);
            }
            m_FirstExecution = false;
            PublishHierarchy(HOp::Created, m_CreatedUUID);
        }
        else
        {
            Redo();
        }
    }

    void EntityCreateCommand::Undo()
    {
        Entity entity = m_Scene->FindEntityByUUID(m_CreatedUUID);
        if (entity.IsValid())
            m_Scene->DestroyEntity(entity);
        PublishHierarchy(HOp::Destroyed, m_CreatedUUID);
    }

    void EntityCreateCommand::Redo()
    {
        Entity entity = m_Scene->CreateEntity(m_EntityName);
        entity.GetComponent<ID>().Value = m_CreatedUUID;

        if (m_ParentUUID.IsValid()) {
            Entity parent = m_Scene->FindEntityByUUID(m_ParentUUID);
            if (parent.IsValid())
                entity.SetParent(parent);
        }
        PublishHierarchy(HOp::Created, m_CreatedUUID);
    }

    Entity EntityCreateCommand::GetCreatedEntity() const
    {
        return m_Scene->FindEntityByUUID(m_CreatedUUID);
    }

    // ---- EntityDestroyCommand ----

    EntityDestroyCommand::EntityDestroyCommand(Scene* scene, Entity entity)
        : m_Scene(scene)
    {
        m_EntityUUID = entity.GetComponent<ID>().Value;

        if (entity.HasParent()) {
            Entity parent = entity.GetParent();
            m_ParentUUID = parent.GetComponent<ID>().Value;
        }
        m_SiblingIndex = CommandUtil::GetSiblingIndex(entity);
        m_WasSelected = EditorSelection::IsSelected(entity);
    }

    void EntityDestroyCommand::Execute()
    {
        Entity entity = m_Scene->FindEntityByUUID(m_EntityUUID);
        if (!entity.IsValid()) return;

        m_Snapshot = SceneSerializer::SerializeEntitySubtree(entity);
        m_Scene->DestroyEntity(entity);

        if (m_WasSelected)
            EditorSelection::ClearSelection();
        PublishHierarchy(HOp::Destroyed, m_EntityUUID);
    }

    void EntityDestroyCommand::Undo()
    {
        SceneSerializer::DeserializeEntitySubtree(*m_Scene, m_Snapshot);

        Entity restored = m_Scene->FindEntityByUUID(m_EntityUUID);
        if (restored.IsValid() && m_SiblingIndex >= 0) {
            Entity parent = m_ParentUUID.IsValid()
                ? m_Scene->FindEntityByUUID(m_ParentUUID)
                : Entity{};
            CommandUtil::InsertAtSiblingIndex(*m_Scene, restored, parent, m_SiblingIndex);
        }

        if (m_WasSelected && restored.IsValid())
            EditorSelection::SelectEntity(restored);
        PublishHierarchy(HOp::Created, m_EntityUUID);
    }

    void EntityDestroyCommand::Redo() { Execute(); }

    // ---- EntityDestroyMultipleCommand ----

    EntityDestroyMultipleCommand::EntityDestroyMultipleCommand(Scene* scene, const std::vector<Entity>& entities)
        : m_Scene(scene)
    {
        // Capture the prior selection in order so undo restores the same primary (= back()).
        for (auto e : entities)
            if (e.IsValid())
                m_PriorSelection.push_back(e.GetComponent<ID>().Value);

        for (auto e : entities) {
            if (!e.IsValid()) continue;

            // Root-filter: skip if an ancestor is also selected (its subtree snapshot covers us).
            bool hasSelectedAncestor = false;
            for (auto other : entities)
                if (other.IsValid() && other != e && e.IsDescendantOf(other)) { hasSelectedAncestor = true; break; }
            if (hasSelectedAncestor) continue;

            Record rec;
            rec.uuid = e.GetComponent<ID>().Value;
            if (e.HasParent())
                rec.parentUUID = e.GetParent().GetComponent<ID>().Value;
            rec.siblingIndex = CommandUtil::GetSiblingIndex(e);
            m_Records.push_back(std::move(rec));
        }

        // Reinsert correctness: same-parent records must be restored low-index-first, so an
        // earlier insert doesn't shift a later one. Different parents are independent.
        std::sort(m_Records.begin(), m_Records.end(),
                  [](const Record& a, const Record& b) { return a.siblingIndex < b.siblingIndex; });

        const size_t n = m_Records.size();
        m_Name = "Delete " + std::to_string(n) + (n == 1 ? " Entity" : " Entities");
    }

    void EntityDestroyMultipleCommand::Execute()
    {
        // Snapshot every record before destroying any, so references between them (a prop attached to a
        // skeleton deleted with it) are still live when captured and relink whichever restores first.
        for (auto& rec : m_Records)
            if (Entity e = m_Scene->FindEntityByUUID(rec.uuid); e.IsValid())
                rec.snapshot = SceneSerializer::SerializeEntitySubtree(e);
        for (auto& rec : m_Records) {
            Entity e = m_Scene->FindEntityByUUID(rec.uuid);
            if (!e.IsValid()) continue;
            m_Scene->DestroyEntity(e);
            PublishHierarchy(HOp::Destroyed, rec.uuid);
        }
        EditorSelection::ClearSelection();
    }

    void EntityDestroyMultipleCommand::Undo()
    {
        for (auto& rec : m_Records) {
            SceneSerializer::DeserializeEntitySubtree(*m_Scene, rec.snapshot);

            Entity restored = m_Scene->FindEntityByUUID(rec.uuid);
            if (restored.IsValid() && rec.siblingIndex >= 0) {
                Entity parent = rec.parentUUID.IsValid()
                    ? m_Scene->FindEntityByUUID(rec.parentUUID)
                    : Entity{};
                CommandUtil::InsertAtSiblingIndex(*m_Scene, restored, parent, rec.siblingIndex);
            }
            PublishHierarchy(HOp::Created, rec.uuid);
        }

        // Restore the exact prior multi-selection in original order (primary = back()).
        bool first = true;
        for (UUID u : m_PriorSelection) {
            Entity e = m_Scene->FindEntityByUUID(u);
            if (!e.IsValid()) continue;
            if (first) { EditorSelection::SelectEntity(e); first = false; }
            else         EditorSelection::AddEntity(e);
        }
    }

    void EntityDestroyMultipleCommand::Redo() { Execute(); }

    // ---- EntityRenameCommand ----

    EntityRenameCommand::EntityRenameCommand(Scene* scene, entt::entity entity,
                                             std::string oldName, std::string newName)
        : m_Scene(scene),
          m_OldName(std::move(oldName)), m_NewName(std::move(newName))
    {
        Entity e{ entity, scene };
        m_EntityUUID = e.GetComponent<Component::ID>().Value;
    }

    void EntityRenameCommand::Execute()
    {
        Entity e = m_Scene->FindEntityByUUID(m_EntityUUID);
        if (!e.IsValid()) return;
        e.SetName(m_NewName);
        PublishHierarchy(HOp::Renamed, m_EntityUUID);
    }

    void EntityRenameCommand::Undo()
    {
        Entity e = m_Scene->FindEntityByUUID(m_EntityUUID);
        if (!e.IsValid()) return;
        e.SetName(m_OldName);
        PublishHierarchy(HOp::Renamed, m_EntityUUID);
    }

    void EntityRenameCommand::Redo() { Execute(); }

    // ---- EntityActiveCommand ----

    EntityActiveCommand::EntityActiveCommand(Scene* scene, entt::entity entity,
                                             bool oldValue, bool newValue)
        : m_Scene(scene), m_OldValue(oldValue), m_NewValue(newValue)
    {
        Entity e{ entity, scene };
        m_EntityUUID = e.GetComponent<Component::ID>().Value;
    }

    void EntityActiveCommand::Execute()
    {
        Entity e = m_Scene->FindEntityByUUID(m_EntityUUID);
        if (!e.IsValid()) return;
        e.SetActive(m_NewValue);
    }

    void EntityActiveCommand::Undo()
    {
        Entity e = m_Scene->FindEntityByUUID(m_EntityUUID);
        if (!e.IsValid()) return;
        e.SetActive(m_OldValue);
    }

    void EntityActiveCommand::Redo() { Execute(); }

    // ---- EntityReparentCommand ----

    EntityReparentCommand::EntityReparentCommand(Scene* scene, Entity entity, Entity newParent)
        : m_Scene(scene)
    {
        m_EntityUUID = entity.GetComponent<ID>().Value;

        if (entity.HasParent())
            m_OldParentUUID = entity.GetParent().GetComponent<ID>().Value;

        if (newParent.IsValid())
            m_NewParentUUID = newParent.GetComponent<ID>().Value;

        m_OldSiblingIndex = CommandUtil::GetSiblingIndex(entity);
    }

    void EntityReparentCommand::Execute()
    {
        Entity entity = m_Scene->FindEntityByUUID(m_EntityUUID);
        if (!entity.IsValid()) return;

        Entity newParent = m_NewParentUUID.IsValid()
            ? m_Scene->FindEntityByUUID(m_NewParentUUID)
            : Entity{};
        entity.SetParent(newParent);
        PublishHierarchy(HOp::Reparented, m_EntityUUID, m_NewParentUUID);
    }

    void EntityReparentCommand::Undo()
    {
        Entity entity = m_Scene->FindEntityByUUID(m_EntityUUID);
        if (!entity.IsValid()) return;

        Entity oldParent = m_OldParentUUID.IsValid()
            ? m_Scene->FindEntityByUUID(m_OldParentUUID)
            : Entity{};
        entity.SetParent(oldParent);

        if (m_OldSiblingIndex >= 0)
            CommandUtil::InsertAtSiblingIndex(*m_Scene, entity, oldParent, m_OldSiblingIndex);
        PublishHierarchy(HOp::Reparented, m_EntityUUID, m_OldParentUUID);
    }

    void EntityReparentCommand::Redo() { Execute(); }

    // ---- EntityReorderCommand ----

    EntityReorderCommand::EntityReorderCommand(Scene* scene, Entity entity, Entity target, bool after)
        : m_Scene(scene), m_After(after)
    {
        m_EntityUUID = entity.GetComponent<ID>().Value;
        m_TargetUUID = target.GetComponent<ID>().Value;

        if (entity.HasParent())
            m_OldParentUUID = entity.GetParent().GetComponent<ID>().Value;

        m_OldSiblingIndex = CommandUtil::GetSiblingIndex(entity);
    }

    void EntityReorderCommand::Execute()
    {
        Entity entity = m_Scene->FindEntityByUUID(m_EntityUUID);
        Entity target = m_Scene->FindEntityByUUID(m_TargetUUID);
        if (!entity.IsValid() || !target.IsValid()) return;

        m_Scene->ReorderEntity(entity, target, m_After);
        PublishHierarchy(HOp::Reordered, m_EntityUUID);
    }

    void EntityReorderCommand::Undo()
    {
        Entity entity = m_Scene->FindEntityByUUID(m_EntityUUID);
        if (!entity.IsValid()) return;

        Entity oldParent = m_OldParentUUID.IsValid()
            ? m_Scene->FindEntityByUUID(m_OldParentUUID)
            : Entity{};

        if (entity.GetParent() != oldParent)
            entity.SetParent(oldParent);

        if (m_OldSiblingIndex >= 0)
            CommandUtil::InsertAtSiblingIndex(*m_Scene, entity, oldParent, m_OldSiblingIndex);
        PublishHierarchy(HOp::Reordered, m_EntityUUID);
    }

    void EntityReorderCommand::Redo() { Execute(); }

    // ---- EntityDuplicateCommand ----

    EntityDuplicateCommand::EntityDuplicateCommand(Scene* scene, Entity original)
        : m_Scene(scene)
    {
        m_OriginalUUID = original.GetComponent<ID>().Value;
    }

    void EntityDuplicateCommand::Execute()
    {
        if (m_FirstExecution)
        {
            Entity original = m_Scene->FindEntityByUUID(m_OriginalUUID);
            if (!original.IsValid()) return;

            Entity duplicate = m_Scene->DuplicateEntity(original);
            m_DuplicateUUID = duplicate.GetComponent<ID>().Value;
            m_DuplicateSnapshot = SceneSerializer::SerializeEntitySubtree(duplicate);
            m_FirstExecution = false;
            PublishHierarchy(HOp::Created, m_DuplicateUUID);
        }
        else
        {
            Redo();
        }
    }

    void EntityDuplicateCommand::Undo()
    {
        Entity duplicate = m_Scene->FindEntityByUUID(m_DuplicateUUID);
        if (duplicate.IsValid())
            m_Scene->DestroyEntity(duplicate);
        PublishHierarchy(HOp::Destroyed, m_DuplicateUUID);
    }

    void EntityDuplicateCommand::Redo()
    {
        SceneSerializer::DeserializeEntitySubtree(*m_Scene, m_DuplicateSnapshot);
    }

    Entity EntityDuplicateCommand::GetDuplicatedEntity() const
    {
        return m_Scene->FindEntityByUUID(m_DuplicateUUID);
    }
}
