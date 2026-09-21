#include "lepch.h"
#include "luthien/inspectors/ReflectedDrawer.h"
#include "luthien/inspectors/component_drawers/RegisterComponentDrawers.h"
#include "luth/scene/Components.h"
#include "luthien/commands/Commands.h"
#include "luthien/CommandHistory.h"

namespace Luth::ComponentDrawers
{
    using namespace Component;

    void RegisterCharacterController()
    {
        ComponentDrawerOptions opts;
        // Custom OnAdd: if the entity has no Collider, also add a default Capsule Collider in the same
        // CompoundCommand. Collider goes FIRST so EnTT's synchronous on_construct sees a valid pair when
        // CharacterController's signal fires; otherwise the first drain hits Failed (no Collider) and
        // logs the non-capsule warning before it self-heals next frame.
        opts.OnAdd = [](Entity e) {
            Scene* scene = e.GetScene();
            entt::entity ent = (entt::entity)e;
            if (e.HasComponent<Collider>()) {
                CommandHistory::Execute(std::make_unique<ComponentAddCommand<CharacterController>>(
                    "Add Character Controller", scene, ent));
            } else {
                Collider initCol;
                initCol.type = Collider::Type::Capsule;
                initCol.capsule.radius     = 0.4f;
                initCol.capsule.halfHeight = 0.9f;

                std::vector<std::unique_ptr<ICommand>> cmds;
                cmds.push_back(std::make_unique<ComponentAddCommand<Collider>>("Add Capsule Collider", scene, ent, std::move(initCol)));
                cmds.push_back(std::make_unique<ComponentAddCommand<CharacterController>>("Add Character Controller", scene, ent));
                CommandHistory::Execute(std::make_unique<CompoundCommand>("Add Character Controller", std::move(cmds)));
            }
        };

        RegisterReflectedDrawer<CharacterController>(std::move(opts));
    }
}
