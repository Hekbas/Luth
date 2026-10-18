#include "luthpch.h"
#include "TlasBuilder.h"
#include "VulkanContext.h"
#include "VulkanAccelerationStructure.h"
#include "VulkanBuffer.h"
#include "UploadContext.h"
#include "luth/core/RenderSnapshot.h"
#include "luth/core/diagnostics/Log.h"
#include "luth/jobs/JobSystem.h"
#include "luth/memory/GPUTaggedPageAllocator.h"

#include <algorithm>
#include "luth/renderer/resources/Model.h"
#include "luth/renderer/resources/Mesh.h"
#include "luth/renderer/material/Material.h"
#include "luth/resources/AssetManager.h"
#include "luth/renderer/GPUScene.h"
#include "luth/renderer/lighting/EmissiveLight.h"

#include <vma/vk_mem_alloc.h>
#include <cstring>

namespace Luth
{
    namespace
    {
        constexpr u64 AlignUp(u64 value, u64 alignment)
        {
            return (value + (alignment - 1)) & ~(alignment - 1);
        }

        // CONTRACT: row-major transpose of glm column-major. VkAccelerationStructureInstanceKHR's
        // transform field is a 3x4 row-major matrix (VkTransformMatrixKHR := float[3][4]); our
        // worldMatrix is glm::mat4 (column-major). A naive memcpy ships silently-wrong bounds;
        // validation layer doesn't catch it and rays miss geometry.
        VkTransformMatrixKHR ToVkTransform(const Mat4& m)
        {
            VkTransformMatrixKHR out{};
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 4; ++c)
                    out.matrix[r][c] = m[c][r];
            return out;
        }

        // Cheap u64 mix over the full world matrix: rotation + scale + translation. Mirrors
        // PathTraceSubsystem::ComputeResetHash so a static-mesh rotate/scale (no translation delta)
        // still rebuilds; ~10 us for ~100 instances. materialUUID is folded in because the geometry
        // table carries each instance's material slot: a runtime material reassignment on a static
        // mesh must force a rebuild or GI would shade the secondary hit with the stale material's
        // albedo. see arch/rendering-pipeline.md
        bool IsMarkedEmitter(bool markEmitters, std::span<const u32> emitters, u32 entity)
        {
            return markEmitters && std::binary_search(emitters.begin(), emitters.end(), entity);
        }

        // LUTH_VALIDATION=blasprobe: the stale-reference check's negative control. A throwaway BLAS is created and
        // dropped through the normal deferred destroy; once that destroy has run, one instance is packed at its
        // address and the check must void the run. Restored before the build: the GPU never sees the freed AS.
        struct StaleBlasProbe
        {
            VkDeviceAddress address = 0;
            bool            fired   = false;
            bool Armed() const { return VulkanContext::Get().StaleBlasProbe() && !fired; }
        };
        StaleBlasProbe g_StaleBlasProbe;   // BuildTlas runs on one render job per frame

        u64 HashInstances(std::span<const MeshDrawSnapshot> instances, bool markEmitters, std::span<const u32> emitters,
                          const GPUScene* scene)
        {
            u64 h = 0xcbf29ce484222325ull; // FNV-1a basis
            for (const auto& inst : instances)
            {
                h ^= static_cast<u64>(inst.entity);
                h *= 0x100000001b3ull;
                // Full world matrix (16 floats): rotation + scale + translation.
                const f32* wm = &inst.worldMatrix[0][0];
                for (int j = 0; j < 16; ++j)
                {
                    u32 b; std::memcpy(&b, &wm[j], 4);
                    h ^= b; h *= 0x100000001b3ull;
                }
                h ^= static_cast<u64>(inst.meshIndex);
                h *= 0x100000001b3ull;
                // A model swap keeps the generation (both 0) and meshIndex but changes the BLAS.
                h ^= inst.modelUUID.GetHalf0(); h *= 0x100000001b3ull;
                h ^= inst.modelUUID.GetHalf1(); h *= 0x100000001b3ull;
                // A model reload swaps the instance's BLAS (the previous one goes with the retired model).
                h ^= static_cast<u64>(inst.modelGeneration);
                h *= 0x100000001b3ull;
                // An LOD switch swaps the instance's BLAS: the TLAS must rebuild even though nothing moved.
                h ^= static_cast<u64>(scene ? scene->TlasLodOf(inst.entity) : 0u);
                h *= 0x100000001b3ull;
                h ^= inst.materialUUID.GetHalf0(); h *= 0x100000001b3ull;
                h ^= inst.materialUUID.GetHalf1(); h *= 0x100000001b3ull;
                h ^= static_cast<u64>(inst.materialSlot); h *= 0x100000001b3ull;   // the geometry table carries it
                // Fold RenderMode so an in-place opaque<->cutout edit (same UUID) forces a rebuild;
                // the per-instance TLAS opaque flag depends on it.
                if (inst.materialUUID.IsValid())
                    if (auto mat = AssetManager::GetAsset<Material>(inst.materialUUID))
                    {
                        h ^= static_cast<u64>(mat->GetRenderMode()); h *= 0x100000001b3ull;
                        h ^= (mat->GetTransmission() > 0.0f) ? 1u : 0u; h *= 0x100000001b3ull;   // masks key on it
                        // Fold the emitter bit: an emissive on/off edit (or the feature toggle) must force
                        // a rebuild so the geometry-table bit re-masks in lockstep with the light gatherer.
                        const u64 emit = IsMarkedEmitter(markEmitters, emitters, inst.entity) ? 1u : 0u;
                        h ^= emit; h *= 0x100000001b3ull;
                    }
            }
            return h;
        }

        // GPU geometry-table entry: one per packed TLAS instance, indexed by instanceCustomIndex.
        // Mirrors the GtGeomEntry buffer_reference struct in common/material.slang (std430, 24 B).
        // Static meshes point vertexBDA at the original VB; skinned meshes point it at the per-mesh
        // deformed vertex buffer (both the interleaved Vertex layout) so ray hits read post-skin
        // normals/tangents/UVs, not bind pose. Stride is sizeof(Vertex) for both.
        struct GPUGeometryEntry
        {
            VkDeviceAddress vertexBDA;     // VB (static) or deformed vertex buffer (skinned)
            VkDeviceAddress indexBDA;      // uint32 index buffer device address
            u32             materialSlot;  // index into the Material SSBO
            u32             vertexStride;  // bytes = sizeof(Vertex); bit 31 = emissive-area-light flag
        };
        static_assert(sizeof(GPUGeometryEntry) == 24, "GPUGeometryEntry must match common/material.slang GtGeomEntry (24 B)");

        struct ResolvedMesh
        {
            const Mesh*                      mesh = nullptr;
            const VKAccelerationStructure*   blas = nullptr;
            u32                              lod  = 0;
        };

        // TLAS build arguments, heap-allocated so they outlive BuildTlas until RecordBuild consumes them.
        struct BuildCtx
        {
            VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
            VkAccelerationStructureGeometryKHR          geom{
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
            VkAccelerationStructureBuildRangeInfoKHR    range{};
            const VkAccelerationStructureBuildRangeInfoKHR* pRange = nullptr;
        };

        // The instance's BLAS is the one of the LOD raster draws this frame (GPUScene committed it, falling back to a
        // built LOD), so traced and rasterized geometry are the same triangles. invariant: raster == RT
        ResolvedMesh Resolve(const MeshDrawSnapshot& inst, const GPUScene* scene)
        {
            ResolvedMesh r;
            auto model = ResolveRowModel(inst);
            if (!model) return r;
            auto mesh = model->GetMesh(inst.meshIndex);
            if (!mesh) return r;
            r.mesh = mesh.get();
            r.lod  = scene ? std::min(scene->TlasLodOf(inst.entity), mesh->GetLodCount() ? mesh->GetLodCount() - 1 : 0u) : 0u;
            r.blas = mesh->GetLodBlas(r.lod);
            if (!r.blas) { r.lod = 0; r.blas = mesh->GetBlas().get(); }
            return r;
        }
    }

    u32 TlasBuilder::RefitSkinnedBLASes(VkCommandBuffer cmd,
                                        std::span<const MeshDrawSnapshot> instances,
                                        u32 frameAbs)
    {
        auto& ctx = VulkanContext::Get();
        const auto& rt = ctx.GetRtFn();

        // Pre-resolve + compute aggregate scratch size. Per NVIDIA: each BLAS build in a batched call needs
        // its own scratch sub-region; sum per-mesh, aligned up. A deformable BLAS whose build has not been
        // recorded yet takes its (larger) build scratch + MODE_BUILD; the rest take update scratch.
        const u64 scratchAlign = ctx.GetAsProperties().minAccelerationStructureScratchOffsetAlignment;

        struct RefitEntry
        {
            VKAccelerationStructure* blas;   // non-const: a first build marks it recorded
            const Mesh*              mesh;
            u64                      scratchOffset;
            u64                      scratchSize;
            bool                     firstBuild;
        };
        std::vector<RefitEntry> entries;
        entries.reserve(instances.size());
        u64 totalScratch = 0;
        // Deformable BLASes are per mesh, not per instance, so two instances of one mesh resolve to the same
        // BLAS; listing it twice as src+dst in one build call is invalid usage. One entry per BLAS.
        std::unordered_set<const VKAccelerationStructure*> seen;
        for (const auto& inst : instances)
        {
            if (!inst.isSkinned && !inst.isDeformable) continue;
            ResolvedMesh r = Resolve(inst, nullptr);   // deformed meshes keep LOD 0
            if (!r.blas || !r.blas->IsDeformable()) continue;
            if (!seen.insert(r.blas).second) continue;

            // The deform compute reads the source VB/IB; gate on their upload so neither the deform nor the
            // first build reads a not-yet-resident buffer. Not ready -> skip this frame (stays unbuilt).
            auto vbk = std::dynamic_pointer_cast<VKVertexBuffer>(r.mesh->GetVertexBuffer());
            auto ibk = std::dynamic_pointer_cast<VKIndexBuffer>(r.mesh->GetIndexBuffer());
            const u64 upFence = std::max<u64>(vbk ? vbk->GetUploadFence() : 0, ibk ? ibk->GetUploadFence() : 0);
            if (!UploadContext::Get().IsComplete(upFence)) continue;

            const bool firstBuild = !r.blas->IsBuildRecorded();
            // A BLAS first-built this frame already reflects this frame's deform; skip a redundant same-frame
            // MODE_UPDATE over the identical CURR region.
            if (!firstBuild && r.blas->GetBuildFrameAbs() == frameAbs) continue;
            // A settled wind pose is already in the BLAS. see DeformPlan
            if (!firstBuild && !inst.isSkinned && !r.blas->GetDeformPlan().Deforms(frameAbs)) continue;

            const u64 sz = AlignUp(firstBuild ? r.blas->GetBuildScratchSize()
                                              : r.blas->GetUpdateScratchSize(), scratchAlign);
            entries.push_back({ const_cast<VKAccelerationStructure*>(r.blas), r.mesh, totalScratch, sz, firstBuild });
            totalScratch += sz;
        }
        if (entries.empty()) return 0;

        // AS-build scratch must be DEVICE_LOCAL: the tagged heap is HOST_VISIBLE (the CPU->GPU data
        // path) and NVIDIA's RT accelerator TDRs on it; PushDeletion retires it N+2. see arch/memory.md
        VkBufferCreateInfo scratchCi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        scratchCi.size        = totalScratch;
        scratchCi.usage       = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                              | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        scratchCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkBuffer scratchBuf = VK_NULL_HANDLE;
        VmaAllocation scratchAlloc = VulkanAllocator::AllocateBuffer(
            scratchCi, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, scratchBuf, GpuResourceClass::Count,
                VulkanContext::Get().GetAsProperties().minAccelerationStructureScratchOffsetAlignment);
        if (!scratchBuf) return 0;
        VkBufferDeviceAddressInfo addrInfo{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        addrInfo.buffer = scratchBuf;
        const VkDeviceAddress scratchBase = vkGetBufferDeviceAddress(ctx.GetDevice(), &addrInfo);
        VulkanContext::Get().PushDeletion([scratchBuf, scratchAlloc]() {
            VulkanAllocator::FreeBuffer(scratchBuf, scratchAlloc);
        });

        // invariant: vkCmdBuildAccelerationStructuresKHR retains pointers into these structs until the
        // GPU executes the build, so heap-allocate them to outlive this stack frame; free via PushDeletion.
        struct RefitCtx
        {
            std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
            std::vector<VkAccelerationStructureGeometryKHR>          geoms;
            std::vector<VkAccelerationStructureBuildRangeInfoKHR>    ranges;
            std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> rangePtrs;
        };
        auto* refitCtx = new RefitCtx;
        refitCtx->infos.resize(entries.size());
        refitCtx->geoms.resize(entries.size());
        refitCtx->ranges.resize(entries.size());
        refitCtx->rangePtrs.resize(entries.size());

        for (size_t i = 0; i < entries.size(); ++i)
        {
            const auto& e = entries[i];
            auto ib = std::dynamic_pointer_cast<VKIndexBuffer>(e.mesh->GetIndexBuffer());
            const u32 vertCount  = e.blas->GetVertexCount();
            const u32 primCount  = (ib ? ib->GetCount() : 0) / 3;

            auto& geom = refitCtx->geoms[i];
            geom = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
            geom.geometryType                            = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geom.geometry.triangles.sType                = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
            geom.geometry.triangles.vertexFormat         = VK_FORMAT_R32G32B32_SFLOAT;
            geom.geometry.triangles.vertexData.deviceAddress = e.blas->GetDeformedBdaCurr(frameAbs);
            geom.geometry.triangles.vertexStride         = sizeof(Vertex);
            geom.geometry.triangles.maxVertex            = vertCount - 1;
            geom.geometry.triangles.indexType            = VK_INDEX_TYPE_UINT32;
            geom.geometry.triangles.indexData.deviceAddress = ib ? ib->GetDeviceAddress() : 0;
            geom.flags                                   = 0;

            auto& info = refitCtx->infos[i];
            info = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
            info.type                     = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
            info.flags                    = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR
                                          | VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
            info.mode                     = e.firstBuild ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR
                                                          : VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
            info.srcAccelerationStructure = e.firstBuild ? VK_NULL_HANDLE : e.blas->GetHandle();
            info.dstAccelerationStructure = e.blas->GetHandle();
            info.geometryCount            = 1;
            info.pGeometries              = &refitCtx->geoms[i];
            info.scratchData.deviceAddress = scratchBase + e.scratchOffset;

            refitCtx->ranges[i]    = { primCount, 0u, 0u, 0u };
            refitCtx->rangePtrs[i] = &refitCtx->ranges[i];
        }

        rt.vkCmdBuildAccelerationStructuresKHR(cmd,
                                               static_cast<u32>(refitCtx->infos.size()),
                                               refitCtx->infos.data(),
                                               refitCtx->rangePtrs.data());

        VulkanContext::Get().PushDeletion([refitCtx]() { delete refitCtx; });

        // Mark first-builds recorded so the TLAS gather includes them this frame (post-barrier) and next
        // frame refits them as MODE_UPDATE. The count drives the TLAS ready-generation (H1).
        u32 firstBuilt = 0;
        for (const auto& e : entries)
            if (e.firstBuild) { e.blas->MarkBuildRecorded(frameAbs); ++firstBuilt; }
        return firstBuilt;
    }

    TlasBuildResult TlasBuilder::BuildTlas(std::span<const MeshDrawSnapshot> instances,
                                           u32 frameAbs,
                                           const TlasBuildResult& prev,
                                           u64 blasReadyGen,
                                           bool markEmitters,
                                           std::span<const u32> emitters,
                                           const GPUScene* scene,
                                           bool deformChanging)
    {
        const u64 hash = HashInstances(instances, markEmitters, emitters, scene);
        // A newly first-built BLAS changes the ready-generation but not the instance hash; force one rebuild
        // when the generation advances so the now-ready BLAS is gathered, then hash-reuse resumes.
        if (!deformChanging && prev.tlas != VK_NULL_HANDLE && hash == prev.instanceHash
            && blasReadyGen == prev.blasReadyGen && !g_StaleBlasProbe.Armed())
        {
            TlasBuildResult r = prev;
            r.reused = true;
            return r;
        }

        auto& ctx = VulkanContext::Get();
        const auto& rt = ctx.GetRtFn();
        VkDevice device = ctx.GetDevice();

        // Pack instance buffer + the parallel geometry table in ONE loop so instanceCustomIndex (the
        // packed index) indexes the table 1:1. One VkAccelerationStructureInstanceKHR per resolved mesh
        // with a non-null BLAS; meshes still uploading or with build failures get skipped.
        // CONTRACT: instanceCustomIndex was the entity id (read by no shader); it is
        // now the geometry-table index. restir_gi_initial.comp fetches {vertexBDA, indexBDA, materialSlot,
        // stride} from the table to shade the secondary hit's real material. see arch/rendering-pipeline.md
        std::vector<VkAccelerationStructureInstanceKHR> packed;
        std::vector<GPUGeometryEntry>                   geomEntries;
        bool anyTransmissive = false;
        packed.reserve(instances.size());
        geomEntries.reserve(instances.size());
        for (const auto& inst : instances)
        {
            ResolvedMesh r = Resolve(inst, scene);
            // Skip a BLAS whose build hasn't been recorded yet (deferred static build still pending, or
            // upload not retired): its storage is uninitialized and the TLAS builder would TDR on it. The
            // device address is valid pre-build, so IsBuildRecorded (not address) is the readiness test.
            if (!r.blas || !r.blas->IsBuildRecorded()) continue;

            // Resolve the material once: slot (geom table) + render mode + transmission -> mask + opaque flag.
            // One policy for every ray: a surface that transmits (transmission > 0) or blends (Transparent/Fade)
            // never blocks light, so it carries only the NON-SHADOWING mask that shadow rays (SOLID) cull; world
            // rays (GI, reflections, PT) trace both. Blended instances surface as candidates and pass with
            // probability = coverage (material_bindings_rt BlendCoverage); glass is a surface the PT refracts.
            // Masks mirror common/material.slang's GT_VIS_*. see arch/rendering-pipeline.md
            constexpr u32 kVisSolid = 0x01;
            constexpr u32 kVisGlass = 0x02;
            bool transmits = false;
            u32  matSlot     = 0;  // slot 0 = reserved white material
            bool cutout      = false;
            bool transparent = false;
            bool isEmitter   = false;
            if (inst.materialUUID.IsValid())
            {
                matSlot = inst.materialSlot;
                if (auto mat = AssetManager::GetAsset<Material>(inst.materialUUID))
                {
                    const Material::RenderMode mode = mat->GetRenderMode();
                    transparent = mode == Material::RenderMode::Transparent || mode == Material::RenderMode::Fade;
                    transmits   = mat->GetTransmission() > 0.0f;
                    cutout      = mode == Material::RenderMode::Cutout;
                    isEmitter   = IsMarkedEmitter(markEmitters, emitters, inst.entity);
                }
            }

            VkAccelerationStructureInstanceKHR vkInst{};
            vkInst.transform                              = ToVkTransform(inst.worldMatrix);
            vkInst.instanceCustomIndex                    = static_cast<u32>(packed.size()) & 0x00FFFFFFu;
            vkInst.mask                                   = (transparent || transmits) ? kVisGlass : kVisSolid;
            anyTransmissive = anyTransmissive || transmits;
            vkInst.instanceShaderBindingTableRecordOffset = 0;
            // Cutout and blended surface as candidates for the shader's coverage test; the rest auto-confirm.
            vkInst.flags                                  = (cutout || transparent)
                ? VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR
                : VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR;
            vkInst.accelerationStructureReference         = r.blas->GetDeviceAddress();
            bool probed = false;
            if (g_StaleBlasProbe.Armed())
            {
                if (g_StaleBlasProbe.address == 0)
                {
                    if (auto throwaway = VKAccelerationStructure::CreateStaticBLAS(*r.mesh, r.lod))
                        g_StaleBlasProbe.address = throwaway->GetDeviceAddress();
                }
                else if (!VKAccelerationStructure::IsLiveBlasAddress(g_StaleBlasProbe.address))
                {
                    vkInst.accelerationStructureReference = g_StaleBlasProbe.address;
                    probed = g_StaleBlasProbe.fired = true;
                    LH_LOG(Renderer, warn, "blasprobe: packing destroyed BLAS 0x{:x}", g_StaleBlasProbe.address);
                }
            }
            if (!VKAccelerationStructure::IsLiveBlasAddress(vkInst.accelerationStructureReference))
                VulkanContext::ReportValidationError("TLAS instance references a destroyed BLAS");
            if (probed) vkInst.accelerationStructureReference = r.blas->GetDeviceAddress();
            packed.push_back(vkInst);

            // Skinned meshes source attributes from the deformed vertex buffer (post-skin pos/normal/
            // tangent + passthrough UVs, interleaved Vertex layout) so ray hits shade with the same
            // deformed basis raster sees; static meshes read the original VB. Both use the interleaved
            // Vertex layout (sizeof(Vertex)), so GatherHitGeometry reads either unchanged.
            auto ib = std::dynamic_pointer_cast<VKIndexBuffer>(r.mesh->GetIndexBuffer());
            GPUGeometryEntry ge{};
            if (r.blas->IsDeformable())
            {
                ge.vertexBDA = r.blas->GetDeformedBdaCurr(frameAbs);
            }
            else
            {
                auto vb = std::dynamic_pointer_cast<VKVertexBuffer>(r.mesh->GetVertexBuffer());
                ge.vertexBDA = vb ? vb->GetDeviceAddress() : 0;
            }
            // The LOD's index range: hit primitive i reads indices [3i, 3i+3) of the BLAS it was built from.
            ge.indexBDA     = ib ? ib->GetDeviceAddress() + u64(r.mesh->GetLod(r.lod).FirstIndex) * sizeof(u32) : 0;
            ge.materialSlot = matSlot;
            // Stride is sizeof(Vertex); bit 31 flags an emissive AREA LIGHT (DI owns its direct lighting,
            // so restir_gi_initial drops its on-hit emission seed). GatherHitGeometry masks bit 31 before >>2.
            ge.vertexStride = static_cast<u32>(sizeof(Vertex)) | (isEmitter ? 0x80000000u : 0u);
            geomEntries.push_back(ge);
        }

        TlasBuildResult result{};
        result.instanceHash  = hash;
        result.instanceCount = static_cast<u32>(packed.size());
        result.blasReadyGen  = blasReadyGen;
        result.hasTransmissive = anyTransmissive;

        if (packed.empty())
        {
            // Empty TLAS: return null handle; Set 0 binding 6 will bind VK_NULL_HANDLE this frame.
            return result;
        }

        // Per-frame instance buffer (mapped-sequential write; small data, no benefit from staging).
        const VkDeviceSize instanceBytes = packed.size() * sizeof(VkAccelerationStructureInstanceKHR);
        VkBufferCreateInfo instCi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        instCi.size  = instanceBytes;
        instCi.usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR
                     | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                     | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        instCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkBuffer instBuffer = VK_NULL_HANDLE;
        void* instMapped = nullptr;
        VmaAllocation instAlloc = VulkanAllocator::AllocateMappedSequentialBuffer(instCi, instBuffer, &instMapped);
        std::memcpy(instMapped, packed.data(), instanceBytes);
        VulkanAllocator::FlushSlice(instAlloc, 0, instanceBytes);
        VkBufferDeviceAddressInfo instAddr{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        instAddr.buffer = instBuffer;
        const VkDeviceAddress instBda = vkGetBufferDeviceAddress(device, &instAddr);

        // Instance buffer retires N+2; by then this frame's TLAS build has long completed.
        VulkanContext::Get().PushDeletion([instBuffer, instAlloc]() {
            VulkanAllocator::FreeBuffer(instBuffer, instAlloc);
        });

        // Geometry table (host-visible SSBO, BDA-deref'd by restir_gi_initial.comp). UNLIKE the
        // instance buffer it is NOT retired here: it shares the TLAS lifetime (read every frame the
        // TLAS is bound, including hash-skipped frames). Caller PushDeletion-s the prior table only
        // when a rebuild replaces it (same handling as result.storageBuffer).
        const VkDeviceSize geomBytes = geomEntries.size() * sizeof(GPUGeometryEntry);
        VkBufferCreateInfo geomCi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        geomCi.size        = geomBytes;
        geomCi.usage       = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        geomCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;  // host-written, read only on AsyncCompute
        void* geomMapped = nullptr;
        result.geomTableAlloc = VulkanAllocator::AllocateMappedSequentialBuffer(geomCi, result.geomTableBuffer, &geomMapped);
        if (!result.geomTableBuffer)
        {
            // Geom-table alloc failed (host-visible OOM / fragmentation). Abort the build: return an
            // empty result so GetTlas() falls back to the persistent empty TLAS. Binding a REAL TLAS
            // with a null table BDA would let a committed hit deref a null buffer_reference in
            // restir_gi_initial.comp (device lost). Nothing to free: only the instance buffer was
            // allocated this call, and it is already PushDeletion-queued above.
            return TlasBuildResult{};
        }
        std::memcpy(geomMapped, geomEntries.data(), geomBytes);
        VulkanAllocator::FlushSlice(result.geomTableAlloc, 0, geomBytes);
        VkBufferDeviceAddressInfo geomAddr{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        geomAddr.buffer     = result.geomTableBuffer;
        result.geomTableBDA = vkGetBufferDeviceAddress(device, &geomAddr);

        // Per-build context heap-allocated so its lifetime extends past BuildTlas's stack frame.
        // Vulkan's vkCmdBuildAccelerationStructuresKHR may keep pointers to the geometry / build /
        // range structs until the command executes on the GPU; stack-local versions would die after
        // BuildTlas returns and subsequent passes' stack frames could clobber the bytes. The block
        // is freed via PushDeletion (N+2 frames out, same lifetime as the storage buffer).
        auto* ctx_ = new BuildCtx;

        // Geometry desc for the TLAS: INSTANCES type points at the packed instance buffer.
        ctx_->geom.geometryType                          = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        ctx_->geom.geometry.instances.sType              = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        ctx_->geom.geometry.instances.arrayOfPointers    = VK_FALSE;
        ctx_->geom.geometry.instances.data.deviceAddress = instBda;
        ctx_->geom.flags                                 = 0;

        const u32 primitiveCount = static_cast<u32>(packed.size());

        ctx_->buildInfo.type          = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        ctx_->buildInfo.flags         = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        ctx_->buildInfo.mode          = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        ctx_->buildInfo.geometryCount = 1;
        ctx_->buildInfo.pGeometries   = &ctx_->geom;

        VkAccelerationStructureBuildSizesInfoKHR sizes{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
        rt.vkGetAccelerationStructureBuildSizesKHR(
            device,
            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
            &ctx_->buildInfo,
            &primitiveCount,
            &sizes);

        // Per-frame TLAS storage (VMA, PushDeletion; drains N+2). CONCURRENT so RtSunShadowsPass
        // raygen can read it from the AsyncCompute queue without a queue-family-ownership transfer.
        VkBufferCreateInfo storageCi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        storageCi.size        = sizes.accelerationStructureSize;
        storageCi.usage       = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR
                              | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        VulkanContext::Get().ApplyConcurrentSharing(storageCi);
        result.storageAlloc = VulkanAllocator::AllocateBuffer(
            storageCi, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, result.storageBuffer);

        // AS-build scratch must be DEVICE_LOCAL: the tagged-heap path
        // (AllocateMappedSequentialBuffer) returns HOST_VISIBLE memory, the documented CPU->GPU
        // data path; wrong tool for GPU-only scratch (NVIDIA's RT hardware accelerator can TDR
        // on HOST_VISIBLE scratch). Mirrors BuildEmptyTlas's pattern. PushDeletion N+2 retires
        // it on the same schedule as the persistent instance buffer.
        const u64 scratchAlign = ctx.GetAsProperties().minAccelerationStructureScratchOffsetAlignment;
        const u64 scratchSize  = AlignUp(sizes.buildScratchSize, scratchAlign);
        VkBufferCreateInfo scratchCi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        scratchCi.size        = scratchSize;
        scratchCi.usage       = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                              | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        scratchCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkBuffer scratchBuf = VK_NULL_HANDLE;
        VmaAllocation scratchAlloc = VulkanAllocator::AllocateBuffer(
            scratchCi, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, scratchBuf, GpuResourceClass::Count,
                VulkanContext::Get().GetAsProperties().minAccelerationStructureScratchOffsetAlignment);
        if (!scratchBuf)
        {
            // Build-scratch alloc failed: the TLAS handle was never created, so the storage + geom
            // tables allocated above would never be retired by the caller's tlas-keyed cleanup. Free
            // them here and return empty (GetTlas() falls back to the persistent empty TLAS).
            if (result.geomTableBuffer) VulkanAllocator::FreeBuffer(result.geomTableBuffer, result.geomTableAlloc);
            if (result.storageBuffer)   VulkanAllocator::FreeBuffer(result.storageBuffer, result.storageAlloc);
            return TlasBuildResult{};
        }
        VkBufferDeviceAddressInfo scratchAddr{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        scratchAddr.buffer = scratchBuf;
        const VkDeviceAddress scratchBda = vkGetBufferDeviceAddress(device, &scratchAddr);
        VulkanContext::Get().PushDeletion([scratchBuf, scratchAlloc]() {
            VulkanAllocator::FreeBuffer(scratchBuf, scratchAlloc);
        });

        // Create TLAS handle bound to per-frame storage.
        VkAccelerationStructureCreateInfoKHR asCi{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
        asCi.buffer = result.storageBuffer;
        asCi.offset = 0;
        asCi.size   = sizes.accelerationStructureSize;
        asCi.type   = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        rt.vkCreateAccelerationStructureKHR(device, &asCi, nullptr, &result.tlas);
        VulkanContext::SetDebugName(result.tlas, "TLAS");

        ctx_->buildInfo.dstAccelerationStructure  = result.tlas;
        ctx_->buildInfo.scratchData.deviceAddress = scratchBda;

        ctx_->range.primitiveCount = primitiveCount;
        ctx_->pRange = &ctx_->range;
        result.pendingBuild = ctx_;

        // Heap context retires N+2 frames out; by then the GPU has long finished the build.
        VulkanContext::Get().PushDeletion([ctx_]() { delete ctx_; });

        return result;
    }

    void TlasBuilder::RecordBuild(VkCommandBuffer cmd, TlasBuildResult& result)
    {
        if (!result.pendingBuild) return;
        auto* c = static_cast<BuildCtx*>(result.pendingBuild);
        VulkanContext::Get().GetRtFn().vkCmdBuildAccelerationStructuresKHR(cmd, 1, &c->buildInfo, &c->pRange);
        result.pendingBuild = nullptr;
    }
}
