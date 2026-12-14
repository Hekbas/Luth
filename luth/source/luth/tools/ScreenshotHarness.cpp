#include "luthpch.h"
#include "luth/tools/ScreenshotHarness.h"

#include "luth/scene/Scene.h"
#include "luth/scene/Components.h"
#include "luth/scene/Entity.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/scene/systems/SystemRegistry.h"
#include "luth/scene/systems/CameraSystem.h"
#include "luth/renderer/RenderPipeline.h"
#include "luth/renderer/Renderer.h"
#include "luth/renderer/CameraParams.h"
#include "luth/renderer/backend/vulkan/VulkanContext.h"
#include "luth/renderer/backend/vulkan/VulkanTexture.h"
#include "luth/renderer/backend/vulkan/VulkanAllocator.h"
#include "luth/renderer/backend/vulkan/UploadContext.h"
#include "luth/resources/Image.h"
#include "luth/resources/AssetManager.h"
#include "luth/renderer/resources/Model.h"
#include "luth/renderer/FrameTargets.h"
#include "luth/tools/ImageMetrics.h"
#include "luth/renderer/lighting/EmissiveLightGatherer.h"
#include "luth/renderer/settings/HarnessRenderSettings.h"
#include "luth/renderer/lighting/LightGatherer.h"
#include "luth/scene/systems/LightingSystem.h"
#include "luth/scene/SceneSerializer.h"
#include "luth/scene/AssetLinks.h"
#include "luth/scene/reflection/PropertyAccess.h"
#include "luth/renderer/settings/RenderSettingsIO.h"
#include "luth/renderer/material/Material.h"
#include <algorithm>
#include <array>
#include <fstream>
#include <cstring>

#include <vma/vk_mem_alloc.h>

namespace Luth
{
    using namespace Component;

    // World-space bounds of everything drawable, via the same bind-pose AABB lookup DebugGizmos::DrawAABBs
    // uses. Corners are transformed individually because a rotated model's world AABB is not the transform
    // of its local one.
    static AABB ComputeSceneBounds(entt::registry& reg)
    {
        AABB bounds;
        for (auto e : reg.view<WorldTransform, MeshRenderer>())
        {
            auto& wt = reg.get<WorldTransform>(e);
            auto& mr = reg.get<MeshRenderer>(e);

            auto model = AssetManager::GetAsset<Model>(mr.ModelUUID);
            if (!model) continue;
            auto& meshes = model->GetMeshesData();
            if (mr.MeshIndex >= meshes.size()) continue;

            const AABB& local = meshes[mr.MeshIndex].BindPoseAABB;
            if (!local.IsValid()) continue;

            for (int c = 0; c < 8; ++c) {
                const Vec3 corner{
                    (c & 1) ? local.Max.x : local.Min.x,
                    (c & 2) ? local.Max.y : local.Min.y,
                    (c & 4) ? local.Max.z : local.Min.z };
                const Vec4 world = wt.Matrix * Vec4(corner, 1.0f);
                bounds.Expand(Vec3(world));
            }
        }
        return bounds;
    }

    // Fallback for scenes authored against the editor camera, which is most of them: no Camera entity
    // exists, so frame the scene's bounds from a three-quarter view instead of rendering an empty sky.
    bool ScreenshotHarness::AutoFrame(CameraParams& out)
    {
        Scene* scene = SystemRegistry::GetScene();
        if (!scene) return false;

        const AABB bounds = ComputeSceneBounds(scene->Registry());
        if (!bounds.IsValid()) return false;

        // Streaming keeps growing the bounds, so restart the warmup whenever the framing moves: TAA and
        // ReSTIR would otherwise be converging against a camera that is still being decided.
        const bool moved = !m_LastBounds.IsValid()
                        || Math::Length(bounds.Min - m_LastBounds.Min) > 0.001f
                        || Math::Length(bounds.Max - m_LastBounds.Max) > 0.001f;
        if (moved) {
            m_LastBounds = bounds;
            if (!m_InSequence) m_Rendered = 0;
        }

        const Vec3  center = bounds.Center();
        const float radius = Math::Max(Math::Length(bounds.Extents()), 0.001f);

        const float fovY = Math::Radians(45.0f);
        const float aspect = static_cast<float>(m_Spec.width) / static_cast<float>(m_Spec.height);
        // Fit by the tighter of the two axes so wide scenes are not clipped at the sides.
        const float fovFit = (aspect < 1.0f) ? 2.0f * Math::Atan(Math::Tan(fovY * 0.5f) * aspect) : fovY;
        const float dist   = (radius / Math::Sin(fovFit * 0.5f)) * 1.25f;

        const Vec3 dir = Math::Normalize(Vec3(1.0f, 0.6f, 1.0f));
        const Vec3 eye = center + dir * dist;

        out.view       = Math::LookAt(eye, center, Vec3(0.0f, 1.0f, 0.0f));
        out.projection = Math::Perspective(fovY, aspect, dist * 0.01f, dist + radius * 4.0f);
        out.position   = eye;
        out.nearZ      = dist * 0.01f;
        out.farZ       = dist + radius * 4.0f;

        if (moved)
            LH_CORE_INFO("ScreenshotHarness: no Camera entity; auto-framing scene bounds (radius {:.2f})", radius);
        return true;
    }

    // An explicit --camera wins; otherwise the scene's active camera through the engine resolver (the same one the
    // runtime and the editor's Game panel use), else auto-framing.
    bool ScreenshotHarness::BuildCamera(CameraParams& out)
    {
        Scene* scene = SystemRegistry::GetScene();
        if (!scene) return false;

        const float aspectOverride = static_cast<float>(m_Spec.width) / static_cast<float>(m_Spec.height);
        if (m_Spec.hasCamera)
        {
            // Still waits for geometry, so warmup does not start on an empty frame of a streaming scene.
            const AABB bounds = ComputeSceneBounds(scene->Registry());
            if (!bounds.IsValid()) return false;
            if (!m_LastBounds.IsValid() || Math::Length(bounds.Max - m_LastBounds.Max) > 0.001f
                || Math::Length(bounds.Min - m_LastBounds.Min) > 0.001f)
            {
                m_LastBounds = bounds;
                if (!m_InSequence) m_Rendered = 0;
            }
            const Vec3 eye(m_Spec.camEye[0], m_Spec.camEye[1], m_Spec.camEye[2]);
            const Vec3 tgt(m_Spec.camTarget[0], m_Spec.camTarget[1], m_Spec.camTarget[2]);
            const float farZ = Math::Max(Math::Length(bounds.Extents()) * 4.0f + Math::Length(eye - bounds.Center()), 10.0f);
            out.view       = Math::LookAt(eye, tgt, Vec3(0.0f, 1.0f, 0.0f));
            out.projection = Math::Perspective(Math::Radians(m_Spec.camFovDeg), aspectOverride, m_Spec.camNear, farZ);
            out.position   = eye;
            out.nearZ      = m_Spec.camNear;
            out.farZ       = farZ;
            return true;
        }

        // Capture aspect wins over the component's authored value: the output PNG is what we asked for.
        if (CameraSystem::ResolveView(*scene, out, aspectOverride))
            return true;
        return AutoFrame(out);
    }

    // An empty scene has no bounds to frame, which is a hard error for a screenshot but a legitimate
    // request for a benchmark: the fixed per-frame cost of this pipeline is what an empty-scene run is
    // measuring. Park the camera at the origin looking down -Z so the view is well-formed.
    bool ScreenshotHarness::DefaultCamera(CameraParams& out)
    {
        const float aspect = static_cast<float>(m_Spec.width) / static_cast<float>(m_Spec.height);
        out.position   = Vec3(0.0f, 1.0f, 5.0f);
        out.view       = Math::LookAt(out.position, Vec3(0.0f, 1.0f, 0.0f), Vec3(0.0f, 1.0f, 0.0f));
        out.projection = Math::Perspective(Math::Radians(45.0f), aspect, 0.1f, 1000.0f);
        out.nearZ      = 0.1f;
        out.farZ       = 1000.0f;
        return true;
    }

    bool ScreenshotHarness::ResolveCamera(CameraParams& out)
    {
        if (m_Failed) return false;

        if (!BuildCamera(out)) {
            // Expected while assets are still streaming; only a scene that never resolves is an error.
            if (m_CameraWait.Expired(AssetManager::AnyLoading())) {
                if (m_Spec.WantsBenchmark() && !m_Spec.WantsCapture()) {
                    if (!m_Resolved)
                        LH_CORE_INFO("ScreenshotHarness: empty scene; benchmarking with the default camera");
                    DefaultCamera(out);
                }
                else {
                    LH_CORE_ERROR("ScreenshotHarness: no Camera entity and no drawable geometry after {} frames with nothing loading",
                                  CameraWait::k_MaxFrames);
                    m_Failed = true;
                    return false;
                }
            }
            else return false;
        }

        // Off by default because the stock fog density swallows a scene framed from any distance (the
        // editor hides this because its sliders start elsewhere), but no longer forced: --fog on honors
        // the saved setting, so a capture can reproduce the viewport when that is what is being checked.
        out.enableVolumetricFog = m_Spec.fog && out.enableVolumetricFog;
        if (m_PendingCut) { out.historyReset = true; m_PendingCut = false; }

        if (!m_Resolved) {
            if (auto* rs = SystemRegistry::GetSystem<RenderingSystem>()) {
                // Editor furniture would otherwise land in the output.
                rs->SetGridVisible(m_Spec.grid);
                // RenderingSystem is constructed with a hardcoded 1280x720 default and only ever resized
                // by the editor's viewport, so a headless run must ask for the capture size itself.
                rs->Resize(m_Spec.width, m_Spec.height);
            }
            m_Resolved = true;
        }
        return true;
    }

    // Only once nothing is loading: an import still running has not written its materials yet, and a model that cannot
    // load is only known once it was tried. The check may request materials an import has just made, so the frame it
    // runs in still counts as not ready.
    bool ScreenshotHarness::LinksChecked()
    {
        if (m_LinksChecked) return true;
        if (AssetManager::AnyLoading()) return false;
        m_LinksChecked = true;
        if (Scene* scene = SystemRegistry::GetScene())
            m_SawDeadLinks = AssetLinks::LoadAndCheck(*scene, std::filesystem::path(m_Spec.scenePath).filename().string()).Any();
        return false;
    }

    bool ScreenshotHarness::CaptureIfReady()
    {
        if (m_Failed) return true;
        // Only frames that actually rendered the resolved camera count toward warmup.
        if (!m_Resolved) return false;

        // Textures stream in long after the meshes they belong to, and a mesh with no albedo yet reads as
        // blown-out white. Hold the warmup at zero until nothing is in flight, so --frames stays a pure
        // TAA/ReSTIR convergence budget rather than doubling as an asset-loading guess.
        // "Loaded" still leaves the bindless slot to a later upload fence, and the material SSBO picks the index
        // up a frame after that: hold a few frames past the last pending bind so no counted frame (and no path
        // traced sample) sees a fallback texture.
        const bool streaming = AssetManager::AnyLoading() || EmissiveLightGatherer::PendingTextureAverages() > 0
            || UploadContext::Get().HasPendingBinds();
        if (streaming && !(m_InSequence && m_StreamOk)) {
            if (m_InSequence)
            {
                // A history gate compares frames N renders after an event; streaming would shift them.
                LH_CORE_ERROR("ScreenshotHarness: assets streamed during the sequence (frame {})", m_SeqFrame);
                m_Failed = true;
                return true;
            }
            m_Rendered = 0;
            m_SettleFrames = 0;
            return false;
        }
        if (!LinksChecked()) return false;
        if (++m_SettleFrames <= 3) return false;

        // Warmup lets TAA, ReSTIR and the volumetric resolve accumulate; a frame-0 capture is pure noise.
        // Restart the random sequences and every view history with it, so A/B captures draw identical samples
        // and no history carries the run-dependent number of frames rendered while assets streamed.
        if (m_Rendered == 0)
        {
            Renderer::GetFrameData()->ResetSeedSequence(HarnessRenderSettings::Get().seedSalt);
            ++HarnessRenderSettings::Get().accumEpoch;
            m_PendingCut = true;
        }
        if (++m_Rendered <= m_Spec.warmupFrames) return false;

        // --spp reads the path tracer's own accumulator instead of counting frames, so a run cannot be
        // cut short by samplesPerFrame > 1 and an accumulation reset cannot pass for progress.
        if (m_Spec.spp > 0)
        {
            auto* rsPt = SystemRegistry::GetSystem<RenderingSystem>();
            if (rsPt && rsPt->GetPipeline().GetPathTrace().GetLastSampleCount() < m_Spec.spp)
                return false;
        }

        if (m_Spec.accumulate > 0 && m_AccN < m_Spec.accumulate)
        {
            if (!StepAccumulate()) { m_Failed = true; return true; }
            if (m_AccN < m_Spec.accumulate) return false;
        }

        if (m_Spec.WantsSequence() && !m_SeqDone)
        {
            if (!StepSequence()) { m_Failed = true; return true; }
            if (!m_SeqDone) return false;
        }

        bool ok = true;
        // HDR first: it fills the linear buffer the scoring reads, and it must run whenever a reference
        // was given even if no --hdr file was requested.
        if (!m_Spec.hdrPath.empty() || m_Spec.WantsMetrics()) ok = WriteHdr() && ok;
        if (!m_Spec.shotPath.empty() || !m_Spec.ldrMetricsPath.empty()) ok = ReadLdr() && ok;
        if (!m_Spec.shotPath.empty())                         ok = WritePng() && ok;
        if (!m_Spec.ldrMetricsPath.empty())                   ok = WriteLdrMetrics() && ok;
        if (m_Spec.WantsMetrics())                            ok = RunMetrics() && ok;
        if (!m_Spec.dumps.empty())                            ok = WriteDumps() && ok;

        m_Failed = !ok;
        return true;
    }

    // Half-to-float for the RGBA16F scene colour. Handles subnormals and inf/nan rather than taking the
    // usual fast path, because an inf reaching the metrics would silently poison every number.
    static f32 HalfToFloat(u16 h)
    {
        const u32 sign = u32(h & 0x8000u) << 16;
        const u32 exp  = (h >> 10) & 0x1Fu;
        const u32 mant = h & 0x3FFu;
        u32 out;
        if (exp == 0u)
        {
            if (mant == 0u) out = sign;                     // signed zero
            else
            {   // subnormal: renormalise into a float exponent
                u32 e = 0u, m = mant;
                while ((m & 0x400u) == 0u) { m <<= 1; ++e; }
                m &= 0x3FFu;
                out = sign | ((127u - 15u - e) << 23) | (m << 13);
            }
        }
        else if (exp == 31u) out = sign | 0x7F800000u | (mant << 13);   // inf / nan
        else                 out = sign | ((exp + 127u - 15u) << 23) | (mant << 13);
        f32 f; std::memcpy(&f, &out, sizeof(f));
        return f;
    }

    bool ScreenshotHarness::Readback(const std::shared_ptr<Texture>& tex, u32 bytesPerPixel,
                                     VkImageLayout srcLayout, std::vector<u8>& out, u32& outW, u32& outH, bool depth)
    {
        LH_PROFILE_FUNCTION();
        if (!tex) return false;

        auto vkTex = std::static_pointer_cast<VKTexture>(tex);
        const u32 w = tex->GetWidth();
        const u32 h = tex->GetHeight();
        outW = w; outH = h;
        const VkDeviceSize bytes = VkDeviceSize(w) * h * bytesPerPixel;

        // One-shot staging for a teardown capture, so this stays off the tagged heap by design; same
        // shape as PickingSystem's readback. see arch/memory.md for why per-frame data does not do this.
        VkBuffer stagingBuf = VK_NULL_HANDLE;
        VkBufferCreateInfo bufInfo{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bufInfo.size  = bytes;
        bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocation stagingAlloc = VulkanAllocator::AllocateBuffer(bufInfo, VMA_MEMORY_USAGE_GPU_TO_CPU, stagingBuf);
        if (!stagingAlloc) {
            LH_CORE_ERROR("ScreenshotHarness: staging allocation failed ({} bytes)", bytes);
            return false;
        }

        VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd)
        {
            // The LDR target ends SHADER_READ_ONLY_OPTIMAL so the editor can sample it, and sceneColor
            // likewise because PostProcess is its last reader; the path tracer's accumulator is a storage
            // image and ends GENERAL. Compute stage on the source covers the storage case.
            const bool storage    = (srcLayout == VK_IMAGE_LAYOUT_GENERAL);
            const bool attachment = (srcLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);   // EntityID
            VkImageMemoryBarrier2 barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            barrier.srcStageMask  = storage    ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                                  : attachment ? VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT
                                               : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            barrier.srcAccessMask = storage    ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                                  : attachment ? VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                                               : VK_ACCESS_2_SHADER_READ_BIT;
            barrier.dstStageMask  = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
            barrier.oldLayout = srcLayout;
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = vkTex->GetImage();
            const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            barrier.subresourceRange = { aspect, 0, 1, 0, 1 };
            if (depth)
            {
                // Its last user is an attachment write, a sampled read or a compute read, depending on the passes enabled.
                barrier.srcStageMask  = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            }

            VkDependencyInfo dep{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            dep.imageMemoryBarrierCount = 1;
            dep.pImageMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(cmd, &dep);

            VkBufferImageCopy region{};
            region.bufferOffset = 0;
            region.imageSubresource = { aspect, 0, 0, 1 };
            region.imageExtent = { w, h, 1 };
            vkCmdCopyImageToBuffer(cmd, vkTex->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   stagingBuf, 1, &region);

            // Hand the layout back exactly as found. The render graph's barrier solver does not know this
            // copy happened, so a leaked layout would desync every subsequent frame's barriers.
            std::swap(barrier.oldLayout, barrier.newLayout);
            barrier.srcStageMask  = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
            barrier.dstStageMask  = storage ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                                            : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            barrier.dstAccessMask = storage ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                                            : VK_ACCESS_2_SHADER_READ_BIT;
            if (depth)
            {
                barrier.dstStageMask  = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            }
            vkCmdPipelineBarrier2(cmd, &dep);
        });

        bool ok = false;
        if (void* mapped = VulkanAllocator::Map(stagingAlloc))
        {
            out.resize(static_cast<size_t>(bytes));
            std::memcpy(out.data(), mapped, static_cast<size_t>(bytes));
            VulkanAllocator::Unmap(stagingAlloc);
            ok = true;
        }
        VulkanAllocator::FreeBuffer(stagingBuf, stagingAlloc);
        return ok;
    }

    bool ScreenshotHarness::ReadLdr() { return ReadLdrTarget(m_Ldr, m_LdrW, m_LdrH); }

    bool ScreenshotHarness::ReadLdrTarget(std::vector<u8>& out, u32& w, u32& h)
    {
        LH_PROFILE_FUNCTION();
        auto* rs = SystemRegistry::GetSystem<RenderingSystem>();
        if (!rs) return false;

        const auto& ldr = rs->GetSceneTargets().GetLDROutput();
        if (!ldr) { LH_CORE_ERROR("ScreenshotHarness: no LDR target to capture"); return false; }
        return Readback(ldr, 4, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, out, w, h);
    }

    // Column statistics of the 8-bit output under an injected ramp. Column means average the per-pixel
    // dither away, so "neutral within one code value" tests the colour science, not the noise.
    bool ScreenshotHarness::WriteLdrMetrics()
    {
        LH_PROFILE_FUNCTION();
        const u32 w = m_LdrW, h = m_LdrH;
        if (m_Ldr.empty() || w == 0 || h == 0) return false;
        const i32 mode = HarnessRenderSettings::Get().inject;

        // Rows are split into bands: one for the neutral ramp and the uniform field, six for the hue ramp.
        const u32 bands = (mode == 3) ? 6u : 1u;
        nlohmann::json j;
        j["inject"] = mode;
        j["width"]  = w;
        j["height"] = h;

        f64 sum[3] = {}, sumSq = 0.0;
        for (size_t i = 0; i < size_t(w) * h; ++i)
            for (int c = 0; c < 3; ++c) { const f64 v = m_Ldr[i * 4 + c]; sum[c] += v; sumSq += v * v; }
        const f64 npx = f64(w) * h;
        j["meanCode"] = { sum[0] / npx, sum[1] / npx, sum[2] / npx };
        const f64 meanAll = (sum[0] + sum[1] + sum[2]) / (3.0 * npx);
        j["stdCode"]  = std::sqrt(std::max(0.0, sumSq / (3.0 * npx) - meanAll * meanAll));

        nlohmann::json bandsJ = nlohmann::json::array();
        for (u32 b = 0; b < bands; ++b)
        {
            // Inner rows only: a band edge sits between two hues and would average them.
            const u32 y0 = (h * b) / bands + h / (bands * 8u + 2u);
            const u32 y1 = (h * (b + 1)) / bands - h / (bands * 8u + 2u);
            std::vector<std::array<f64, 3>> col(w, { 0.0, 0.0, 0.0 });
            for (u32 x = 0; x < w; ++x)
            {
                for (u32 y = y0; y < y1; ++y)
                    for (int c = 0; c < 3; ++c) col[x][c] += m_Ldr[(size_t(y) * w + x) * 4 + c];
                for (int c = 0; c < 3; ++c) col[x][c] /= f64(std::max(1u, y1 - y0));
            }

            f64 maxNeutralDev = 0.0, maxDrop = 0.0;
            f64 prevLum = -1.0;
            i32 firstClip = -1;
            for (u32 x = 0; x < w; ++x)
            {
                const auto& c = col[x];
                maxNeutralDev = std::max({ maxNeutralDev, std::abs(c[0] - c[1]), std::abs(c[1] - c[2]),
                                           std::abs(c[0] - c[2]) });
                const f64 lum = 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2];
                if (prevLum >= 0.0) maxDrop = std::max(maxDrop, prevLum - lum);
                prevLum = lum;
                if (firstClip < 0 && std::max({ c[0], c[1], c[2] }) >= 254.5) firstClip = i32(x);
            }
            const auto& mid  = col[w / 2];    // uv.x = 0.5: scene 0.18
            const auto& last = col[w - 1];
            bandsJ.push_back({
                { "maxNeutralDevCode", maxNeutralDev },          // neutral ramp: R=G=B within this
                { "maxMonotonicDropCode", maxDrop },             // > 0 means a brighter input got darker
                { "grey18Code", { mid[0], mid[1], mid[2] } },
                { "endCode", { last[0], last[1], last[2] } },    // hue ramp: path to white ends near 255,255,255
                { "firstClipColumnUV", firstClip < 0 ? -1.0 : (f64(firstClip) + 0.5) / f64(w) } });
        }
        j["bands"] = bandsJ;

        const auto parent = m_Spec.ldrMetricsPath.parent_path();
        if (!parent.empty()) { std::error_code ec; std::filesystem::create_directories(parent, ec); }
        std::ofstream f(m_Spec.ldrMetricsPath, std::ios::trunc);
        if (!f.is_open()) { LH_CORE_ERROR("ScreenshotHarness: cannot write '{}'", m_Spec.ldrMetricsPath.string()); return false; }
        f << j.dump(2);
        LH_CORE_INFO("ScreenshotHarness: wrote LDR metrics to '{}'", m_Spec.ldrMetricsPath.string());
        return true;
    }

    bool ScreenshotHarness::WritePng()
    {
        LH_PROFILE_FUNCTION();
        const std::vector<u8>& bytes = m_Ldr;
        const u32 w = m_LdrW, h = m_LdrH;
        if (bytes.empty()) return false;

        const auto parent = m_Spec.shotPath.parent_path();
        if (!parent.empty()) { std::error_code ec; std::filesystem::create_directories(parent, ec); }

        const bool ok = Image::SavePng(m_Spec.shotPath, bytes.data(), w, h, 4);
        if (ok) LH_CORE_INFO("ScreenshotHarness: wrote {}x{} capture to '{}'", w, h, m_Spec.shotPath.string());
        else    LH_CORE_ERROR("ScreenshotHarness: failed to write '{}'", m_Spec.shotPath.string());
        return ok;
    }

    bool ScreenshotHarness::WriteHdr()
    {
        LH_PROFILE_FUNCTION();
        if (!ReadHdr()) return false;
        // After a sequence the capture is the static window's time average, so estimators can be scored for bias.
        if (m_SeqStaticN > 0 && m_SeqSumRgb.size() == m_HdrLinear.size() / 4 * 3)
            for (size_t i = 0; i < m_SeqSumRgb.size() / 3; ++i)
                for (u32 c = 0; c < 3; ++c)
                    m_HdrLinear[i * 4 + c] = static_cast<f32>(m_SeqSumRgb[i * 3 + c] / f64(m_SeqStaticN));
        if (m_Spec.hdrPath.empty()) return true;   // scoring only; no file was asked for

        const auto parent = m_Spec.hdrPath.parent_path();
        if (!parent.empty()) { std::error_code ec; std::filesystem::create_directories(parent, ec); }

        // .pfm keeps full float precision; RGBE (.hdr) quantises to an 8-bit mantissa (up to 0.4% error),
        // too coarse for a 1% closed-form gate.
        const bool ok = WriteHdrFile(m_Spec.hdrPath, m_HdrLinear.data(), m_HdrW, m_HdrH);
        if (ok) LH_CORE_INFO("ScreenshotHarness: wrote {}x{} linear HDR to '{}'", m_HdrW, m_HdrH, m_Spec.hdrPath.string());
        else    LH_CORE_ERROR("ScreenshotHarness: failed to write '{}'", m_Spec.hdrPath.string());
        return ok;
    }

    bool ScreenshotHarness::WriteHdrFile(const std::filesystem::path& path, const f32* rgba, u32 w, u32 h)
    {
        if (path.extension() != ".pfm")
            return Image::SaveHDR(path, rgba, w, h, 4);
        std::ofstream f(path, std::ios::binary);
        f << "PF\n" << w << " " << h << "\n-1.0\n";
        std::vector<f32> row(static_cast<size_t>(w) * 3);
        for (u32 y = h; y-- > 0;)   // PFM rows run bottom to top
        {
            for (u32 x = 0; x < w; ++x)
                for (u32 c = 0; c < 3; ++c)
                    row[x * 3 + c] = rgba[(static_cast<size_t>(y) * w + x) * 4 + c];
            f.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size() * sizeof(f32)));
        }
        return f.good();
    }

    bool ScreenshotHarness::ReadHdr()
    {
        LH_PROFILE_FUNCTION();
        if (!ReadHdrTarget(m_HdrLinear, m_HdrW, m_HdrH, m_HdrPreExposure, m_Spec.seqPostTaa)) return false;
        if (m_Spec.accumulate > 0 && m_AccN >= m_Spec.accumulate && m_AccSum.size() == m_HdrLinear.size())
            for (size_t i = 0; i < m_HdrLinear.size(); ++i) m_HdrLinear[i] = f32(m_AccSum[i] / f64(m_AccN));

        // Clamped-energy share per firefly control (common/clamp_stats.slang): the bias each clamp added.
        auto* rs = SystemRegistry::GetSystem<RenderingSystem>();
        const ViewResources* vr = rs->GetPipeline().GetCurrentViewResources();
        const auto& cs = rs->GetPipeline().GetLastClampReadout();
        auto frac = [&](u32 p) { return cs.seen[p] > 0.0 ? 100.0 * cs.removed[p] / cs.seen[p] : 0.0; };
        LH_CORE_INFO("ScreenshotHarness: clamped energy DI-spec {:.4f}% GI {:.4f}% reflections {:.4f}% PT {:.4f}% "
                     "cache {:.4f}% (EV100 {:.2f}, pre-exposure {:.4g})", frac(0), frac(1), frac(2), frac(3), frac(4),
                     vr ? vr->exposure.ev100 : 0.0f, m_HdrPreExposure);

        // Captures are absolute (nits) unless --hdr-exposed asks for what the display transform receives (the
        // scale-invariance gate compares those).
        if (!m_Spec.hdrExposed)
            for (size_t i = 0; i < m_HdrLinear.size(); ++i)
                if ((i & 3u) != 3u) m_HdrLinear[i] /= m_HdrPreExposure;
        return true;
    }

    bool ScreenshotHarness::ReadHdrTarget(std::vector<f32>& linear, u32& outW, u32& outH, f32& preExposure, bool postTaa)
    {
        LH_PROFILE_FUNCTION();
        auto* rs = SystemRegistry::GetSystem<RenderingSystem>();
        if (!rs) return false;

        // PathTrace mode SKIPS the realtime pipeline, so sceneColor is never written and reading it
        // yields an all-black reference (caught by the lumRatio sanity line: refMeanLum == 0). Take the
        // path tracer's own accumulator instead, which is better anyway: RGBA32F holding the running
        // MEAN, so it needs no sample-count normalisation and no fp16 rounding. see RenderPipeline.h
        std::vector<u8> raw; u32 w = 0, h = 0;
        const bool pathTraced = (rs->GetRenderMode() == RenderMode::PathTrace);

        if (pathTraced)
        {
            const ViewResources* vr = rs->GetPipeline().GetCurrentViewResources();
            if (!vr || !vr->ptAccum) {
                LH_CORE_ERROR("ScreenshotHarness: PathTrace mode but no accumulator to capture");
                return false;
            }
            if (!Readback(vr->ptAccum, 16, VK_IMAGE_LAYOUT_GENERAL, raw, w, h)) return false;
            linear.resize(static_cast<size_t>(w) * h * 4);
            std::memcpy(linear.data(), raw.data(), raw.size());   // already RGBA32F
        }
        else
        {
            // Pre-tonemap linear radiance: the only version of the image where a firefly is still a
            // number rather than clipped white. see tools/ImageMetrics.h
            const ViewResources* pv = rs->GetPipeline().GetCurrentViewResources();
            const auto& hdr = (postTaa && pv && pv->postInput) ? pv->postInput : rs->GetSceneTargets().GetSceneColor();
            if (!hdr) { LH_CORE_ERROR("ScreenshotHarness: no HDR target to capture"); return false; }
            if (!Readback(hdr, 8, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, raw, w, h)) return false;

            const size_t comps = static_cast<size_t>(w) * h * 4;
            linear.resize(comps);
            const u16* src = reinterpret_cast<const u16*>(raw.data());
            for (size_t i = 0; i < comps; ++i) linear[i] = HalfToFloat(src[i]);
        }
        outW = w; outH = h;

        // Both buffers hold pre-exposed radiance; callers divide by preExposure for absolute nits.
        const ViewResources* vr = rs->GetPipeline().GetCurrentViewResources();
        preExposure = (vr && vr->exposure.preExposure > 0.0f) ? vr->exposure.preExposure : 1.0f;
        return true;
    }

    bool ScreenshotHarness::StepAccumulate()
    {
        LH_PROFILE_FUNCTION();
        std::vector<f32> frame; u32 w = 0, h = 0; f32 pre = 1.0f;
        if (!ReadHdrTarget(frame, w, h, pre, false)) return false;
        if (m_AccSum.empty()) m_AccSum.assign(frame.size(), 0.0);
        if (m_AccSum.size() != frame.size()) { LH_CORE_ERROR("ScreenshotHarness: --accumulate size changed"); return false; }
        for (size_t i = 0; i < frame.size(); ++i) m_AccSum[i] += frame[i];
        if (++m_AccN == m_Spec.accumulate) LH_CORE_INFO("ScreenshotHarness: accumulated {} jittered frames", m_AccN);
        return true;
    }

    void ScreenshotHarness::ApplySequenceEvent(const std::string& kind)
    {
        auto* rs = SystemRegistry::GetSystem<RenderingSystem>();
        HarnessRenderSettings& hs = HarnessRenderSettings::Get();
        if (kind == "lights-off" || kind == "lights-on")
        {
            const bool on = (kind == "lights-on");
            hs.sun = hs.local = hs.emissive = hs.sky = on ? 1.0f : 0.0f;
        }
        // Exposure step: the scene is unchanged, only the camera opens 3 stops. Histories must be rescaled,
        // not re-converged, so the frame after the step already matches a steady run at the new EV.
        else if (kind == "ev-up")   hs.evOffset += 3.0f;
        else if (kind == "ev-down") hs.evOffset -= 3.0f;
        else if (kind == "sun-off") hs.sun = 0.0f;
        else if (kind == "sun-on")  hs.sun = 1.0f;
        // disable:<tag> / enable:<tag> toggle tagged entities (light-slot stability scoring).
        else if (kind.rfind("disable:", 0) == 0 || kind.rfind("enable:", 0) == 0)
        {
            const bool enable = kind[0] == 'e';
            const std::string tag = kind.substr(kind.find(':') + 1);
            u32 hits = 0;
            if (Scene* scene = SystemRegistry::GetScene())
                for (auto [e, t] : scene->Registry().view<Component::Tag>().each())
                    if (t.Value == tag) { Entity(e, scene).SetActive(enable); ++hits; }
            if (hits == 0) LH_CORE_ERROR("ScreenshotHarness: sequence event '{}' matched no entity", kind);
        }
        // teleport:<tag>,x,y,z moves the tagged entities and marks them teleported (Scene::MarkTeleported); warp:<...>
        // makes the same jump unmarked, the teleport gate's negative control.
        else if (kind.rfind("teleport:", 0) == 0 || kind.rfind("warp:", 0) == 0)
        {
            const std::string args = kind.substr(kind.find(':') + 1);
            const size_t comma = args.find(',');
            Vec3 p(0.0f);
            u32 hits = 0;
            if (comma != std::string::npos && std::sscanf(args.c_str() + comma + 1, "%f,%f,%f", &p.x, &p.y, &p.z) == 3)
                if (Scene* scene = SystemRegistry::GetScene())
                {
                    const std::string tag = args.substr(0, comma);
                    for (auto [e, t] : scene->Registry().view<Component::Tag>().each())
                        if (auto* tr = scene->Registry().try_get<Component::Transform>(e); tr && t.Value == tag)
                        {
                            tr->Position = p;
                            tr->IsDirty  = true;
                            if (kind[0] == 't') scene->MarkTeleported(e);
                            ++hits;
                        }
                }
            if (hits == 0) LH_CORE_ERROR("ScreenshotHarness: '{}' expects <tag>,x,y,z naming an entity with a Transform", kind);
        }
        // camera:<tag> makes the tagged camera the one the view resolves (every other camera inactive).
        else if (kind.rfind("camera:", 0) == 0)
        {
            const std::string tag = kind.substr(7);
            u32 hits = 0;
            if (Scene* scene = SystemRegistry::GetScene())
            {
                auto& reg = scene->Registry();
                for (auto e : reg.view<Component::Camera>())
                {
                    const auto* t = reg.try_get<Component::Tag>(e);
                    const bool match = t && t->Value == tag;
                    Entity(e, scene).SetActive(match);
                    hits += match ? 1u : 0u;
                }
            }
            if (hits == 0) LH_CORE_ERROR("ScreenshotHarness: '{}' matched no camera", kind);
        }
        // History events. A camera jump replaces --camera; with a cut it also flags the next frame's camera.
        else if (kind.rfind("cut:", 0) == 0 || kind.rfind("move:", 0) == 0)
        {
            f32 v[7] = { 0, 0, 0, 0, 0, 0, m_Spec.camFovDeg };
            if (std::sscanf(kind.c_str() + kind.find(':') + 1, "%f,%f,%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) < 6)
                LH_CORE_ERROR("ScreenshotHarness: '{}' expects ex,ey,ez,tx,ty,tz[,fovDeg]", kind);
            else
            {
                for (u32 c = 0; c < 3; ++c) { m_Spec.camEye[c] = v[c]; m_Spec.camTarget[c] = v[3 + c]; }
                m_Spec.camFovDeg = v[6];
                m_Spec.hasCamera = true;
                m_PendingCut = (kind[0] == 'c');
            }
        }
        else if (kind == "reset") m_PendingCut = true;
        // Scene-carried reset (Scene::RequestHistoryReset): lands on the same render as a scene edit made with it.
        else if (kind == "reset-scene") { if (Scene* s = SystemRegistry::GetScene()) s->RequestHistoryReset(); }
        else if (kind.rfind("resize:", 0) == 0)
        {
            u32 w = 0, h = 0;
            if (std::sscanf(kind.c_str() + 7, "%ux%u", &w, &h) == 2 && w > 0 && h > 0 && rs)
            {
                m_Spec.width = w; m_Spec.height = h;
                rs->Resize(w, h);
                // The per-pixel static-window stats keep their own size (m_SeqStatW/H); no event precedes that window.
            }
            else LH_CORE_ERROR("ScreenshotHarness: '{}' expects resize:<W>x<H>", kind);
        }
        else if (kind.rfind("scene:", 0) == 0) LoadSceneForSequence(kind.substr(6));
        // Resource-lifetime stress: evict every unreferenced asset now (GPU objects die with frames in flight) and
        // let later events reload them. Frames after stream-ok are not comparable; score validation and exit code.
        else if (kind == "trim")      LH_CORE_INFO("ScreenshotHarness: trim evicted {} asset(s)", AssetManager::Trim(true));
        else if (kind == "stream-ok") m_StreamOk = true;
        else if (kind.rfind("set:", 0) == 0)
        {
            // <entity>:<Component>.<field>=<value> edits the scene (as --set does); anything else is a render setting.
            const std::string assignment = kind.substr(4);
            std::string error;
            Scene* scene = SystemRegistry::GetScene();
            const bool ok = HarnessSpec::IsSceneOverride(assignment)
                ? (scene && Reflect::ApplyAssignment(*scene, assignment, error))
                : (rs && RenderSettingsIO::ApplyOverride(*rs, assignment));
            if (!ok) LH_CORE_ERROR("ScreenshotHarness: sequence event '{}' failed {}", kind, error);
        }
        else LH_CORE_ERROR("ScreenshotHarness: unknown sequence event '{}'", kind);
        LH_CORE_INFO("ScreenshotHarness: sequence frame {}: {}", m_SeqFrame, kind);
    }

    bool ScreenshotHarness::StepSequence()
    {
        LH_PROFILE_FUNCTION();
        m_InSequence = true;
        if (!ReadHdr()) return false;
        const u32 w = m_HdrW, h = m_HdrH;
        if (!m_Spec.seqDumpDir.empty() && m_SeqFrame >= m_Spec.seqDumpFrom)
        {
            std::error_code ec; std::filesystem::create_directories(m_Spec.seqDumpDir, ec);
            char name[32]; std::snprintf(name, sizeof(name), "frame_%03u.pfm", m_SeqFrame);
            WriteHdrFile(m_Spec.seqDumpDir / name, m_HdrLinear.data(), w, h);
        }
        if (!m_Spec.seqDumpIdsDir.empty())
        {
            // EntityID ends the frame in COLOR_ATTACHMENT_OPTIMAL (its last writer is a colour attachment).
            auto* rsI = SystemRegistry::GetSystem<RenderingSystem>();
            std::vector<u8> raw; u32 iw = 0, ih = 0;
            auto write = [&](const char* stem)
            {
                std::error_code ec; std::filesystem::create_directories(m_Spec.seqDumpIdsDir, ec);
                char name[32]; std::snprintf(name, sizeof(name), "%s_%03u.bin", stem, m_SeqFrame);
                std::ofstream f(m_Spec.seqDumpIdsDir / name, std::ios::binary);
                f.write(reinterpret_cast<const char*>(&iw), 4);
                f.write(reinterpret_cast<const char*>(&ih), 4);
                f.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
            };
            if (rsI && Readback(rsI->GetSceneTargets().GetEntityIDBuffer(), 4, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, raw, iw, ih))
                write("ids");
            else LH_CORE_ERROR("ScreenshotHarness: EntityID readback failed at sequence frame {}", m_SeqFrame);

            // Depth tells an exact-depth tie (same depth, other owner) from missing geometry. The path tracer has none.
            const VkImageLayout depthLayout = rsI ? rsI->GetPipeline().GetSceneDepthLayout() : VK_IMAGE_LAYOUT_UNDEFINED;
            if (depthLayout != VK_IMAGE_LAYOUT_UNDEFINED)
            {
                if (Readback(rsI->GetSceneTargets().GetSceneDepth(), 4, depthLayout, raw, iw, ih, true)) write("depth");
                else LH_CORE_ERROR("ScreenshotHarness: depth readback failed at sequence frame {}", m_SeqFrame);
            }
        }
        {
            auto* rsH = SystemRegistry::GetSystem<RenderingSystem>();
            const ViewResources* vrH = rsH ? rsH->GetPipeline().GetCurrentViewResources() : nullptr;
            const auto eye = vrH && vrH->autoExposure ? AutoExposureSubsystem::Newest(*vrH) : AutoExposure::Readback{};
            const f32  ev  = vrH ? vrH->exposure.ev100 : 0.0f;
            m_SeqExposure.push_back({ eye.renderIndex ? eye.adaptedEV : ev, eye.renderIndex ? eye.targetEV : ev, ev });
            m_SeqResets.push_back(vrH ? vrH->history.Reasons() : 0u);   // one entry per frame, index == frame
            m_SeqPtSamples.push_back(rsH ? rsH->GetPipeline().GetPathTrace().GetLastSampleCount() : 0u);
        }
        m_SeqProbeRun.push_back(ReadSceneProbeRun());
        const size_t n = size_t(w) * h;
        const ImageMetrics::Roi roi{ m_Spec.roiCx, m_Spec.roiCy, m_Spec.roiR };

        const u32 firstEvent = m_Spec.seqEvents.empty() ? m_Spec.seqFrames : m_Spec.seqEvents.front().first;
        const bool inStatic = m_SeqFrame <= firstEvent;
        if (m_SeqMean.empty())
        {
            m_SeqMean.assign(n, 0.0); m_SeqM2.assign(n, 0.0); m_SeqSumRgb.assign(n * 3, 0.0);
            m_SeqStatW = w; m_SeqStatH = h;
        }
        if (inStatic) ++m_SeqStaticN;

        if (inStatic)
            for (size_t i = 0; i < n; ++i)
                for (u32 c = 0; c < 3; ++c) m_SeqSumRgb[i * 3 + c] += m_HdrLinear[i * 4 + c];

        f64 sum = 0.0; u32 cnt = 0;
        for (size_t i = 0; i < n; ++i)
        {
            if (!roi.Contains(u32(i % w), u32(i / w), w, h)) continue;
            const f32* p = &m_HdrLinear[i * 4];
            const f64 l = 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
            sum += l; ++cnt;
            if (inStatic)
            {
                // Welford: numerically stable running variance without storing every frame.
                const f64 d = l - m_SeqMean[i];
                m_SeqMean[i] += d / f64(m_SeqStaticN);
                m_SeqM2[i]   += d * (l - m_SeqMean[i]);
            }
        }
        m_SeqFrameLum.push_back(cnt ? sum / f64(cnt) : 0.0);
        AuditLightSlots();

        for (const auto& [frame, kind] : m_Spec.seqEvents)
            if (frame == m_SeqFrame) ApplySequenceEvent(kind);

        if (++m_SeqFrame < m_Spec.seqFrames) return true;
        m_SeqDone = true;
        return WriteSequence();
    }

    void ScreenshotHarness::AuditLightSlots()
    {
        auto* lighting = SystemRegistry::GetSystem<LightingSystem>();
        if (!lighting) return;
        const auto& locals = lighting->GetLights().locals;
        // A new scene resets the slot table on purpose (every view resets with it): audit the new scene afresh.
        if (Scene* sc = SystemRegistry::GetScene(); sc && sc->GetContentEpoch() != m_SlotEpoch)
        {
            m_SlotEpoch = sc->GetContentEpoch();
            m_SlotSeen.clear();
        }
        if (m_SlotSeen.size() < locals.size()) m_SlotSeen.resize(locals.size());
        const i64 step = i64(m_SeqFrame);
        for (size_t i = 0; i < m_SlotSeen.size(); ++i)
        {
            SlotSeen& s = m_SlotSeen[i];
            const bool live = i < locals.size()
                           && (locals[i].flags & k_LocalLightTypeMask) != static_cast<u32>(LocalLightType::None);
            if (!live)
            {
                if (s.entity != ~0u && s.lastStep == step - 1) s.freedStep = step;
                continue;
            }
            const u32 e = locals[i].stableId;
            if (s.entity != ~0u && s.entity != e)
            {
                if (s.lastStep == step - 1) ++m_SlotRenames;
                else if (s.freedStep >= 0 && step - s.freedStep < i64(LightGatherer::k_SlotQuarantineFrames)) ++m_SlotEarlyReuse;
            }
            s.entity = e; s.lastStep = step;
        }
    }

    bool ScreenshotHarness::WriteSequence()
    {
        const u32 w = m_SeqStatW, h = m_SeqStatH;   // the static window's size, even if a resize followed it
        const ImageMetrics::Roi roi{ m_Spec.roiCx, m_Spec.roiCy, m_Spec.roiR };

        // Coefficient of variation per pixel over the static window: frame-to-frame noise relative to the
        // pixel's own level, so a dark corner boiling counts as much as a bright wall.
        std::vector<f64> cov;
        if (m_SeqStaticN > 1)
            for (size_t i = 0; i < m_SeqMean.size(); ++i)
            {
                if (!roi.Contains(u32(i % w), u32(i / w), w, h) || m_SeqMean[i] < 1.0e-3) continue;
                cov.push_back(std::sqrt(m_SeqM2[i] / f64(m_SeqStaticN - 1)) / m_SeqMean[i]);
            }
        f64 covMean = 0.0;
        for (f64 c : cov) covMean += c;
        covMean = cov.empty() ? 0.0 : covMean / f64(cov.size());
        std::vector<f64> covSorted = cov;
        std::sort(covSorted.begin(), covSorted.end());
        const f64 covP95 = covSorted.empty() ? 0.0 : covSorted[size_t(0.95 * f64(covSorted.size() - 1))];

        nlohmann::json j;
        j["frames"]      = m_SeqFrameLum;
        j["staticWindow"] = m_SeqStaticN;
        j["temporalCoV"] = { { "mean", covMean }, { "p95", covP95 }, { "pixels", cov.size() } };
        j["lightSlots"]  = { { "renames", m_SlotRenames }, { "earlyReuse", m_SlotEarlyReuse } };
        j["resets"]      = m_SeqResets;     // ViewHistory reason bits of the frame scored at that index
        j["sceneProbe"]  = m_SeqProbeRun;   // -1 without harness.sceneProbe
        // Per frame, EV100: what the display shows (project compensation excluded), what the meter asks for and what the
        // pre-exposure stands for. Equal in Manual.
        nlohmann::json exposure = { { "adaptedEV100", nlohmann::json::array() }, { "targetEV100", nlohmann::json::array() },
                                    { "preExposureEV100", nlohmann::json::array() } };
        for (const auto& e : m_SeqExposure)
        {
            exposure["adaptedEV100"].push_back(e[0]);
            exposure["targetEV100"].push_back(e[1]);
            exposure["preExposureEV100"].push_back(e[2]);
        }
        j["exposure"]    = std::move(exposure);
        j["ptSamples"]   = m_SeqPtSamples;  // path tracer accumulation per frame (0 in the realtime path)

        nlohmann::json events = nlohmann::json::array();
        for (size_t e = 0; e < m_Spec.seqEvents.size(); ++e)
        {
            const u32 f0 = m_Spec.seqEvents[e].first;
            const u32 f1 = (e + 1 < m_Spec.seqEvents.size()) ? m_Spec.seqEvents[e + 1].first
                                                             : u32(m_SeqFrameLum.size()) - 1;
            if (f0 >= m_SeqFrameLum.size()) continue;
            const f64 before = m_SeqFrameLum[f0];
            // Settled value: mean of the last quarter of the event's window.
            const u32 tail0 = f1 - (f1 - f0) / 4;
            f64 after = 0.0; u32 an = 0;
            for (u32 f = tail0; f <= f1; ++f) { after += m_SeqFrameLum[f]; ++an; }
            after = an ? after / an : before;

            // Frames until the response covers 90% of the step, and (for a decay) until it is within 1%
            // of the start level: the two numbers a lag or a stuck history shows up in.
            i32 to90 = -1, to1pct = -1;
            for (u32 f = f0 + 1; f <= f1; ++f)
            {
                const f64 frac = (before != after) ? (m_SeqFrameLum[f] - before) / (after - before) : 1.0;
                if (to90 < 0 && frac >= 0.9) to90 = i32(f - f0);
                if (to1pct < 0 && after < before && m_SeqFrameLum[f] <= before * 0.01) to1pct = i32(f - f0);
            }
            events.push_back({ { "frame", f0 }, { "kind", m_Spec.seqEvents[e].second },
                               { "before", before }, { "settled", after },
                               { "framesTo90pct", to90 }, { "framesTo1pctOfStart", to1pct } });
        }
        j["events"] = events;

        const auto parent = m_Spec.sequencePath.parent_path();
        if (!parent.empty()) { std::error_code ec; std::filesystem::create_directories(parent, ec); }
        std::ofstream f(m_Spec.sequencePath, std::ios::trunc);
        if (!f.is_open()) { LH_CORE_ERROR("ScreenshotHarness: cannot write '{}'", m_Spec.sequencePath.string()); return false; }
        f << j.dump(2);
        LH_CORE_INFO("ScreenshotHarness: sequence {} frames, temporal CoV mean {:.4f} p95 {:.4f}",
                     m_SeqFrameLum.size(), covMean, covP95);
        return true;
    }

    // Bytes per texel of a format --dump can read, 0 for the rest.
    static u32 DumpTexelBytes(TextureFormat fmt)
    {
        switch (fmt)
        {
            case TextureFormat::R8:
            case TextureFormat::R16F:
            case TextureFormat::RG16F:
            case TextureFormat::RGBA16F:
            case TextureFormat::RGBA32F:
            case TextureFormat::R32_Float:
            case TextureFormat::RGB10A2_Unorm: return GetTextureFormatInfo(fmt).blockBytes;
            default:                           return 0;
        }
    }

    static void DecodeDumpTexel(TextureFormat fmt, const u8* src, f32 out[4])
    {
        const u32 bytes = DumpTexelBytes(fmt);
        if (fmt == TextureFormat::R8) out[0] = src[0] / 255.0f;
        else if (fmt == TextureFormat::RGB10A2_Unorm)
        {
            u32 v; std::memcpy(&v, src, 4);
            for (u32 c = 0; c < 3; ++c) out[c] = f32((v >> (10 * c)) & 0x3FFu) / 1023.0f;
            out[3] = f32(v >> 30) / 3.0f;
        }
        else if (fmt == TextureFormat::R32_Float || fmt == TextureFormat::RGBA32F) std::memcpy(out, src, bytes);
        else
        {
            u16 halves[4] = {}; std::memcpy(halves, src, bytes);
            for (u32 c = 0; c < bytes / 2; ++c) out[c] = HalfToFloat(halves[c]);
        }
    }

    bool ScreenshotHarness::WriteDumps()
    {
        LH_PROFILE_FUNCTION();
        auto* rs = SystemRegistry::GetSystem<RenderingSystem>();
        if (!rs) return false;
        bool ok = true;
        for (const auto& [name, path] : m_Spec.dumps)
        {
            auto tex = rs->GetNamedTexture(name);
            if (!tex) { LH_CORE_ERROR("ScreenshotHarness: no named texture '{}'", name); ok = false; continue; }
            const TextureFormat fmt = tex->GetFormat();
            const u32 bpp = DumpTexelBytes(fmt);
            if (bpp == 0)
            {
                LH_CORE_ERROR("ScreenshotHarness: --dump '{}': unsupported format {}", name, tex->GetFormatString());
                ok = false; continue;
            }
            VkImageLayout layout = rs->GetPipeline().GetImportedLayout(std::static_pointer_cast<VKTexture>(tex)->GetImage());
            if (layout == VK_IMAGE_LAYOUT_UNDEFINED)
            {
                // Not in the last graph: a bake result rests read-only, the off-parity history image in GENERAL.
                if (name.starts_with("Guide") || name.starts_with("Restir"))
                {
                    LH_CORE_ERROR("ScreenshotHarness: --dump '{}': no pass filled it (guides need harness.denoiseGuides=1)", name);
                    ok = false; continue;
                }
                layout = (fmt == TextureFormat::RG16F) ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
            }
            std::vector<u8> raw; u32 w = 0, h = 0;
            if (!Readback(tex, bpp, layout, raw, w, h)) { ok = false; continue; }

            const size_t comps = size_t(w) * h * 4;
            std::vector<f32> px(comps, 0.0f);
            for (size_t i = 0; i < size_t(w) * h; ++i) DecodeDumpTexel(fmt, raw.data() + i * bpp, &px[i * 4]);

            f64 mean[4] = {}, maxAbs[4] = {};
            for (size_t i = 0; i < comps; ++i)
            {
                mean[i & 3u] += px[i];
                // NaN must not hide behind max(): count it as infinite so a zero-motion gate fails on it.
                const f64 a = std::isfinite(px[i]) ? std::abs(f64(px[i])) : 1.0e30;
                maxAbs[i & 3u] = std::max(maxAbs[i & 3u], a);
            }
            for (f64& m : mean) m /= f64(size_t(w) * h);
            LH_CORE_INFO("ScreenshotHarness: dump '{}' {}x{} mean ({:.4f}, {:.4f}, {:.4f}, {:.4f}) maxAbs ({:.4g}, {:.4g}, {:.4g}, {:.4g})",
                         name, w, h, mean[0], mean[1], mean[2], mean[3], maxAbs[0], maxAbs[1], maxAbs[2], maxAbs[3]);

            if (!path.empty())
            {
                const auto parent = path.parent_path();
                if (!parent.empty()) { std::error_code ec; std::filesystem::create_directories(parent, ec); }
                // .bin keeps sign, alpha and full precision, which RGBE cannot: u32 w, u32 h, w*h*4 f32.
                if (path.extension() == ".bin")
                {
                    std::ofstream f(path, std::ios::binary);
                    f.write(reinterpret_cast<const char*>(&w), 4).write(reinterpret_cast<const char*>(&h), 4);
                    f.write(reinterpret_cast<const char*>(px.data()), std::streamsize(px.size() * sizeof(f32)));
                    ok = f.good() && ok;
                }
                else ok = Image::SaveHDR(path, px.data(), w, h, 4) && ok;
            }
        }
        return ok;
    }

    bool ScreenshotHarness::RunMetrics()
    {
        LH_PROFILE_FUNCTION();
        if (m_HdrLinear.empty()) { LH_CORE_ERROR("ScreenshotHarness: no HDR buffer to score"); return false; }

        const u32 w = m_HdrW, h = m_HdrH;
        const ImageMetrics::Roi roi{ m_Spec.roiCx, m_Spec.roiCy, m_Spec.roiR };

        ImageMetrics::AbsResult abs;
        const bool hasAbs = m_Spec.expectLum > 0.0f;
        if (hasAbs)
        {
            abs = ImageMetrics::Absolute(m_HdrLinear.data(), w, h, m_Spec.expectLum, roi);
            LH_CORE_INFO("ScreenshotHarness: absolute mean {:.5f} vs expected {:.5f} ({:+.2f}%), "
                         "mean |err| {:.2f}%, p99 |err| {:.2f}% over {} px",
                         abs.meanLum, abs.expected, abs.meanRelErr * 100.0, abs.meanAbsRelErr * 100.0,
                         abs.p99AbsRelErr * 100.0, abs.pixels);
            if (m_Spec.comparePath.empty())
                return m_Spec.metricsPath.empty()
                    || ImageMetrics::WriteJson(m_Spec.metricsPath, nullptr, &abs, m_Spec.hdrPath, {});
        }

        Image::LoadResultF ref = Image::LoadHDR(m_Spec.comparePath);
        if (!ref.valid) {
            LH_CORE_ERROR("ScreenshotHarness: cannot load reference '{}'", m_Spec.comparePath.string());
            return false;
        }

        if (ref.width != w || ref.height != h) {
            // Rescaling here would make every number a measure of the resampler, so refuse instead.
            LH_CORE_ERROR("ScreenshotHarness: reference is {}x{} but capture is {}x{}; re-bake the "
                          "reference at the capture size", ref.width, ref.height, w, h);
            return false;
        }

        const ImageMetrics::Result r = ImageMetrics::Compare(m_HdrLinear.data(), ref.pixels.data(), w, h, roi);
        LH_CORE_INFO("ScreenshotHarness: relMSE {:.6f}  p99 {:.4f}  p99.9 {:.4f}  SSIM {:.4f}  lumRatio {:.3f}",
                     r.relMSE, r.p99RelErr, r.p999RelErr, r.ssim,
                     (r.refMeanLum > 0.0) ? r.testMeanLum / r.refMeanLum : 0.0);

        bool ok = true;
        if (!m_Spec.metricsPath.empty())
            ok = ImageMetrics::WriteJson(m_Spec.metricsPath, &r, hasAbs ? &abs : nullptr,
                                         m_Spec.hdrPath, m_Spec.comparePath) && ok;
        if (!m_Spec.errorMapPath.empty())
            ok = ImageMetrics::WriteErrorMap(m_Spec.errorMapPath, m_HdrLinear.data(),
                                             ref.pixels.data(), w, h) && ok;
        return ok;
    }
    // Replaces the scene's content mid-sequence, the way the editor's Open Scene does it. The gate scenes share
    // their assets with the first scene, so nothing streams; if something does, CaptureIfReady fails the run.
    bool ScreenshotHarness::LoadSceneForSequence(const std::string& path)
    {
        Scene* scene = SystemRegistry::GetScene();
        if (!scene || !SceneSerializer::Load(*scene, path))
        {
            LH_CORE_ERROR("ScreenshotHarness: cannot load '{}' mid-sequence", path);
            return false;
        }
        if (AssetLinks::LoadAndCheck(*scene, path).Any()) m_SawDeadLinks = true;
        return true;
    }

    bool ScreenshotHarness::ReadbackBuffer(VkBuffer buffer, u64 offset, u64 size, std::vector<u8>& out)
    {
        VkBuffer staging = VK_NULL_HANDLE;
        VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size  = size;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocation alloc = VulkanAllocator::AllocateBuffer(bi, VMA_MEMORY_USAGE_GPU_TO_CPU, staging);
        if (!alloc) return false;
        VulkanContext::Get().ImmediateSubmit([&](VkCommandBuffer cmd)
        {
            // The writer is an async-compute pass of the frame just submitted; the graphics queue's last submit
            // waited on it, and this barrier orders after everything earlier on this queue.
            VkMemoryBarrier2 mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
            mb.srcStageMask  = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            mb.dstStageMask  = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            mb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
            VkDependencyInfo dep{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            dep.memoryBarrierCount = 1; dep.pMemoryBarriers = &mb;
            vkCmdPipelineBarrier2(cmd, &dep);
            VkBufferCopy region{ offset, 0, size };
            vkCmdCopyBuffer(cmd, buffer, staging, 1, &region);
        });
        out.resize(size);
        void* mapped = nullptr;
        vmaInvalidateAllocation(VulkanContext::Get().GetAllocator(), alloc, 0, VK_WHOLE_SIZE);
        vmaMapMemory(VulkanContext::Get().GetAllocator(), alloc, &mapped);
        std::memcpy(out.data(), mapped, size);
        vmaUnmapMemory(VulkanContext::Get().GetAllocator(), alloc);
        VulkanAllocator::FreeBuffer(staging, alloc);
        return true;
    }

    // Length of the run of consecutive frame stamps ending at the newest one: it grows by one per frame while the
    // buffer persists with one update per frame, and restarts after a clear.
    i32 ScreenshotHarness::ReadSceneProbeRun()
    {
        auto* rs = SystemRegistry::GetSystem<RenderingSystem>();
        if (!rs) return -1;
        const SceneResources& sr = rs->GetPipeline().GetSceneResources();
        const SceneBufferId id = rs->GetPipeline().GetSceneProbeBuffer();
        if (id == k_InvalidSceneBuffer) return -1;
        const auto& b = sr.Get(id);
        std::vector<u8> raw;
        const u32 words = RenderPipeline::k_SceneProbeWords;
        if (!ReadbackBuffer(b.region.buffer, b.region.offset, words * sizeof(u32), raw)) return -1;
        const u32* w = reinterpret_cast<const u32*>(raw.data());
        u32 newest = 0;
        for (u32 i = 0; i < words; ++i) newest = std::max(newest, w[i]);
        if (newest == 0) return 0;
        i32 run = 0;
        for (u32 v = newest; v > 0 && run < i32(words); --v, ++run)
            if (w[(v - 1) % words] != v) break;
        return run;
    }
}
