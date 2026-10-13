#pragma once

#include "luth/scene/Entity.h"

#include <vector>

namespace Luth
{
    // Camera + editor state needed by RenderingSystem each frame. Despite the name, this carries all per-frame
    // editor inputs (IBL/skybox intensity, selection, outline + grid params) so the engine doesn't depend on
    // luthien/. Populated by App before SystemRegistry::Update<RenderingSystem>().
    struct CameraParams
    {
        Mat4 view       = Mat4(1.0f);
        Mat4 projection = Mat4(1.0f);
        Vec3 position   = Vec3(0.0f);
        float nearZ          = 0.1f;
        float farZ           = 1000.0f;
        bool  enableVolumetricFog = true;
        // Camera cut: this camera does not continue the view's previous render (teleport, programmatic placement,
        // harness jump), so the view's histories reset this render. Navigation never sets it. see ViewHistory.h
        bool  historyReset = false;
        // The camera entity that resolved this view (CameraSystem::ResolveView), 0 for a free camera (editor viewport,
        // harness framing), and the content epoch of its scene. Switching cameras within one scene is a cut without
        // anyone having to say so; a new scene resets through the snapshot instead (see ViewHistory::Begin).
        u64   sourceId    = 0;
        u64   sourceEpoch = 0;
        std::vector<Entity> selectedEntities;

        // Selection-outline + editor-grid params, plumbed through EditorSettings. Runtime-only build leaves defaults intact.
        Vec4 outlineColor          = { 1.0f, 0.6f, 0.0f, 1.0f };
        float outlineWidth          = 1.5f;
        float outlineOccludedAlpha  = 0.65f;

        Vec4 gridAxisXColor    = { 0.80f, 0.10f, 0.15f, 1.00f };
        Vec4 gridAxisZColor    = { 0.10f, 0.25f, 0.80f, 1.00f };
        Vec4 gridColor         = { 0.41f, 0.41f, 0.41f, 0.50f };
        float gridMajorScale    = 1.0f;
        float gridFadeStart     = 20.0f;
        float gridFadeEnd       = 200.0f;
        float gridLineThickness = 1.0f;

        // Editor in-world gizmo scopes + palette. Engine defaults OFF so a runtime build draws nothing;
        // the editor flips them per EditorSettings. Light wireframes use the light's own color, not the
        // palette. Scope: draw when (all || selected&&isSel); All dims unselected to gizmoAlphaUnselected.
        bool lightsSelected  = false;  bool lightsAll  = false;
        bool camerasSelected = false;  bool camerasAll = false;
        bool boundsSelected  = false;  bool boundsAll  = false;
        bool bonesSelected   = false;  bool bonesAll   = false;
        bool fogSelected     = false;  bool fogAll     = false;
        bool windSelected    = false;  bool windAll    = false;
        float gizmoAlphaUnselected  = 0.5f;
        Vec4  gizmoCameraColor      = { 0.706f, 0.706f, 0.863f, 0.706f };
        Vec4  gizmoAABBColor        = { 0.627f, 0.627f, 0.627f, 0.392f };
        Vec4  gizmoAABBSelectedColor= { 1.000f, 0.627f, 0.000f, 0.784f };
        Vec4  gizmoBoneLineColor    = { 0.000f, 1.000f, 0.502f, 0.784f };
        Vec4  gizmoBoneJointColor   = { 1.000f, 1.000f, 0.000f, 1.000f };
        Vec4  gizmoFogColor         = { 0.300f, 0.800f, 1.000f, 0.500f };
        Vec4  gizmoWindColor        = { 0.600f, 0.900f, 1.000f, 0.800f };
    };
}
