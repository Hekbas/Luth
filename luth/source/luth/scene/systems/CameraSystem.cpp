#include "luthpch.h"
#include "luth/scene/systems/CameraSystem.h"
#include "luth/scene/Scene.h"

namespace Luth
{
    Mat4 CameraSystem::Projection(const Component::Camera& camera, f32 aspect)
    {
        if (camera.Projection == Component::Camera::ProjectionType::Perspective)
            return Math::Perspective(Math::Radians(camera.VerticalFOV), aspect, camera.NearClip, camera.FarClip);

        const f32 halfH = camera.OrthographicSize * 0.5f;
        const f32 halfW = halfH * aspect;
        return Math::Ortho(-halfW, halfW, -halfH, halfH, camera.OrthographicNear, camera.OrthographicFar);
    }

    bool CameraSystem::ResolveView(const Scene& scene, CameraParams& out, f32 aspectOverride, f32* outAspect)
    {
        auto view = scene.Registry().view<Component::Camera, Component::WorldTransform>();
        for (auto entity : view)
        {
            const auto& world = view.get<Component::WorldTransform>(entity);
            if (!world.ActiveInHierarchy) continue;

            const auto& camera = view.get<Component::Camera>(entity);
            const f32 aspect = aspectOverride > 0.0f ? aspectOverride : camera.AspectRatio;
            const bool perspective = camera.Projection == Component::Camera::ProjectionType::Perspective;

            out.view       = Math::Inverse(world.Matrix);
            out.projection = Projection(camera, aspect);
            out.position   = Vec3(world.Matrix[3][0], world.Matrix[3][1], world.Matrix[3][2]);
            out.nearZ      = perspective ? camera.NearClip : camera.OrthographicNear;
            out.farZ       = perspective ? camera.FarClip : camera.OrthographicFar;
            out.sourceId    = u64(entt::to_integral(entity)) + 1u;   // id + version: a recycled handle still differs
            out.sourceEpoch = scene.GetContentEpoch();
            if (outAspect) *outAspect = aspect;
            return true;
        }
        return false;
    }

    void CameraSystem::Update(Scene* scene)
    {
        LH_PROFILE_FUNCTION();
        auto& registry = scene->Registry();
        auto view = registry.view<Component::Camera, Component::WorldTransform>();
        for (auto entity : view)
        {
            auto [camera, world] = view.get<Component::Camera, Component::WorldTransform>(entity);
            camera.ProjectionMatrix = Projection(camera, camera.AspectRatio);
            camera.ViewMatrix = Math::Inverse(world.Matrix);
            camera.IsDirty = false;
        }
    }
}
