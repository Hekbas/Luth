#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/core/EditorHooks.h"
#include "luth/scene/systems/SimulationMode.h"

namespace Luth
{
    class Scene;
    class TransformSystem;
    class PlayerControllerSystem;
    class PhysicsSystem;
    class AnimationSystem;
    class CameraSystem;

    // The game stage's simulation sequence and its state, shared by App and the tests so both exercise one order.
    namespace SimulationOrder
    {
        struct Systems
        {
            TransformSystem*        transforms = nullptr;
            PlayerControllerSystem* player     = nullptr;
            PhysicsSystem*          physics    = nullptr;
            AnimationSystem*        animation  = nullptr;   // Update only; attachments resolve without it
            CameraSystem*           camera     = nullptr;
        };

        // Full propagation (this frame's authored and edited poses) -> player input -> physics -> animation (local
        // writes: root motion) -> dirty propagation -> bone attachments -> dirty propagation -> camera matrices ->
        // physics debug draw.
        // Every simulating system writes Transform or a PresentationPose only; TransformSystem alone writes
        // WorldTransform, so the snapshot taken after this sees one consistent frame. Gameplay systems (player,
        // animation, attachments) run only when runGameSystems; physics always runs and steps per its mode.
        void Run(Scene* scene, const Systems& systems, bool runGameSystems, f32 frameDt);

        // Editing and Paused stop the simulation, Playing (or a runtime with no editor) runs it, a step request while
        // Paused runs one fixed step; the frame debugger's Frozen state stops everything.
        SimulationMode ResolveMode(bool haveEditor, PlayState playState, bool stepRequested, bool frozen);
    }
}
