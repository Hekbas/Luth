#pragma once

#include "luth/scene/reflection/ComponentRegistry.h"

#include <string>
#include <string_view>

namespace Luth
{
    class Scene;
}

// Text addressing of reflected scene state, shared by LuthShot --set and the editor control channel:
//   <entity>:<Component>[.<field.path>]    entity = tag (must be unique) or UUID; Component = type name, JSON key
//                                          or label ("Sun:DirectionalLight.intensity", "Floor:collider.box.halfExtents")
//   scene:environment[.<field.path>]       the scene's SceneEnvironment ("scene:environment.sky.rotation")
// An empty field path addresses the whole component (a JSON object).
namespace Luth::Reflect
{
    struct PropertyRef
    {
        Scene*               scene   = nullptr;
        entt::entity         entity  = entt::null;
        const ComponentInfo* comp    = nullptr;   // null for scene:environment
        const TypeInfo*      type    = nullptr;
        const FieldInfo*     field   = nullptr;   // null = whole component
        void*                object  = nullptr;   // component instance or SceneEnvironment
    };

    // Entity by unique tag or by UUID string; errors name the ambiguity.
    Entity FindEntity(Scene& scene, std::string_view nameOrUuid, std::string& error);

    bool Resolve(Scene& scene, std::string_view address, PropertyRef& out, std::string& error);

    json GetProperty(const PropertyRef& ref);
    // Writes the value (a partial JSON object when addressing a whole component) and patches the component.
    bool SetProperty(const PropertyRef& ref, const json& value, std::string& error);

    // "<address>=<value>" with the value parsed as JSON, or taken as a string when it is not JSON (Sphere).
    bool ApplyAssignment(Scene& scene, std::string_view assignment, std::string& error);
    json ParseValue(std::string_view text);
}
