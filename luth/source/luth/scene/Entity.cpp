#include "luthpch.h"
#include "luth/scene/Entity.h"
#include "luth/scene/Components.h"

namespace Luth
{
    using namespace Component;

    Entity::Entity(entt::entity handle, Scene* scene)
        : m_EntityHandle(handle), m_Scene(scene) {
    }

    std::string Entity::GetName() const
    {
        if (HasComponent<Tag>())
            return GetComponent<Tag>().Value;
        return "Unnamed Entity";
    }

    void Entity::SetName(const std::string& name)
    {
        GetComponent<Tag>().Value = name;
    }

    void Entity::SetActive(bool active)
    {
        if (!IsValid()) return;
        auto& registry = m_Scene->Registry();
        if (active) {
            if (registry.all_of<Disabled>(m_EntityHandle))
                registry.remove<Disabled>(m_EntityHandle);
        } else {
            if (!registry.all_of<Disabled>(m_EntityHandle))
                registry.emplace<Disabled>(m_EntityHandle);
        }
        // ActiveInHierarchy rides transform propagation; a dirty pass must revisit this subtree.
        if (auto* transform = registry.try_get<Transform>(m_EntityHandle))
            transform->IsDirty = true;
    }

    bool Entity::IsActive() const
    {
        if (!IsValid()) return false;
        return !m_Scene->Registry().all_of<Disabled>(m_EntityHandle);
    }

    void Entity::SetParent(Entity parent)
    {
        // Prevent invalid parenting
        if (parent == *this || IsAncestorOf(parent)) {
            LH_LOG(Scene, warn, "Invalid parenting operation: Cannot parent to self or descendant");
            return;
        }

        // Remove from old parent
        if (HasComponent<Parent>()) {
            Entity oldParent = GetComponent<Parent>().Value;
            if (oldParent && oldParent.HasComponent<Children>()) {
                auto& children = oldParent.GetComponent<Children>().Value;
                children.erase(std::remove(children.begin(), children.end(), *this), children.end());
            }
        }
        else
        {
            m_Scene->RemoveFromRoots(*this);
        }

        if (parent)
        {
            // Add to new parent
            auto& childrenComp = parent.HasComponent<Children>() ?
                parent.GetComponent<Children>() :
                parent.AddComponent<Children>();
            childrenComp.Value.push_back(*this);

            // Set new parent component
            AddOrReplaceComponent<Parent>().Value = parent;
        }
        else
        {
            // Make root
            m_Scene->AddToRoots(*this);
            if (HasComponent<Parent>()) RemoveComponent<Parent>();
        }
        
        m_Scene->IncrementHierarchyVersion();
    }

    Entity Entity::GetParent() const
    {
        if (HasComponent<Parent>())
            return GetComponent<Parent>().Value;
        return {};
    }

    Entity Entity::GetRoot() const
    {
        Entity current = *this;
        while (current.HasParent())
            current = current.GetParent();
        return current;
    }

    std::vector<Entity> Entity::GetChildren() const
    {
        if (HasComponent<Children>())
            return GetComponent<Children>().Value;
        return {};
    }

    bool Entity::IsDescendantOf(Entity potentialAncestor) const
    {
        Entity current = *this;
        while (current.HasParent()) {
            current = current.GetParent();
            if (current == potentialAncestor) return true;
        }
        return false;
    }

    bool Entity::IsAncestorOf(Entity potentialDescendant) const
    {
        if (!IsValid() || !potentialDescendant.IsValid()) return false;

        Entity current = potentialDescendant;
        while (current.HasParent()) {
            current = current.GetParent();
            if (current == *this) return true;
        }

        return false;
    }
}
