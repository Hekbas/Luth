#pragma once

#include "luthien/commands/ICommand.h"
#include "luthien/MultiEdit.h"
#include "luth/core/UUID.h"
#include "luth/scene/Scene.h"
#include "luth/scene/Entity.h"
#include "luth/scene/Components.h"
#include "luth/scene/reflection/ComponentRegistry.h"

#include <string>
#include <utility>
#include <vector>

namespace Luth
{
    // Type-erased component edit through the registry: old and new are the component's serialized JSON. Used by
    // the reflected inspector, registry copy/paste and the control channel. With `field` set and a multi-edit
    // selection active, only that field is broadcast to the other targets, each keeping its own old state.
    class ComponentEditCommand : public ICommand
    {
    public:
        using json = Reflect::json;

        ComponentEditCommand(std::string name, Scene* scene, entt::entity entity, const Reflect::ComponentInfo& info,
                             json oldValue, json newValue, std::string field = {})
            : m_Name(std::move(name)), m_Scene(scene), m_Info(&info),
              m_Old(std::move(oldValue)), m_New(std::move(newValue))
        {
            m_EntityUUID = Entity{ entity, scene }.GetComponent<Component::ID>().Value;
            if (field.empty() || !MultiEdit::Active()) return;

            const Reflect::FieldInfo* f = info.Find(field);
            const json* v = f ? Reflect::FindPath(m_New, f->key) : nullptr;
            if (!v) return;
            for (const UUID& id : MultiEdit::Targets())
            {
                Entity t = scene->FindEntityByUUID(id);
                if (!t.IsValid() || id == m_EntityUUID || !info.has(scene->Registry(), (entt::entity)t)) continue;
                json before = info.SaveEditState(info.get(scene->Registry(), (entt::entity)t));
                json after  = before;
                Reflect::SetPath(after, f->key, *v);
                m_Targets.push_back({ id, std::move(before), std::move(after) });
            }
        }

        void Execute() override { Apply(false); }
        void Undo()    override { Apply(true); }
        const char* GetName() const override { return m_Name.c_str(); }

        bool IsNoOp() const { return m_Old == m_New && m_Targets.empty(); }

    private:
        struct Target { UUID id; json before, after; };

        void ApplyTo(const UUID& id, const json& v)
        {
            Entity e = m_Scene->FindEntityByUUID(id);
            if (e.IsValid()) Reflect::ComponentRegistry::Apply(*m_Scene, (entt::entity)e, *m_Info, v);
        }

        void Apply(bool undo)
        {
            ApplyTo(m_EntityUUID, undo ? m_Old : m_New);
            for (const auto& t : m_Targets) ApplyTo(t.id, undo ? t.before : t.after);
        }

        std::string m_Name;
        Scene* m_Scene;
        const Reflect::ComponentInfo* m_Info;
        UUID m_EntityUUID;
        json m_Old, m_New;
        std::vector<Target> m_Targets;
    };

    // Scene environment (sky, exposure) edit as its registry JSON, so Render panel and tool edits undo like
    // component edits. The scene object outlives its history: opening another scene clears CommandHistory.
    class EnvironmentEditCommand : public ICommand
    {
    public:
        using json = Reflect::json;

        EnvironmentEditCommand(std::string name, Scene* scene, json oldValue, json newValue)
            : m_Name(std::move(name)), m_Scene(scene), m_Old(std::move(oldValue)), m_New(std::move(newValue)) {}

        void Execute() override { Apply(m_New); }
        void Undo()    override { Apply(m_Old); }
        const char* GetName() const override { return m_Name.c_str(); }
        bool IsNoOp() const { return m_Old == m_New; }

    private:
        void Apply(const json& v)
        {
            Reflect::EnvironmentType().Load(&m_Scene->GetEnvironment(), v, /*applyDefaults=*/false,
                                            Reflect::ComponentInfo::k_EditState);
        }

        std::string m_Name;
        Scene* m_Scene;
        json m_Old, m_New;
    };
}
