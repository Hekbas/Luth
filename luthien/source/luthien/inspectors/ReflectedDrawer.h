#pragma once

#include "luthien/inspectors/ComponentDrawerRegistry.h"
#include "luth/scene/reflection/ComponentRegistry.h"

namespace Luth
{
    // Draws a component's editable fields from its registry entry and records each committed edit as one
    // ComponentEditCommand. Drags apply live (and patch the component) so physics and lights preview.
    void DrawReflectedFields(Entity entity, const Reflect::ComponentInfo& info);

    // Inspector entry for a component that needs no hand-written body.
    template<typename T>
    void RegisterReflectedDrawer(ComponentDrawerOptions opts = {})
    {
        const Reflect::ComponentInfo* info = Reflect::ComponentRegistry::Of<T>();
        LH_CORE_ASSERT(info, "component missing from the registry");
        ComponentDrawerRegistry::Register<T>(info->label.c_str(),
            [info](Entity e, T&) { DrawReflectedFields(e, *info); }, std::move(opts));
    }
}
