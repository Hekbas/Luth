// RT specular reflections. One GGX-VNDF reflection ray per opaque pixel below a
// roughness cutoff, traced from the slim G-buffer, shaded at the hit (emission + the shared hit lighting) or the
// sharp environment on miss. Outputs lobe-mean incoming radiance (rgb) + world hitDist (a) for the
// specular denoiser; pbr.frag composites it. Opaque-only. see arch/rendering-pipeline.md
import globals;
import gbuffer_texel;
import clamp_stats;
import restir_common;       // PCG/luminance/oct + the light model
import restir_gi_common;    // BranchlessONB + GI_PI
import brdf;                // SampleGGXVNDF (Heitz 2018)
import material;
import material_bindings_rt; // FetchHitSurface + RtAlphaConfirm (Set 3 material, Set 4 bindless)
import hit_shading;
import sky;                 // full-resolution environment (Set 0 b7)
import visibility;          // TLAS (Set 0 b6)
import radiance_cache;

// Set 0 b2: prefiltered env, the sky seen through glass a reflection ray hits.
[[vk::binding(2, 0)]] SamplerCube u_PrefilteredEnv;
// Set 1 b0: LightSSBO (byte-loaded). Set 2: refl output (rgb=radiance,a=hitDist) + depth/normal/roughness.
[[vk::binding(0, 1)]] ByteAddressBuffer g_Lights;
[[vk::binding(0, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> u_Refl;
[[vk::binding(1, 2)]] Sampler2D u_SceneDepth;
[[vk::binding(2, 2)]] Sampler2D u_SlimNormal;      // RG16F oct
[[vk::binding(3, 2)]] Sampler2D u_SlimRoughness;   // R8

struct PC
{
    float4x4     invViewProj;
    uint         frameSeed;
    float        roughnessCutoff;   // skip the trace above this (rough -> prefiltered-env IBL fallback)
    float        maxRayDistance;
    float        fireflyClamp;
    uint         envReady;          // 1 -> IBL prefiltered env bound
    int          gbufferScale;      // 1 = full-res; 2 = half-res (G-buffer reads remap to full)
    int          dispatchW;         // reflection working (dispatch) resolution
    int          dispatchH;
    GtGeomEntry* geomTable;
    float        minLobeAlpha;   // GGX rough^2 floor: near-mirror 1-spp point-samples bright hits -> fireflies
    float        _pad0;          // was neeClamp: reflections keep one firefly control (fireflyClamp)
};
[[vk::push_constant]] PC pc;

// Map a working-res pixel to the full-res G-buffer texel (depth/normal/roughness live at full res).
int2 GbufCoord(int2 p)
{
    return GbufferTexel(p, pc.gbufferScale, int2(ubo.viewportSize));
}

// Reflection-hit radiance: emission plus the shared hit lighting (light sample, sun, escape-ray sky).
float3 ShadeHit(float3 xs, float3 V, HitSurface hs, inout uint seed)
{
    SurfaceBRDF surf = HitSurfaceBRDF(hs, V);
    return hs.emission + HitDirectLighting(g_Lights, pc.geomTable, xs, V, hs, surf, seed)
                       + HitIndirectLighting(g_Lights, pc.geomTable, xs, V, hs, surf, seed);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    int2 pixel = int2(tid.xy);
    int2 size  = int2(pc.dispatchW, pc.dispatchH);
    if (pixel.x >= size.x || pixel.y >= size.y) return;
    int2 gp    = GbufCoord(pixel);

    // Every pixel is written (persistent image): sky / rough / below-horizon write zero, and pbr.frag's
    // reflWeight falls back to prefiltered-env IBL there.
    float depth = u_SceneDepth.Load(int3(gp, 0)).r;
    if (depth >= 1.0)               { u_Refl[uint2(pixel)] = float4(0.0); return; }
    float rough = u_SlimRoughness.Load(int3(gp, 0)).r;
    // With the cache the pass owns the base specular lobe at every roughness: past the traced band a hit is shaded
    // from the cache instead of skipped (rough lobes then see the room, not the unoccluded sky).
    const bool cacheRough = CacheFlag(CACHE_ROUGH_SPEC) && CacheFlag(CACHE_ON);
    if (rough > pc.roughnessCutoff && !cacheRough) { u_Refl[uint2(pixel)] = float4(0.0); return; }

    float3 N        = OctDecode(u_SlimNormal.Load(int3(gp, 0)).rg);
    float2 uv       = (float2(pixel) + 0.5) / float2(size);
    float4 worldH   = mul(pc.invViewProj, float4(uv * 2.0 - 1.0, depth, 1.0));
    float3 worldPos = worldH.xyz / worldH.w;
    float3 V        = normalize(ubo.cameraPos - worldPos);

    uint seed = PassSeed(uint(pixel.y) * uint(size.x) + uint(pixel.x), pc.frameSeed, 6u);

    // invariant: a hit is fully shaded with probability `traced` (the old band weight) and cache-shaded otherwise;
    // restir_shade gives emitter triangles' DI specular the complementary weight, so an emitter's glossy image is
    // counted once: by the full shade's emission, or by DI (a cache-shaded hit adds only emission NEE cannot sample).
    const float traced    = cacheRough ? ((rough > pc.roughnessCutoff) ? 0.0 : 1.0 - smoothstep(ubo.reflParams.y, ubo.reflParams.z, rough)) : 1.0;
    const bool  fromCache = cacheRough && RandFromSeed(seed) >= traced;

    // GGX-VNDF reflection ray: sample a visible half-vector in tangent space (N = +Z), reflect V.
    float3 t, bt; BranchlessONB(N, t, bt);
    float3 Vt = float3(dot(V, t), dot(V, bt), dot(V, N));
    // invariant: the output is the lobe's mean radiance and specAlbedo already holds the masked share, so a
    // below-horizon reflection is redrawn, not counted black.
    float3 R = float3(0.0);
    bool   valid = false;
    for (uint attempt = 0u; attempt < 4u && !valid; ++attempt)
    {
        float3 Ht = SampleGGXVNDF(Vt, max(rough * rough, pc.minLobeAlpha), RandFromSeed(seed), RandFromSeed(seed));
        R     = reflect(-V, Ht.x * t + Ht.y * bt + Ht.z * N);
        valid = dot(N, R) > 0.0;
    }
    // A cache-owned lobe has no IBL behind it (composite weight 1): a grazing view with no sample left takes the
    // mirror direction instead of reading black.
    if (!valid && cacheRough) { R = reflect(-V, N); valid = dot(N, R) > 0.0; }
    if (!valid)                     { u_Refl[uint2(pixel)] = float4(0.0); return; }   // grazing view: no lobe left

    // Trace to the nearest hit; origin offset grows as R grazes (slim normal != geometric -> self-hit guard).
    float  tMin = ubo.rtShadowParams.y;
    float3 ro   = worldPos + N * (ubo.rtShadowParams.z * (2.0 - dot(N, R))) + R * tMin;
    RtAlphaConfirm alpha; alpha.geomTable = pc.geomTable;

    // Leg 0 is the reflection ray; leg 1 the straight view through glass it hit, cache-shaded. One loop keeps the cache
    // shading a single call site: a second inlined copy costs every pixel.
    float3 Li = float3(0.0), T = float3(1.0);
    float  hitDist   = 0.0;
    float  glassLod  = 0.0;
    bool   cacheRay  = fromCache;
    bool   closed    = false;
    [loop] for (uint leg = 0u; leg < 2u; ++leg)
    {
        RayDesc ray; ray.Origin = ro; ray.TMin = tMin; ray.Direction = R; ray.TMax = pc.maxRayDistance;
        RayQuery<RAY_FLAG_NONE> rq;
        // A cache-shaded ray passes glass and blends like the cache's own rays (the cache holds no glass).
        rq.TraceRayInline(topLevelAS, RAY_FLAG_NONE, cacheRay ? GT_VIS_SOLID : GT_VIS_ALL, ray);
        RtConfirmAlphaCandidates(rq, pc.geomTable);
        const bool  miss = rq.CommittedStatus() == COMMITTED_NOTHING;
        const float t    = miss ? pc.maxRayDistance : rq.CommittedRayT();
        if (leg == 0u) hitDist = t;
        // The far face of a closed body. Further glass behind a thin pane is left out: a query on every window.
        if (closed) T *= GlassTransmittance(alpha, ro, R, t);
        if (miss)
        {
            // Miss -> SHARP environment along R (LOD 0; the VNDF already spread R), x iblIntensity; behind rough glass
            // the prefiltered one.
            if (leg == 0u)                Li  = SkyRadiance(R);
            else if (pc.envReady != 0u)   Li += T * u_PrefilteredEnv.SampleLevel(SkyDir(R), glassLod).rgb * ubo.iblIntensity;
            break;
        }
        if (cacheRay)
        {
            Li += T * RadianceFromCacheRay(g_Lights, pc.geomTable, rq, ro, R, seed);
            // An emitter's own light: behind glass no light sample reaches it for this path; on leg 0 DI specular owns it.
            if ((leg != 0u || ubo.restirParams.z <= 0.0) && GtIsEmissiveLight(pc.geomTable[rq.CommittedInstanceID()]))
                Li += T * FetchHitSurface(pc.geomTable, rq.CommittedInstanceID(), rq.CommittedPrimitiveIndex(),
                                          rq.CommittedTriangleBarycentrics(), rq.CommittedObjectToWorld3x4(), R,
                                          ro + R * t).emission;
            break;
        }
        HitSurface hs = FetchHitSurface(pc.geomTable, rq.CommittedInstanceID(), rq.CommittedPrimitiveIndex(),
                                        rq.CommittedTriangleBarycentrics(), rq.CommittedObjectToWorld3x4(), R, ro + R * t);
        Li = ShadeHit(hs.pos, -R, hs, seed);
        if (hs.transmission <= 0.0) break;
        // Glass seen in a reflection: its own shading (the Fresnel reflection included) plus the view through it.
        SurfaceBRDF gs = HitSurfaceBRDF(hs, -R);
        T = (gs.thinSheet ? gs.sheetT : GlassInterfaceTint(hs.baseColor) * (1.0 - gs.glassR))
          * (hs.transmission * (1.0 - hs.metalness) * gs.baseScale);
        ro       = HitRayOrigin(hs.pos, -hs.ng);   // ng faces the ray, so the far side is -ng
        tMin     = 0.0;
        glassLod = hs.roughness * 4.0;
        cacheRay = true;
        closed   = !gs.thinSheet;
    }

    // The path's one firefly control: the 1-spp radiance before the temporal denoiser.
    Li = ClampAndReport(CLAMP_REFL, Li, Luminance(Li), pc.fireflyClamp);

    u_Refl[uint2(pixel)] = float4(Li, hitDist);
}
