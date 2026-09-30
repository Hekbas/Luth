#pragma once

#include "luth/core/types/LuthMath.h"
#include "luth/core/types/LuthTypes.h"

namespace Luth::Component
{
    // Transform pair attached to every spatial entity. `Transform` holds the editable TRS plus a
    // cached LocalMatrix gated by IsDirty; `WorldTransform` is the level-parallel result that
    // TransformSystem produces and that every downstream system reads. Systems write only Transform;
    // TransformSystem alone writes WorldTransform (a full pass, then dirty passes after simulation).
    struct Transform {
        Vec3 Position = { 0.0f, 0.0f, 0.0f };
        Vec3 Rotation = { 0.0f, 0.0f, 0.0f }; // Euler angles (degrees)
        Vec3 Scale    = { 1.0f, 1.0f, 1.0f };

        Mat4 LocalMatrix = Mat4(1.0f);
        bool IsDirty = true;
    };

    struct WorldTransform {
        Mat4 Matrix = Mat4(1.0f);
        bool ActiveInHierarchy = true;  // false if this entity or any ancestor is Disabled
        u32  PassStamp = 0;             // TransformSystem pass that last recomputed it (runtime only)
    };

    // The world matrix a simulating system presents this frame in place of the TRS: physics interpolates between
    // its last two fixed steps, a bone attachment rides its bone (shear included). Transform keeps the simulation
    // or authored state, so nothing that reads Transform as an input (kinematic targets, body rebuilds, gameplay)
    // sees a blended pose. TransformSystem honours it only in the frame it was written (Frame == Time frame
    // count), so an entity whose producer stopped running falls back to its Transform. Runtime only.
    struct PresentationPose {
        Mat4 World = Mat4(1.0f);
        u32  Frame = 0;
    };
}
