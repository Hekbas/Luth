#include "lepch.h"
#include "luthien/inspectors/ReflectedDrawer.h"
#include "luthien/inspectors/component_drawers/RegisterComponentDrawers.h"
#include "luth/scene/Components.h"

namespace Luth::ComponentDrawers
{
    using namespace Component;

    void RegisterDirectionalLight() { RegisterReflectedDrawer<DirectionalLight>(); }
}
