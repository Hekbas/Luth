#include "luthpch.h"
#include "luth/tools/ScreenshotHarness.h"

#include "luth/scene/Scene.h"
#include "luth/scene/Components.h"
#include "luth/scene/Entity.h"
#include "luth/scene/systems/RenderingSystem.h"
#include "luth/scene/systems/SystemRegistry.h"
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
            m_Rendered   = 0;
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

    // Mirrors GamePanel::BuildCameraFromScene. Two non-obvious constraints:
    //   - the projection stays Y-up; GlobalSubsystem::UpdateUBO applies the Vulkan Y-flip for every view,
    //     so flipping here would cancel it out and render the scene upside down.
    //   - Camera::ViewMatrix / ProjectionMatrix are never refreshed (CameraSystem is registered but never
    //     ticked), so the matrices must be rebuilt from WorldTransform rather than read off the component.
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
                m_Rendered   = 0;
            }
            const Vec3 eye(m_Spec.camEye[0], m_Spec.camEye[1], m_Spec.camEye[2]);
            const Vec3 tgt(m_Spec.camTarget[0], m_Spec.camTarget[1], m_Spec.camTarget[2]);
            const float farZ = Math::Max(Math::Length(bounds.Extents()) * 4.0f + Math::Length(eye - bounds.Center()), 10.0f);
            out.view       = Math::LookAt(eye, tgt, Vec3(0.0f, 1.0f, 0.0f));
            out.projection = Math::Perspective(Math::Radians(m_Spec.camFovDeg), aspectOverride, 0.05f, farZ);
            out.position   = eye;
            out.nearZ      = 0.05f;
            out.farZ       = farZ;
            return true;
        }

        auto view = scene->Registry().view<Camera, WorldTransform>();
        auto it = view.begin();
        if (it == view.end()) return AutoFrame(out);

        auto& cam = view.get<Camera>(*it);
        auto& xf  = view.get<WorldTransform>(*it);

        // Capture aspect wins over the component's authored value: the output PNG is what we asked for.
        const float aspect = static_cast<float>(m_Spec.width) / static_cast<float>(m_Spec.height);

        out.view = Math::Inverse(xf.Matrix);
        if (cam.Projection == Camera::ProjectionType::Perspective) {
            out.projection = Math::Perspective(Math::Radians(cam.VerticalFOV), aspect, cam.NearClip, cam.FarClip);
            out.nearZ = cam.NearClip;
            out.farZ  = cam.FarClip;
        } else {
            const float halfH = cam.OrthographicSize * 0.5f;
            const float halfW = halfH * aspect;
            out.projection = Math::Ortho(-halfW, halfW, -halfH, halfH, cam.OrthographicNear, cam.OrthographicFar);
            out.nearZ = cam.OrthographicNear;
            out.farZ  = cam.OrthographicFar;
        }
        out.position = Vec3(xf.Matrix[3][0], xf.Matrix[3][1], xf.Matrix[3][2]);
        return true;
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
            if (++m_WaitFrames > k_MaxWaitFrames) {
                if (m_Spec.WantsBenchmark() && !m_Spec.WantsCapture()) {
                    if (!m_Resolved)
                        LH_CORE_INFO("ScreenshotHarness: empty scene; benchmarking with the default camera");
                    DefaultCamera(out);
                }
                else {
                    LH_CORE_ERROR("ScreenshotHarness: no Camera entity and no drawable geometry after {} frames",
                                  k_MaxWaitFrames);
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

        if (!m_Resolved) {
            if (auto* rs = SystemRegistry::GetSystem<RenderingSystem>()) {
                // Editor furniture would otherwise land in the output.
                rs->SetGridVisible(false);
                // RenderingSystem is constructed with a hardcoded 1280x720 default and only ever resized
                // by the editor's viewport, so a headless run must ask for the capture size itself.
                rs->Resize(m_Spec.width, m_Spec.height);
            }
            m_Resolved = true;
        }
        return true;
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
        if (AssetManager::AnyLoading() || EmissiveLightGatherer::PendingTextureAverages() > 0
            || UploadContext::Get().HasPendingBinds()) {
            m_Rendered = 0;
            m_SettleFrames = 0;
            return false;
        }
        if (++m_SettleFrames <= 3) return false;

        // Warmup lets TAA, ReSTIR and the volumetric resolve accumulate; a frame-0 capture is pure noise.
        // Restart the random sequences with it, so A/B captures draw identical samples.
        if (m_Rendered == 0)
        {
            Renderer::GetFrameData()->ResetSeedSequence();
            ++HarnessRenderSettings::Get().accumEpoch;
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
                                     VkImageLayout srcLayout, std::vector<u8>& out, u32& outW, u32& outH)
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
            const bool storage = (srcLayout == VK_IMAGE_LAYOUT_GENERAL);
            VkImageMemoryBarrier2 barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            barrier.srcStageMask  = storage ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                                            : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            barrier.srcAccessMask = storage ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                                            : VK_ACCESS_2_SHADER_READ_BIT;
            barrier.dstStageMask  = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
            barrier.oldLayout = srcLayout;
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = vkTex->GetImage();
            barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

            VkDependencyInfo dep{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            dep.imageMemoryBarrierCount = 1;
            dep.pImageMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(cmd, &dep);

            VkBufferImageCopy region{};
            region.bufferOffset = 0;
            region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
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
        if (!ReadHdrTarget(m_HdrLinear, m_HdrW, m_HdrH, m_HdrPreExposure)) return false;

        // Clamped-energy share per firefly control (common/clamp_stats.slang): the bias each clamp added.
        auto* rs = SystemRegistry::GetSystem<RenderingSystem>();
        const ViewResources* vr = rs->GetPipeline().GetCurrentViewResources();
        const auto& cs = rs->GetPipeline().GetLastClampReadout();
        auto frac = [&](u32 p) { return cs.seen[p] > 0.0 ? 100.0 * cs.removed[p] / cs.seen[p] : 0.0; };
        LH_CORE_INFO("ScreenshotHarness: clamped energy DI-spec {:.4f}% GI {:.4f}% reflections {:.4f}% PT {:.4f}% "
                     "(EV100 {:.2f}, pre-exposure {:.4g})", frac(0), frac(1), frac(2), frac(3),
                     vr ? vr->exposure.ev100 : 0.0f, m_HdrPreExposure);

        // Captures are absolute (nits) unless --hdr-exposed asks for what the display transform receives (the
        // scale-invariance gate compares those).
        if (!m_Spec.hdrExposed)
            for (size_t i = 0; i < m_HdrLinear.size(); ++i)
                if ((i & 3u) != 3u) m_HdrLinear[i] /= m_HdrPreExposure;
        return true;
    }

    bool ScreenshotHarness::ReadHdrTarget(std::vector<f32>& linear, u32& outW, u32& outH, f32& preExposure)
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
            const auto& hdr = rs->GetSceneTargets().GetSceneColor();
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
        else LH_CORE_ERROR("ScreenshotHarness: unknown sequence event '{}'", kind);
        LH_CORE_INFO("ScreenshotHarness: sequence frame {}: {}", m_SeqFrame, kind);
    }

    bool ScreenshotHarness::StepSequence()
    {
        LH_PROFILE_FUNCTION();
        if (!ReadHdr()) return false;
        const u32 w = m_HdrW, h = m_HdrH;
        const size_t n = size_t(w) * h;
        const ImageMetrics::Roi roi{ m_Spec.roiCx, m_Spec.roiCy, m_Spec.roiR };

        const u32 firstEvent = m_Spec.seqEvents.empty() ? m_Spec.seqFrames : m_Spec.seqEvents.front().first;
        const bool inStatic = m_SeqFrame <= firstEvent;
        if (m_SeqMean.empty()) { m_SeqMean.assign(n, 0.0); m_SeqM2.assign(n, 0.0); m_SeqSumRgb.assign(n * 3, 0.0); }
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
        const u32 w = m_HdrW, h = m_HdrH;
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
            if (fmt != TextureFormat::RGBA16F && fmt != TextureFormat::RGBA32F)
            {
                LH_CORE_ERROR("ScreenshotHarness: --dump '{}' is not RGBA16F/RGBA32F", name);
                ok = false; continue;
            }
            // Dumpable targets are compute storage images, which end the frame in GENERAL.
            const u32 bpp = (fmt == TextureFormat::RGBA16F) ? 8u : 16u;
            std::vector<u8> raw; u32 w = 0, h = 0;
            if (!Readback(tex, bpp, VK_IMAGE_LAYOUT_GENERAL, raw, w, h)) { ok = false; continue; }

            const size_t comps = size_t(w) * h * 4;
            std::vector<f32> px(comps);
            if (bpp == 8) { const u16* s = reinterpret_cast<const u16*>(raw.data()); for (size_t i = 0; i < comps; ++i) px[i] = HalfToFloat(s[i]); }
            else          std::memcpy(px.data(), raw.data(), raw.size());

            f64 mean[4] = {};
            for (size_t i = 0; i < comps; ++i) mean[i & 3u] += px[i];
            for (f64& m : mean) m /= f64(size_t(w) * h);
            LH_CORE_INFO("ScreenshotHarness: dump '{}' {}x{} mean ({:.4f}, {:.4f}, {:.4f}, {:.4f})",
                         name, w, h, mean[0], mean[1], mean[2], mean[3]);

            if (!path.empty())
            {
                const auto parent = path.parent_path();
                if (!parent.empty()) { std::error_code ec; std::filesystem::create_directories(parent, ec); }
                ok = Image::SaveHDR(path, px.data(), w, h, 4) && ok;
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
}
