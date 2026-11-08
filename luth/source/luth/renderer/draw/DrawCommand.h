#pragma once

#include "luth/core/types/LuthMath.h"
#include "luth/core/UUID.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/resources/Model.h"

#include <entt/entt.hpp>
#include <memory>
#include <cstddef>

namespace Luth
{
    // Per-draw data structures used across the renderer. DrawCommand is the CPU-side entry
    // assembled by DrawListBuilder. ObjectPushConstants packs the small per-draw values pushed
    // at each Bind. GPUObjectData is the SSBO layout (std430, 192B) consumed by gpu_cull.slang
    // and the PBR vertex shader, so its layout must stay in lockstep with the GLSL counterpart.
    struct DrawCommand {
        Mat4 modelMatrix;
        u32 materialSlot;
        std::shared_ptr<Model> model;
        u32 meshIndex;
        u32 entityIndex = 0;
        entt::entity entity = entt::null;
        Material::CullMode cullMode = Material::CullMode::Back;
        bool mirrored = false;       // modelMatrix has a negative determinant: front faces wind clockwise
        UUID fragShaderUUID = UUID::Invalid();  // node-graph frag override; invalid = stock pbr fragment
        bool isSkinned = false;
        bool isDeformable = false;   // static wind-deformable; routes through the deformed pipeline
        bool isDeformed = false;     // = isSkinned || isDeformable: reads the deformed buffer (NOT selectionMask)
        u32 boneOffset = 0;
        u32 gpuObjectIndex = 0;  // 0-based index into GPUObjectData SSBO / IndirectBuffer
        u32 lod = 0;             // this frame's LOD (raster and TLAS agree on it)
        MeshDrawRange range;     // pooled draw parameters for `lod`
    };

    struct ObjectPushConstants {
        Mat4 modelMatrix;  // 64 bytes
        u32 materialIndex;      // 4 bytes: index into material SSBO
        u32 shadeMode;          // 4 bytes
        u32 entityID;           // 4 bytes: entity index for picking
        u32 boneOffset;         // 4 bytes: base index into BoneMatrices SSBO (0 for static)
    };

    // Per-object data uploaded to GPU SSBO each frame (std430 layout, 192 bytes)
    struct GPUObjectData {
        Mat4 model;          // 64B
        Mat4 prevModel;      // 64B: frame N-1's worldMatrix (motion vectors)
        Vec4 boundingSphere; // 16B: xyz=center (local space), w=radius (local space)
        u32 materialIndex;        // 4B
        u32 shadeMode;            // 4B
        u32 entityID;             // 4B
        u32 boneOffset;           // 4B
        u32 indexCount;           // 4B
        u32 firstIndex;           // 4B
        i32 vertexOffset;         // 4B
        u32 prevBoneOffset;       // 4B: offset into BoneMatrixBuffer's prev-bones region
        u64 deformedBdaCurr;      // 8B: CURR-region deformed-vertex buffer address (0 for rigid)
        u64 deformedBdaPrev;      // 8B: PREV-region (motion); GLSL mirrors read both as uvec2
    };
    static_assert(sizeof(GPUObjectData) == 192, "GPUObjectData std430 layout must stay in lockstep with the GLSL block");
    static_assert(offsetof(GPUObjectData, deformedBdaCurr) == 176, "deformed BDAs must sit at offset 176 (8-aligned, no pad)");
}
