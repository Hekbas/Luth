#pragma once

#include "luth/core/types/LuthMath.h"
#include "luth/core/types/LuthTypes.h"

#include <span>
#include <unordered_map>
#include <vector>

namespace Luth
{
    class Mesh;
    struct GeometrySettings;

    // Persistent CPU side of the GPU scene: one stable slot per renderable entity for as long as it exists, so
    // slot-indexed GPU state (the per-view visibility history) and the LOD hysteresis survive across frames even
    // though the per-frame object array is re-packed. Slots reset on a new scene epoch (entity ids recycle).
    // The GPU image of the instance data stays a per-frame tagged-heap region (GPUObjectData): raster readers run
    // on graphics-A, which SceneResources' scene-global buffers cannot order across views. see arch/rendering-pipeline.md
    // invariant: render stage only (BuildGPUObjectBuffer, the TLAS build and the cull of the same frame).
    class GPUScene
    {
    public:
        // One view this frame, for projected LOD error: world camera position and pixels per unit at distance 1.
        struct LodCamera
        {
            Vec3 position{ 0.0f };
            f32  pixelsPerRadian = 0.0f;   // H / (2 tan(fovY/2)); perspective only
            f32  orthoPixelsPerUnit = 0.0f; // > 0: orthographic, error projects without distance
        };

        void BeginFrame(u64 sceneEpoch);
        u32  Acquire(u32 entity);   // stable slot; marks the entity seen this frame
        void EndFrame();            // releases the slots of entities not seen this frame

        // The LOD a slot wants this frame: the coarsest whose projected error is under the threshold for every
        // camera (the finest any view needs), with hysteresis against the committed LOD. `pinLod0` keeps emitters at
        // the area-light geometry. CommitLod records what was actually used (it may differ while a BLAS builds).
        u32  SelectLod(u32 slot, const Mesh& mesh, const Mat4& world, const Vec4& localSphere,
                       std::span<const LodCamera> cameras, const GeometrySettings& settings, bool pinLod0) const;
        u32  PreviousLod(u32 slot) const { return slot < m_Slots.size() && m_Slots[slot].lodValid ? m_Slots[slot].lod : 0u; }
        void CommitLod(u32 slot, u32 lod) { if (slot < m_Slots.size()) { m_Slots[slot].lod = lod; m_Slots[slot].lodValid = true; } }

        u32 SlotCapacity() const { return static_cast<u32>(m_Slots.size()); }
        u32 SlotOf(u32 entity) const;
        u32 LodOf(u32 entity) const;   // this frame's LOD (0 when unknown)
        // The LOD the TLAS instance uses: LodOf, unless a negative-control override pins it (clamped per mesh later).
        u32  TlasLodOf(u32 entity) const { return m_TlasLodOverride >= 0 ? static_cast<u32>(m_TlasLodOverride) : LodOf(entity); }
        void SetTlasLodOverride(i32 lod) { m_TlasLodOverride = lod; }

    private:
        struct Slot { u32 entity = ~0u; u64 seenFrame = 0; u32 lod = 0; bool lodValid = false; };
        std::unordered_map<u32, u32> m_SlotByEntity;
        std::vector<Slot>            m_Slots;
        std::vector<u32>             m_Free;
        u64                          m_Epoch = ~0ull;
        u64                          m_Frame = 0;
        i32                          m_TlasLodOverride = -1;
    };
}
