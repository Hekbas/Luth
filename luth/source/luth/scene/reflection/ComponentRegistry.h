#pragma once

#include "luth/scene/reflection/Reflection.h"

#include <entt/entt.hpp>

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luth
{
    class Scene;
}

// One entry per Luth::Component type: its fields (TypeInfo) plus type-erased ECS operations. Scene files,
// entity snapshots (undo, duplicate, play), the inspector and the tools' property access all iterate this
// table, so a component or field is declared once. Built on first use and immutable after, so any thread may
// read it without a lock. see arch/scene-ecs.md (Component registry).
namespace Luth::Reflect
{
    enum ComponentFlag : u32
    {
        EmptyType  = 1u << 0,   // empty type: presence only, no instance
        HeaderOnly = 1u << 1,   // serialized by the entity header, not under its own key (Bone, Disabled)
    };

    struct ComponentInfo : TypeInfo
    {
        std::string   key;      // JSON key in the entity record ("directionalLight"); empty = not serialized
        std::string   label;    // "Directional Light"
        u32           componentFlags = 0;
        entt::id_type typeId = 0;

        bool  (*has)(const entt::registry&, entt::entity) = nullptr;
        void* (*get)(entt::registry&, entt::entity) = nullptr;           // nullptr for tags
        void  (*emplace)(entt::registry&, entt::entity) = nullptr;       // default value
        void  (*remove)(entt::registry&, entt::entity) = nullptr;
        void  (*patch)(entt::registry&, entt::entity) = nullptr;         // IsDirty + on_update listeners
        // Builds a default instance, loads the record into it and emplaces it, so on_construct listeners
        // (physics) see loaded values rather than defaults.
        void  (*emplaceFromJson)(const ComponentInfo&, entt::registry&, entt::entity, const json&) = nullptr;

        // Legacy-format migration on the freshly loaded instance, before it is emplaced. Gets the record and
        // the destination entity (whose earlier components are already in place).
        std::function<void(void* comp, const json& rec, entt::registry&, entt::entity)> postLoad;

        bool IsTag() const { return (componentFlags & EmptyType) != 0; }
        bool Serialized() const { return !key.empty() && !(componentFlags & HeaderOnly); }

        // Editor state: serialized plus inspector-only fields (Camera aspect), for undo, copy/paste and tools.
        static constexpr u32 k_EditState = Serialize | Edit;
        json SaveEditState(const void* comp) const { return Save(comp, k_EditState); }
        bool Matches(std::string_view name) const;   // type name, JSON key or label, case-insensitive
    };

    class ComponentRegistry
    {
    public:
        static std::span<const ComponentInfo> All();
        static const ComponentInfo* Find(std::string_view name);
        template<typename T> static const ComponentInfo* Of() { return FindById(entt::type_hash<T>::value()); }
        static const ComponentInfo* FindById(entt::id_type id);

        // Writes the keys present in `values` (a component's JSON object, possibly partial) onto the entity's
        // existing component, entity references included, then patches it so dirty flags and on_update
        // listeners (physics rebuilds) fire. False if the entity lacks the component.
        static bool Apply(Scene& scene, entt::entity e, const ComponentInfo& info, const json& values);

        // Writes the record's entity references once every entity of the batch exists.
        struct PendingRef { entt::entity owner; const ComponentInfo* comp; const FieldInfo* field; json uuid; };
        static void CollectRefs(const ComponentInfo& info, const json& rec, entt::entity owner,
                                std::vector<PendingRef>& out);
        static void ResolveRef(Scene& scene, const PendingRef& ref, Entity target);
    };

    template<typename T>
    class ComponentBuilder : public TypeBuilder<T>
    {
    public:
        ComponentBuilder(ComponentInfo& info) : TypeBuilder<T>(info), m_Component(info) {}

        template<typename Fn>
        ComponentBuilder& PostLoad(Fn fn)
        {
            m_Component.postLoad = [fn](void* c, const json& rec, entt::registry& r, entt::entity e) {
                fn(*static_cast<T*>(c), rec, r, e);
            };
            return *this;
        }

    private:
        ComponentInfo& m_Component;
    };
}
