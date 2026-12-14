#include "luthpch.h"
#include "luth/renderer/settings/HarnessRenderSettings.h"
#include "luth/renderer/lighting/EmissiveLightGatherer.h"
#include "luth/renderer/PhotometricUnits.h"
#include "luth/renderer/lighting/EmissiveLight.h"
#include "luth/renderer/lighting/EmissiveTriangleMeans.h"
#include "luth/renderer/settings/EmissiveLightSettings.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/resources/Model.h"
#include "luth/resources/AssetManager.h"
#include "luth/resources/Image.h"
#include "luth/core/RenderSnapshot.h"

#include <algorithm>
#include <cstring>

namespace Luth
{
    namespace
    {
        inline f32 LumOf(const Vec3& c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }

        // The material's emissive map, if it samples one.
        const MapInfo* EmissiveMap(const Material& mat)
        {
            for (const MapInfo& m : mat.GetTextures())
                if (m.type == MapType::Emissive && m.Uuid.IsValid()) return mat.IsUseMapEnabled(m.type) ? &m : nullptr;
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
            RefreshTable(lights);
            return;
        }

        // Radiance of an instance before its emissive map: factor * strength. The map contributes one mean per triangle
        // (white while it is still being read, so a fresh scene starts at the untextured power, never at zero).
        auto instanceLe = [](const Material& mat) {
            return mat.GetEmissiveColor() * mat.GetEmissiveStrength() * HarnessRenderSettings::Get().emissive
                 * HarnessRenderSettings::Get().scale;
        };
        auto mapMeans = [](const Material& mat, const MeshDrawSnapshot& row, const std::shared_ptr<Model>& model) {
            const MapInfo* em = EmissiveMap(mat);
            EmissiveMeans::Result r = em ? EmissiveMeans::Get(*em, row.modelUUID, model, row.meshIndex) : EmissiveMeans::Result{};
            // A graph may move, tile or ignore the map: a triangle that is dark in the mesh's own UVs can still glow.
            if (mat.HasGraph()) r.means.reset();
            return r;
        };

        // Triangle-list hash (transforms, radiance, residency, cutoff).
        u64 h = 0xcbf29ce484222325ull;
        auto mix  = [&h](u64 v) { h ^= v; h *= 0x100000001b3ull; };
        auto mixF = [&](f32 f) { u32 u; std::memcpy(&u, &f, 4); mix(u); };
        bool stale = false;
        for (const auto& m : snapshot.meshes)
        {
            auto mat = AssetManager::GetAsset<Material>(m.materialUUID);
            if (!mat || !IsEmissiveLightMaterial(*mat, m.isSkinned, m.isDeformable)) continue;
            mix(m.entity); mix(m.modelUUID.GetHalf0()); mix(m.meshIndex);
            // Residency and reloads: a reloaded model's triangles rebuild on the first render that captured it.
            const auto model = ResolveRowModel(m);
            mix(model ? u64(m.modelGeneration) + 1u : 0u);
            stale = stale || (!model && AssetManager::GetAsset<Model>(m.modelUUID));
            const f32* wm = &m.worldMatrix[0][0];
            for (int i = 0; i < 16; ++i) mixF(wm[i]);
            const Vec3 le = instanceLe(*mat);
            mixF(le.x); mixF(le.y); mixF(le.z);
            const EmissiveMeans::Result map = mapMeans(*mat, m, model);
            mix(map.serial); mixF(map.mapMean.x); mixF(map.mapMean.y); mixF(map.mapMean.z);
        }
        mixF(settings.minPowerLum);
        // The power floor is judged in exposed units, so the same triangles survive at any EV and emitter scale.
        const f32 floorExposure = Units::ExposureFromEV100(snapshot.environment.exposure.DarkestEV100()
                                                           + HarnessRenderSettings::Get().evOffset);
        mixF(floorExposure);
        // Static emitters keep their cached tris. So does the one render whose rows predate a model reload (their
        // mesh indices may name other meshes in the new model): its emitters change on the next render instead of
        // dropping out for one.
        if (h == m_LastHash || stale) { RefreshTable(lights); return; }
        m_LastHash = h;
        ++lights.triEpoch;   // triangle indices move: ReSTIR drops history that names a triangle

        // Rebuild the world-space emissive triangle list.
        EmissiveMeans::Prune();
        lights.tris.clear();
        lights.emitterEntities.clear();
        for (const auto& m : snapshot.meshes)
        {
            auto mat = AssetManager::GetAsset<Material>(m.materialUUID);
            if (!mat || !IsEmissiveLightMaterial(*mat, m.isSkinned, m.isDeformable)) continue;
            auto model = ResolveRowModel(m);
            if (!model) continue;
            auto& meshes = model->GetMeshesData();
            if (m.meshIndex >= meshes.size()) continue;
            const MeshData& md = meshes[m.meshIndex];
            if (md.Vertices.empty() || md.Indices.empty()) continue;   // skinned mesh keeps verts in SkinnedVertices

            const Vec3 le = instanceLe(*mat);
            if (LumOf(le) <= 0.0f) continue;
            const EmissiveMeans::Result map = mapMeans(*mat, m, model);
            const size_t trisBefore = lights.tris.size();

            const Mat4& W = m.worldMatrix;
            const auto& V = md.Vertices;
            const auto& I = md.Indices;
            const u32   vn = static_cast<u32>(V.size());
            for (size_t t = 0; t + 2 < I.size(); t += 3)
            {
                const Vec3 avgLe = le * (map.means ? (*map.means)[t / 3] : map.mapMean);
                const f32  leLum = LumOf(avgLe);
                if (leLum <= 0.0f) continue;                          // an unlit part of the map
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

        RefreshTable(lights);
    }

    Vec3 MeanTexelRgb(const u8* rgba, size_t texels, bool srgb)
    {
        if (texels == 0) return Vec3(1.0f);
        f32 lut[256];
        for (int v = 0; v < 256; ++v) lut[v] = srgb ? Image::SrgbToLinear(v / 255.0f) : v / 255.0f;
        f64 sum[3] = {};
        for (size_t i = 0; i < texels; ++i)
            for (int c = 0; c < 3; ++c) sum[c] += lut[rgba[i * 4 + c]];
        return Vec3(f32(sum[0] / texels), f32(sum[1] / texels), f32(sum[2] / texels));
    }

    // Alias weight of a local light: its power in lumens, up to the shared luminance scale.
    static f32 LocalLightPower(const LocalLightData& l)
    {
        const u32 type = l.flags & k_LocalLightTypeMask;
        if (type == static_cast<u32>(LocalLightType::None)) return 0.0f;
        f32 emit = 4.0f * Math::Pi<f32>;   // a point's 4 pi I; a one-sided Lambertian plane's pi L A
        if (type == static_cast<u32>(LocalLightType::Rect) || type == static_cast<u32>(LocalLightType::Disk))
        {
            u32 hBits; std::memcpy(&hBits, &l.cosInner, sizeof(u32));
            const Vec2 h = Math::UnpackHalf2x16(hBits);
            const f32 area = type == static_cast<u32>(LocalLightType::Disk) ? Math::Pi<f32> * h.x * h.x : 4.0f * h.x * h.y;
            emit = Math::Pi<f32> * area;
        }
        return emit * LumOf(l.intensity);
    }

    void EmissiveLightGatherer::RefreshTable(GatheredLights& lights)
    {
        u64 h = 0xcbf29ce484222325ull;
        auto mix = [&h](u64 v) { h ^= v; h *= 0x100000001b3ull; };
        mix(lights.triEpoch); mix(lights.tris.size()); mix(lights.locals.size());
        for (const LocalLightData& l : lights.locals)
        {
            const f32 p = LocalLightPower(l);
            u32 bits; std::memcpy(&bits, &p, sizeof(u32));
            mix(bits);
        }
        if (h == m_TableHash) return;
        m_TableHash = h;
        ++lights.tableEpoch;
        BuildLightAliasTable(lights);
    }

    void BuildLightAliasTable(GatheredLights& lights)
    {
        LH_PROFILE_FUNCTION();
        // invariant: the one alias table every light consumer draws from; None slots have zero power.
        const u32 lc = static_cast<u32>(lights.locals.size());
        const u32 tc = static_cast<u32>(lights.tris.size());
        std::vector<f32> power(lc + tc);
        bool any = false;
        for (u32 i = 0; i < lc; ++i)
        {
            power[i] = LocalLightPower(lights.locals[i]);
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

    u32 EmissiveLightGatherer::PendingTextureAverages() { return EmissiveMeans::Pending(); }
}
