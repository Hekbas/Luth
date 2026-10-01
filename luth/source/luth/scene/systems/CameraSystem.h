#pragma once

#include "luth/scene/systems/ISystem.h"
#include "luth/scene/Components.h"
#include "luth/renderer/CameraParams.h"
#include "luth/core/diagnostics/Profiler.h"

namespace Luth
{
    // The engine's camera-to-view step: the scene's active camera (the first Camera whose entity is active in the
    // hierarchy) becomes the view a viewport renders. App uses it for the primary view when no editor supplies
    // one, and the editor's Game panel and the capture harness resolve through it, so every consumer of a scene
    // camera sees the same view. Update refreshes every Camera's cached matrices at the end of the game stage
    // (after transforms propagate) for gameplay code; rendering never reads them.
    //
    // invariant: projections stay Y-up. The view pipeline applies the Vulkan Y-flip once for every view, so a
    // flip here would render upside down.
    class CameraSystem : public ISystem
    {
    public:
        void Update(Scene* scene) override;

        // Fills out's view, projection, position and depth range from the active camera. aspectOverride > 0
        // replaces the component's authored aspect (a capture's output size, a viewport's extent). outAspect, when
        // given, receives the aspect the projection used. Returns false when the scene has no active camera.
        static bool ResolveView(const entt::registry& registry, CameraParams& out, f32 aspectOverride = 0.0f,
                                f32* outAspect = nullptr);

        // The same projection the view uses, for one camera.
        static Mat4 Projection(const Component::Camera& camera, f32 aspect);
    };
}
