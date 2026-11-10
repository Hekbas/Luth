#include "luthpch.h"
#include "luth/renderer/DrawListBuilder.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/renderer/draw/DrawFacing.h"
#include "luth/renderer/draw/DrawList.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/resources/Model.h"
#include "luth/resources/AssetManager.h"
#include "luth/renderer/backend/vulkan/UploadContext.h"
#include "luth/renderer/GPUScene.h"

namespace Luth
{
    void DrawListBuilder::Build(const RenderSnapshot& snapshot,
                                const std::unordered_map<entt::entity, u32>& entityToSSBOIndex,
                                const GPUScene& scene,
                                DrawList& out)
    {
        LH_PROFILE_FUNCTION();

        out.Clear();

        // Sample the upload timeline once; gate each mesh below so a draw never references a VB/IB whose
        // async upload has not retired (the deferred BLAS build no longer waits on it). Progressive load.
        const u64 uploadDone = UploadContext::Get().CompletedUploadValue();

        for (const MeshDrawSnapshot& meshSnap : snapshot.meshes)
        {
            // Entities absent from entityToSSBOIndex were skipped by BuildGPUObjectBuffer (over
            // no GetMesh, unready deformed buffer, etc.); drawing them via indirect would reference stale SSBO slots.
            entt::entity entity = static_cast<entt::entity>(meshSnap.entity);
            auto ssboIt = entityToSSBOIndex.find(entity);
            if (ssboIt == entityToSSBOIndex.end()) continue;

            auto model = ResolveRowModel(meshSnap);
            if (!model) continue;
            auto mesh = model->GetMesh(meshSnap.meshIndex);
            if (!mesh) continue;

            // Skip until this mesh's VB/IB upload retires, so no draw reads a not-yet-resident buffer.
            auto vbuf = mesh->GetVertexBuffer();
            auto ibuf = mesh->GetIndexBuffer();
            const u64 upFence = std::max<u64>(vbuf ? vbuf->GetUploadFence() : 0, ibuf ? ibuf->GetUploadFence() : 0);
            if (upFence > uploadDone) continue;

            if (ibuf)
                out.visibleTriCount += mesh->GetDrawRange(scene.LodOf(meshSnap.entity)).indexCount / 3;

            DrawCommand dc;
            dc.modelMatrix    = meshSnap.worldMatrix;
            dc.materialSlot   = 0;
            dc.model          = model;
            dc.meshIndex      = meshSnap.meshIndex;
            dc.entity         = entity;
            dc.gpuObjectIndex = ssboIt->second;
            dc.lod            = scene.LodOf(meshSnap.entity);   // committed by BuildGPUObjectBuffer this frame
            dc.range          = mesh->GetDrawRange(dc.lod);
            dc.entityIndex    = ssboIt->second + 1;

            Material::RenderMode mode = Material::RenderMode::Opaque;
            Material::CullMode   cullMode = Material::CullMode::Back;
            bool                 transmits = false;
            if (meshSnap.materialUUID.IsValid())
            {
                auto material = AssetManager::GetAsset<Material>(meshSnap.materialUUID);
                if (material)
                {
                    dc.materialSlot = meshSnap.materialSlot;
                    mode     = material->GetRenderMode();
                    cullMode = material->GetCullMode();
                    transmits = material->GetTransmission() > 0.0f;
                    // Variant 0 = stock decode in RT + transparent (unregistered or beyond the variant cap);
                    // leave the raster override unset too so every tier agrees on stock. invariant: raster==RT.
                    // Read from the snapshot, the same game stage that uploaded the material's params + flags.
                    if (meshSnap.graphShaderUUID.IsValid())
                        dc.fragShaderUUID = meshSnap.graphShaderUUID;
                }
            }
            dc.cullMode = cullMode;
            dc.mirrored = IsMirrored(meshSnap.worldMatrix);

            if (meshSnap.isSkinned)
            {
                dc.isSkinned  = true;
                dc.boneOffset = meshSnap.boneOffset;
            }
            dc.isDeformable = meshSnap.isDeformable;
            dc.isDeformed   = dc.isSkinned || dc.isDeformable;

            // Transmission picks the transparent path whatever the render mode, like the TLAS mask.
            if (transmits) { out.transparent.push_back(dc); continue; }
            switch (mode)
            {
                case Material::RenderMode::Cutout:      out.cutout.push_back(dc);      break;
                case Material::RenderMode::Transparent:
                case Material::RenderMode::Fade:        out.transparent.push_back(dc); break;
                default:                                out.opaque.push_back(dc);      break;
            }
        }
    }
}
