#include "luthpch.h"
#include "luth/renderer/settings/HarnessRenderSettings.h"
#include "luth/renderer/lighting/EmissiveLightGatherer.h"
#include "luth/renderer/PhotometricUnits.h"
#include "luth/renderer/lighting/EmissiveLight.h"
#include "luth/renderer/settings/EmissiveLightSettings.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/resources/Model.h"
#include "luth/resources/AssetManager.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/Image.h"
#include "luth/jobs/IOThread.h"
#include "luth/jobs/SpinLock.h"
#include "luth/core/RenderSnapshot.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <unordered_map>
#include <chrono>

namespace Luth
{
    namespace
    {
        inline f32 LumOf(const Vec3& c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }

        // Mean texel of each emissive texture, decoded from its source image once, off the stages. The
        // triangle list emits factor * strength * mean instead of a flat factor, so a mostly black emissive
        // map no longer lights like a white panel. Same value space the shader multiplies in (raw texel /
        // 255, no transfer decode); per-texel radiance across the triangle is a later step.
        struct TextureAverages
        {
            SpinLock                                 lock;
            std::unordered_map<UUID, Vec3, UUIDHash>                                  done;
            std::unordered_map<UUID, std::chrono::steady_clock::time_point, UUIDHash> requested;   // last issue
            std::atomic<u32>                                                          pending{ 0 };
        };
        TextureAverages& Averages() { static TextureAverages a; return a; }

        // True with `out` once the average is known; the first call queues the source read on the IOThread.
        // The IOThread drops a read when its callback slots are all busy, so an unanswered request is
        // re-issued after a timeout; a late duplicate answer just rewrites the same value.
        bool EmissiveTextureAverage(const UUID& tex, Vec3& out)
        {
            constexpr auto k_Retry = std::chrono::seconds(3);
            TextureAverages& a = Averages();
            const auto now = std::chrono::steady_clock::now();
            bool retry = false;
            {
                SpinLockGuard g(a.lock);
                if (auto it = a.done.find(tex); it != a.done.end()) { out = it->second; return true; }
                auto [req, first] = a.requested.try_emplace(tex, now);
                if (!first)
                {
                    if (now - req->second < k_Retry) return false;
                    req->second = now;
                    retry = true;
                }
            }
            const std::filesystem::path path = AssetDatabase::Exists(tex) ? AssetDatabase::GetMetadata(tex).Path
                                                                          : std::filesystem::path{};
            std::error_code ec;
            if (path.empty() || !std::filesystem::exists(path, ec))
            {
                SpinLockGuard g(a.lock);
                a.done[tex] = Vec3(1.0f);   // unknown source: keep the untextured power rather than none
                out = Vec3(1.0f);
                if (retry) a.pending.fetch_sub(1, std::memory_order_release);
                return true;
            }
            if (!retry) a.pending.fetch_add(1, std::memory_order_relaxed);
            IOThread::ReadFile(path.string(), [tex](std::vector<u8> bytes) {
                Vec3 avg(1.0f);
                const Image::LoadResult8 img = Image::LoadFromMemory(bytes.data(), bytes.size());
                if (img.valid && img.width > 0 && img.height > 0)
                {
                    // Emissive maps are Color role: average the decoded radiance, not the sRGB code values.
                    f32 lut[256];
                    for (int v = 0; v < 256; ++v) lut[v] = Image::SrgbToLinear(v / 255.0f);
                    f64 sum[3] = {};
                    const size_t n = size_t(img.width) * img.height;
                    for (size_t i = 0; i < n; ++i)
                        for (int c = 0; c < 3; ++c) sum[c] += lut[img.pixels[i * 4 + c]];
                    avg = Vec3(f32(sum[0] / n), f32(sum[1] / n), f32(sum[2] / n));
                }
                TextureAverages& av = Averages();
                bool first = false;
                {
                    SpinLockGuard g(av.lock);
                    first = av.done.insert_or_assign(tex, avg).second;
                }
                if (first) av.pending.fetch_sub(1, std::memory_order_release);
            });
            return false;
        }

        // The material's emissive map, if it samples one.
        const MapInfo* EmissiveMap(const Material& mat)
        {
            for (const MapInfo& m : mat.GetTextures())
                if (m.type == MapType::Emissive && m.Uuid.IsValid()) return &m;
            return nullptr;
        }

        // Vose alias-table build over per-light `power`. Fills out[i] = { prob, aliasIdx, pmf }, where pmf
        // is light i's true selection probability (power_i / total) and (prob, alias) drive the O(1) draw.
        void BuildAliasTable(const std::vector<f32>& power, std::vector<LightAliasEntry>& out, f32& outTotal)
        {
            outTotal = 0.0f;   // written before every early-out; consumers divide by it
            const u32 n = static_cast<u32>(power.size());
            out.assign(n, LightAliasEntry{});
            if (n == 0) return;

            f64 total = 0.0;
            for (f32 p : power) total += p;
            outTotal = static_cast<f32>(total);
            // NOTE the uniform fallback below breaks pmf = power/total, so the pdf identity a path
            // tracer derives from totalLightPower does not hold there. Unreachable in practice:
            // total <= 0 means no emitter carries power, so no emissive hit can occur.
            if (total <= 0.0)   // degenerate: uniform fallback so a draw is still well-defined
            {
                for (u32 i = 0; i < n; ++i) out[i] = { 1.0f, i, 1.0f / f32(n), 0.0f };
                return;
            }

            std::vector<f32> scaled(n);
            std::vector<u32> small, large;
            small.reserve(n); large.reserve(n);
            for (u32 i = 0; i < n; ++i)
            {
                scaled[i]    = static_cast<f32>(power[i] / total * f64(n));   // p_i * n
                out[i].pmf   = static_cast<f32>(power[i] / total);
                out[i].alias = i;
                out[i].prob  = 1.0f;
                (scaled[i] < 1.0f ? small : large).push_back(i);
            }
            while (!small.empty() && !large.empty())
            {
                const u32 s = small.back(); small.pop_back();
                const u32 l = large.back(); large.pop_back();
                out[s].prob  = scaled[s];
                out[s].alias = l;
                scaled[l]    = (scaled[l] + scaled[s]) - 1.0f;
                (scaled[l] < 1.0f ? small : large).push_back(l);
            }
            // Numerical leftovers on either worklist settle to prob 1 (self-alias).
            for (u32 l : large) { out[l].prob = 1.0f; out[l].alias = l; }
            for (u32 s : small) { out[s].prob = 1.0f; out[s].alias = s; }
        }
    }

    void EmissiveLightGatherer::Gather(const RenderSnapshot& snapshot, GatheredLights& lights,
                                       const EmissiveLightSettings& settings, bool diEnabled)
    {
        LH_PROFILE_FUNCTION();

        // Feature or DI off: no emissive area lights. Emitters keep self-glow + the GI on-hit seed
        // (TlasBuilder leaves the emitter bit unset under the same gate, so the two agree).
        if (!settings.enabled || !diEnabled)
        {
            if (!lights.tris.empty()) ++lights.triEpoch;
            lights.tris.clear();
            lights.emitterEntities.clear();
            m_LastHash = 0;
            BuildLightAliasTable(lights);
            return;
        }

        // Per-instance radiance: factor * strength * emissive-texture mean (placeholder 1 while the mean is
        // still being computed, so a fresh scene starts at the old untextured power, never at zero).
        auto instanceLe = [](const Material& mat) {
            Vec3 texAvg(1.0f);
            if (const MapInfo* em = EmissiveMap(mat))
                if (!EmissiveTextureAverage(em->Uuid, texAvg)) texAvg = Vec3(1.0f);
            return mat.GetEmissiveColor() * mat.GetEmissiveStrength() * texAvg * HarnessRenderSettings::Get().emissive
                 * HarnessRenderSettings::Get().scale;
        };

        // Hash everything the triangle list depends on: each emissive instance's transform, radiance and whether
        // its model is resident yet (a late-loading model must trigger a rebuild) and the power cutoff. Unchanged
        // -> reuse last frame's tris; the alias table over every light is rebuilt below regardless.
        u64 h = 0xcbf29ce484222325ull;
        auto mix  = [&h](u64 v) { h ^= v; h *= 0x100000001b3ull; };
        auto mixF = [&](f32 f) { u32 u; std::memcpy(&u, &f, 4); mix(u); };
        for (const auto& m : snapshot.meshes)
        {
            auto mat = AssetManager::GetAsset<Material>(m.materialUUID);
            if (!mat || !IsEmissiveLightMaterial(*mat, m.isSkinned, m.isDeformable)) continue;
            mix(m.entity); mix(m.modelUUID.GetHalf0()); mix(m.meshIndex);
            mix(AssetManager::GetAsset<Model>(m.modelUUID) ? 1u : 0u);
            const f32* wm = &m.worldMatrix[0][0];
            for (int i = 0; i < 16; ++i) mixF(wm[i]);
            const Vec3 le = instanceLe(*mat);
            mixF(le.x); mixF(le.y); mixF(le.z);
        }
        mixF(settings.minPowerLum);
        // The power floor is judged in exposed units, so the same triangles survive at any EV and emitter scale.
        const f32 floorExposure = Units::ExposureFromEV100(snapshot.environment.exposure.ev100
                                                           + HarnessRenderSettings::Get().evOffset);
        mixF(floorExposure);
        if (h == m_LastHash) { BuildLightAliasTable(lights); return; }   // static emitters: keep cached tris
        m_LastHash = h;
        ++lights.triEpoch;   // triangle indices move: ReSTIR drops history that names a triangle

        // Rebuild the world-space emissive triangle list.
        lights.tris.clear();
        lights.emitterEntities.clear();
        for (const auto& m : snapshot.meshes)
        {
            auto mat = AssetManager::GetAsset<Material>(m.materialUUID);
            if (!mat || !IsEmissiveLightMaterial(*mat, m.isSkinned, m.isDeformable)) continue;
            auto model = AssetManager::GetAsset<Model>(m.modelUUID);
            if (!model) continue;
            auto& meshes = model->GetMeshesData();
            if (m.meshIndex >= meshes.size()) continue;
            const MeshData& md = meshes[m.meshIndex];
            if (md.Vertices.empty() || md.Indices.empty()) continue;   // skinned mesh keeps verts in SkinnedVertices

            const Vec3 avgLe = instanceLe(*mat);
            const f32  leLum = LumOf(avgLe);
            if (leLum <= 0.0f) continue;
            const size_t trisBefore = lights.tris.size();

            const Mat4& W = m.worldMatrix;
            const auto& V = md.Vertices;
            const auto& I = md.Indices;
            const u32   vn = static_cast<u32>(V.size());
            for (size_t t = 0; t + 2 < I.size(); t += 3)
            {
                const u32 i0 = I[t + 0], i1 = I[t + 1], i2 = I[t + 2];
                if (i0 >= vn || i1 >= vn || i2 >= vn) continue;
                const Vec3 p0 = Vec3(W * Vec4(V[i0].Position, 1.0f));
                const Vec3 e1 = Vec3(W * Vec4(V[i1].Position, 1.0f)) - p0;
                const Vec3 e2 = Vec3(W * Vec4(V[i2].Position, 1.0f)) - p0;
                const f32  area = 0.5f * Math::Length(Math::Cross(e1, e2));
                if (area <= 1e-8f) continue;                          // degenerate triangle
                if (Math::TwoPi<f32> * area * leLum * floorExposure < settings.minPowerLum) continue;
                lights.tris.push_back({ p0, area, e1, 0.0f, e2, 0.0f, avgLe, 0.0f });
            }
            if (lights.tris.size() > trisBefore) lights.emitterEntities.push_back(m.entity);
        }
        std::sort(lights.emitterEntities.begin(), lights.emitterEntities.end());

        BuildLightAliasTable(lights);
    }

    void BuildLightAliasTable(GatheredLights& lights)
    {
        // One power-weighted alias table over [locals | tris]: the single source distribution every stochastic
        // light consumer draws from. Power ignores range and cone (a selection heuristic, unbiased either way);
        // None slots get zero power and are never drawn.
        const u32 lc = static_cast<u32>(lights.locals.size());
        const u32 tc = static_cast<u32>(lights.tris.size());
        std::vector<f32> power(lc + tc);
        bool any = false;
        for (u32 i = 0; i < lc; ++i)
        {
            const LocalLightData& l = lights.locals[i];
            const bool live = (l.flags & k_LocalLightTypeMask) != static_cast<u32>(LocalLightType::None);
            power[i] = live ? 4.0f * Math::Pi<f32> * LumOf(l.intensity) : 0.0f;
            any = any || power[i] > 0.0f;
        }
        for (u32 i = 0; i < tc; ++i)
        {
            power[lc + i] = Math::TwoPi<f32> * lights.tris[i].area * LumOf(lights.tris[i].avgLe);
            any = any || power[lc + i] > 0.0f;
        }
        if (!any) { lights.alias.clear(); lights.totalPower = 0.0f; return; }
        BuildAliasTable(power, lights.alias, lights.totalPower);
    }

    u32 EmissiveLightGatherer::PendingTextureAverages()
    {
        return Averages().pending.load(std::memory_order_acquire);
    }
}
