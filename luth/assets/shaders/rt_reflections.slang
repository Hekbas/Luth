// RT specular reflections. One GGX-VNDF reflection ray per opaque pixel below a
// roughness cutoff, traced from the slim G-buffer, shaded at the hit (emission + the shared hit lighting) or the
// sharp environment on miss. Outputs lobe-mean incoming radiance (rgb) + world hitDist (a) for the
// specular denoiser; pbr.frag composites it. Opaque-only. see arch/rendering-pipeline.md
import globals;
import clamp_stats;
import restir_common;       // PCG/luminance/oct + the light model
import restir_gi_common;    // BranchlessONB + GI_PI
import brdf;                // SampleGGXVNDF (Heitz 2018)
import material;
import material_bindings_rt; // FetchHitSurface + RtAlphaConfirm (Set 3 material, Set 4 bindless)
import hit_shading;
import sky;                 // full-resolution environment (Set 0 b7)
import visibility;          // TLAS (Set 0 b6)

// Set 0 b2: prefiltered env, the transmitted tap behind glass a reflection ray hits.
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
    if (pc.gbufferScale == 1) return p;
    float2 uv   = (float2(p) + 0.5) / float2(pc.dispatchW, pc.dispatchH);
    int2   full = int2(ubo.viewportSize);
    return clamp(int2(uv * float2(full)), int2(0), full - int2(1));
}

// Outgoing radiance toward the receiver at the reflection hit: emission + the shared hit lighting (local light, sun,
// sky through one BSDF-sampled escape ray). Geometric normal for ray offsets, shading normal for the BSDF.
float3 ShadeHit(float3 xs, float3 V, HitSurface hs, inout uint seed)
{
    SurfaceBRDF surf = HitSurfaceBRDF(hs, V);
    return hs.emission + HitDirectLighting(g_Lights, pc.geomTable, xs, V, hs, surf, seed)
                       + HitSkyLighting(pc.geomTable, xs, V, hs, surf, seed);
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
    if (rough > pc.roughnessCutoff) { u_Refl[uint2(pixel)] = float4(0.0); return; }

    float3 N        = OctDecode(u_SlimNormal.Load(int3(gp, 0)).rg);
    float2 uv       = (float2(pixel) + 0.5) / float2(size);
    float4 worldH   = mul(pc.invViewProj, float4(uv * 2.0 - 1.0, depth, 1.0));
    float3 worldPos = worldH.xyz / worldH.w;
    float3 V        = normalize(ubo.cameraPos - worldPos);

    uint seed = PassSeed(uint(pixel.y) * uint(size.x) + uint(pixel.x), pc.frameSeed, 6u);

    // GGX-VNDF reflection ray: sample a visible half-vector in tangent space (N = +Z), reflect V.
    float3 t, bt; BranchlessONB(N, t, bt);
    float3 Vt = float3(dot(V, t), dot(V, bt), dot(V, N));
    // The output is the lobe's mean incoming radiance, which the composite multiplies by the specular albedo; that
    // albedo already accounts for the masked share of the lobe, so a direction reflected below the horizon is
    // redrawn, not counted as black (counting it darkened every glossy reflection by the masked fraction).
    float3 R = float3(0.0);
    bool   valid = false;
    for (uint attempt = 0u; attempt < 4u && !valid; ++attempt)
    {
        float3 Ht = SampleGGXVNDF(Vt, max(rough * rough, pc.minLobeAlpha), RandFromSeed(seed), RandFromSeed(seed));
        R     = reflect(-V, Ht.x * t + Ht.y * bt + Ht.z * N);
        valid = dot(N, R) > 0.0;
    }
    if (!valid)                     { u_Refl[uint2(pixel)] = float4(0.0); return; }   // grazing view: no lobe left

    // Trace to the nearest hit; origin offset grows as R grazes (slim normal != geometric -> self-hit guard).
    float  tMin = ubo.rtShadowParams.y;
    float3 ro   = worldPos + N * (ubo.rtShadowParams.z * (2.0 - dot(N, R))) + R * tMin;
    RayDesc ray; ray.Origin = ro; ray.TMin = tMin; ray.Direction = R; ray.TMax = pc.maxRayDistance;
    RayQuery<RAY_FLAG_NONE> rq;
    rq.TraceRayInline(topLevelAS, RAY_FLAG_NONE, GT_VIS_ALL, ray);
    RtConfirmAlphaCandidates(rq, pc.geomTable);

    float3 Li;
    float  hitDist;
    if (rq.CommittedStatus() == COMMITTED_NOTHING)
    {
        // Miss -> SHARP environment along R (LOD 0; the VNDF already spread R), x iblIntensity.
        Li      = SkyRadiance(R);
        hitDist = pc.maxRayDistance;
    }
    else
    {
        float  tHit = rq.CommittedRayT();
        float3 xs   = ro + R * tHit;
        HitSurface hs = FetchHitSurface(pc.geomTable, rq.CommittedInstanceID(), rq.CommittedPrimitiveIndex(),
                                        rq.CommittedTriangleBarycentrics(), rq.CommittedObjectToWorld3x4(), R, xs);
        Li      = ShadeHit(xs, -R, hs, seed);
        // Glass seen in a reflection: Fresnel-weighted surface shading + a single straight-through env tap
        // (no bend, no geometry behind glass) -- a bounded stand-in; the PathTrace reference is the oracle.
        if (hs.transmission > 0.0)
        {
            float  tw  = hs.transmission * (1.0 - hs.metalness);
            float  Fg  = F_Dielectric(abs(dot(hs.ns, R)), hs.frontFace ? (1.0 / hs.ior) : hs.ior);
            float3 thr = (pc.envReady != 0u) ? u_PrefilteredEnv.SampleLevel(SkyDir(R), hs.roughness * 4.0).rgb * ubo.iblIntensity : float3(0.0);
            Li = lerp(Li, Li * Fg + (1.0 - Fg) * thr, tw);   // achromatic transmitted env (tint = absorption, not albedo)
        }
        hitDist = tHit;
    }

    // The path's one firefly control: the 1-spp radiance before the temporal denoiser.
    Li = ClampAndReport(CLAMP_REFL, Li, Luminance(Li), pc.fireflyClamp);

    u_Refl[uint2(pixel)] = float4(Li, hitDist);
}
