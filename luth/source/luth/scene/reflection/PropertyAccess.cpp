#include "luthpch.h"
#include "luth/scene/reflection/PropertyAccess.h"
#include "luth/scene/Scene.h"
#include "luth/scene/Components.h"

namespace Luth::Reflect
{
    Entity FindEntity(Scene& scene, std::string_view nameOrUuid, std::string& error)
    {
        const std::string key(nameOrUuid);
        if (key.size() == 36 && key[8] == '-')
            if (Entity e = scene.FindEntityByUUID(UUID::FromString(key)); e.IsValid()) return e;

        Entity found;
        u32 matches = 0;
        for (auto [handle, tag] : scene.Registry().view<Component::Tag>().each())
            if (tag.Value == key) { found = { handle, &scene }; ++matches; }
        if (matches == 1) return found;
        error = matches == 0 ? fmt::format("no entity named or with UUID '{}'", key)
                             : fmt::format("{} entities are named '{}'; address one by UUID", matches, key);
        return {};
    }

    bool Resolve(Scene& scene, std::string_view address, PropertyRef& out, std::string& error)
    {
        const std::size_t colon = address.find(':');
        if (colon == std::string_view::npos || colon == 0 || colon + 1 >= address.size())
        {
            error = fmt::format("'{}' is not <entity>:<Component>[.<field>]", address);
            return false;
        }
        const std::string_view target = address.substr(0, colon);
        std::string_view rest = address.substr(colon + 1);
        const std::size_t dot = rest.find('.');
        const std::string_view typeName = rest.substr(0, dot);
        const std::string_view fieldPath = (dot == std::string_view::npos) ? std::string_view{} : rest.substr(dot + 1);

        out = {};
        out.scene = &scene;
        if (target == "scene")
        {
            if (typeName != "environment")
            {
                error = fmt::format("scene has no '{}' (only environment)", typeName);
                return false;
            }
            out.type   = &EnvironmentType();
            out.object = &scene.GetEnvironment();
        }
        else
        {
            Entity e = FindEntity(scene, target, error);
            if (!e.IsValid()) return false;
            const ComponentInfo* info = ComponentRegistry::Find(typeName);
            if (!info)
            {
                error = fmt::format("unknown component '{}'", typeName);
                return false;
            }
            if (!info->has(scene.Registry(), (entt::entity)e))
            {
                error = fmt::format("'{}' has no {}", target, info->name);
                return false;
            }
            out.entity = (entt::entity)e;
            out.comp   = info;
            out.type   = info;
            out.object = info->get(scene.Registry(), out.entity);
        }

        if (!fieldPath.empty())
        {
            out.field = out.type->Find(fieldPath);
            if (!out.field)
            {
                error = fmt::format("{} has no field '{}'", out.type->name, fieldPath);
                return false;
            }
            // An inactive union member shares storage with the active one; writing it would corrupt that.
            if (out.field->Has(Union) && out.object && !out.field->Visible(out.object))
            {
                error = fmt::format("{}.{} is not the active shape; set the type first", out.type->name, fieldPath);
                return false;
            }
        }
        return true;
    }

    json GetProperty(const PropertyRef& ref)
    {
        if (!ref.object) return ref.comp ? json(true) : json(nullptr);   // tag component: presence
        return ref.field ? ref.field->Get(ref.object) : ref.type->Snapshot(ref.object);
    }

    bool SetProperty(const PropertyRef& ref, const json& value, std::string& error)
    {
        if (!ref.object)
        {
            error = "tag components have no fields";
            return false;
        }
        if (ref.field)
        {
            if (!ref.field->Set(ref.object, value, ref.scene))
            {
                error = fmt::format("cannot set {} from {}", ref.field->key, value.dump());
                return false;
            }
            if (ref.comp) ref.comp->patch(ref.scene->Registry(), ref.entity);
            return true;
        }
        if (!value.is_object())
        {
            error = "a whole component takes a JSON object";
            return false;
        }
        if (ref.comp) return ComponentRegistry::Apply(*ref.scene, ref.entity, *ref.comp, value);
        ref.type->Load(ref.object, value, /*applyDefaults=*/false, ComponentInfo::k_EditState);
        return true;
    }

    json ParseValue(std::string_view text)
    {
        json v = json::parse(text, nullptr, /*allow_exceptions=*/false);
        return v.is_discarded() ? json(std::string(text)) : v;
    }

    bool ApplyAssignment(Scene& scene, std::string_view assignment, std::string& error)
    {
        const std::size_t eq = assignment.find('=');
        if (eq == std::string_view::npos)
        {
            error = fmt::format("'{}' is not <address>=<value>", assignment);
            return false;
        }
        PropertyRef ref;
        if (!Resolve(scene, assignment.substr(0, eq), ref, error)) return false;
        return SetProperty(ref, ParseValue(assignment.substr(eq + 1)), error);
    }
}
