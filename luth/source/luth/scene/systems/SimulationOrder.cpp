#include "luthpch.h"
#include "luth/scene/systems/SimulationOrder.h"
#include "luth/scene/systems/TransformSystem.h"
#include "luth/scene/systems/PlayerControllerSystem.h"
#include "luth/scene/systems/PhysicsSystem.h"
#include "luth/scene/systems/AnimationSystem.h"
#include "luth/scene/systems/CameraSystem.h"

namespace Luth::SimulationOrder
{
    void Run(Scene* scene, const Systems& systems, bool runGameSystems, f32 frameDt)
    {
        LH_PROFILE_FUNCTION();
        if (!scene) return;

        if (systems.transforms) systems.transforms->Update(scene);
        if (runGameSystems && systems.player) systems.player->Update(scene);
        if (systems.physics) systems.physics->Advance(scene, frameDt);
        if (runGameSystems && systems.animation) systems.animation->Update(scene);

        if (systems.transforms)
        {
            systems.transforms->PropagateDirty(scene);
            // Attachments on attachments (a weapon on a rider on a horse bone) settle one link per pass.
            constexpr u32 k_MaxAttachmentChain = 4;
            bool chained = runGameSystems;
            for (u32 pass = 0; chained && pass < k_MaxAttachmentChain; ++pass)
            {
                chained = false;
                if (!AnimationSystem::ResolveAttachments(scene, &chained)) break;
                systems.transforms->PropagateDirty(scene);
            }
        }
        if (systems.camera) systems.camera->Update(scene);
        if (systems.physics) systems.physics->DrawDebug(scene);
    }

    SimulationMode ResolveMode(bool haveEditor, PlayState playState, bool stepRequested, bool frozen)
    {
        if (frozen) return SimulationMode::Stopped;
        if (!haveEditor || playState == PlayState::Playing) return SimulationMode::Running;
        if (playState == PlayState::Paused && stepRequested) return SimulationMode::Step;
        return SimulationMode::Stopped;
    }
}
