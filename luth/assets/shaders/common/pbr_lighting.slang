// Shared forward lighting for PBR raster consumers: the clustered point-light loop and split-sum IBL ambient.
// Set 3 here is bindings 0-2 only; the opaque-depth-coupled screen-space inputs stay with the consumer.
// see arch/rendering-pipeline.md
import globals;        // ubo
import restir_common;  // the light model (lights.slang, re-exported) + Luminance
import visibility;     // the one shadow-ray entry point
import brdf;           // SurfaceBRDF + EvalSurfBRDFTimesNdotL; owns the Set 0 b3 albedo table
import ltc;            // polygonal area lights (Set 0 b9 table)

// Set 0 b1-b2: IBL (b0 = GlobalUniforms via globals, b3 = the albedo table via brdf).
[[vk::binding(1, 0)]] SamplerCube u_IrradianceMap;
[[vk::binding(2, 0)]] SamplerCube u_PrefilteredMap;

// Set 3 b0-b2: light SSBO (byte-loaded header+array) + cluster grid + light-index list.
[[vk::binding(0, 3)]] ByteAddressBuffer       g_Lights;
[[vk::binding(1, 3)]] StructuredBuffer<uint2> g_ClusterGrid;   // (offset, count) into the index list
[[vk::binding(2, 3)]] StructuredBuffer<uint>  g_LightIndex;

public static const float GI_PI = 3.14159265358979;   // remodulation constant shared with the consumer

public static const uint k_ClusterTilesX  = 16u;
public static const uint k_ClusterTilesY  =  9u;
public static const uint k_ClusterSlicesZ = 48u;

// The light buffer bound at Set 3 b0 (lights.slang layout).
public DirectionalLightData LoadDirLight() { return LoadDirLight(g_Lights); }

public uint ComputeClusterID(float4 fragCoord, float2 viewportPx, float nearZ, float farZ)
{
    float linDepth = (nearZ * farZ) / (farZ - fragCoord.z * (farZ - nearZ));   // Olsson log slice
    uint  slice = uint(floor(log(max(linDepth, nearZ) / nearZ) / log(farZ / nearZ) * float(k_ClusterSlicesZ)));
    slice = clamp(slice, 0u, k_ClusterSlicesZ - 1u);
    uint2 tile = uint2(fragCoord.xy / (viewportPx / float2(k_ClusterTilesX, k_ClusterTilesY)));
    tile.x = min(tile.x, k_ClusterTilesX - 1u);
    tile.y = min(tile.y, k_ClusterTilesY - 1u);
    return slice * k_ClusterTilesX * k_ClusterTilesY + tile.y * k_ClusterTilesX + tile.x;
}

// A planar (rect, disk) light by LTC, unshadowed: diffuse by the cosine form factor, the base and coat lobes by their
// fitted LTCs scaled by the surface's own directional albedos, sheen as a cosine. Anisotropy shades isotropically and
// local subsurface terms are left out; ReSTIR DI and the path tracer integrate the full BSDF. The disk is the
// equal-area octagon.
float3 EvalPlanarLightLtc(LocalLightData l, float3 x, float3 V, SurfaceBRDF s)
{
    PlanarLight pl = LoadPlanarLight(l);
    float3 toX = x - l.position;
    if (dot(pl.N, toX) <= 0.0) return float3(0.0);   // behind the one-sided emitter
    float w = LightRangeWindow(max(dot(toX, toX) - l.radius * l.radius, 0.0), l.range);
    if (w <= 0.0) return float3(0.0);

    float3 poly[k_LtcMaxVerts];
    uint   n;
    if (pl.disk)
    {
        const float rr = pl.hw * 1.05390;   // octagon of the disk's area: R = r sqrt(pi / (2 sqrt 2))
        n = 8u;
        for (uint i = 0u; i < 8u; ++i)
        {
            float a = float(i) * 0.78539816339;
            poly[i] = l.position + rr * (cos(a) * pl.T + sin(a) * pl.B);
        }
    }
    else
    {
        n = 4u;
        poly[0] = l.position - pl.hw * pl.T - pl.hh * pl.B;
        poly[1] = l.position + pl.hw * pl.T - pl.hh * pl.B;
        poly[2] = l.position + pl.hw * pl.T + pl.hh * pl.B;
        poly[3] = l.position - pl.hw * pl.T + pl.hh * pl.B;
    }
    // Shading frame with V in the xz plane, the frame the table was fitted in.
    float  NoV = saturate(dot(s.N, V));
    float3 t1  = V - s.N * dot(V, s.N);
    t1 = (dot(t1, t1) > 1.0e-8) ? normalize(t1) : (abs(s.N.z) < 0.999 ? normalize(cross(s.N, float3(0.0, 0.0, 1.0)))
                                                                         : float3(1.0, 0.0, 0.0));
    float3 t2 = cross(s.N, t1);
    for (uint i = 0u; i < n; ++i)
    {
        float3 d = poly[i] - x;
        poly[i] = float3(dot(d, t1), dot(d, t2), dot(d, s.N));
    }
    const float3x3 I = float3x3(float3(1.0, 0.0, 0.0), float3(0.0, 1.0, 0.0), float3(0.0, 0.0, 1.0));
    float ff   = LtcPolygon(I, poly, n);
    float spec = (NoV > 0.0) ? LtcPolygon(LtcMinv(s.roughness, max(NoV, 1.0e-3)), poly, n) : 0.0;
    float3 base = s.diffuseW * s.albedo * ff + s.specAlbedo * spec;
    float sheenW = max(s.sheenColor.r, max(s.sheenColor.g, s.sheenColor.b));
    if (sheenW > 0.0) base = base * s.sheenScale + s.sheenColor * E_Sheen(max(NoV, 1.0e-4), s.sheenRoughness) * ff;
    if (s.clearcoat > 0.0)
    {
        float coat = (NoV > 0.0) ? LtcPolygon(LtcMinv(s.clearcoatRoughness, max(NoV, 1.0e-3)), poly, n) : 0.0;
        base = base * s.coatScale + (1.0 - s.coatScale) * coat;
    }
    return l.intensity * (w * base);
}

// invariant: the exhaustive shadowed local-light estimate, used where DI does not run and the reference DI is
// scored against. Sphere lights at their centre (the far-field limit of their area sample).
public float3 EvalClusteredLights<A : IAlphaConfirm>(A alpha, float4 fragCoord, float3 worldPos, float3 V, SurfaceBRDF s)
{
    float3 Lo        = float3(0.0);
    uint   clusterID = ComputeClusterID(fragCoord, ubo.viewportSize, ubo.nearZ, ubo.farZ);
    uint2  oc        = g_ClusterGrid[clusterID];
    for (uint k = 0u; k < oc.y; ++k)
    {
        uint           idx = g_LightIndex[oc.x + k];
        LocalLightData l   = LoadLocalLight(g_Lights, idx);
        if (LocalLightIsPlanar(l))
        {
            // One shadow ray to the emitter's centre (documented approximation: no penumbra in this loop).
            LightSample lc = EvalLocalLightCenter(l, worldPos);
            float3 Lo1 = EvalPlanarLightLtc(l, worldPos, V, s);
            if (all(Lo1 <= 0.0)) continue;
            float3 T = ((l.flags & LOCAL_LIGHT_CAST_SHADOWS) != 0u)
                     ? TransmittanceToLight(alpha, worldPos, s.N, worldPos + lc.L * lc.dist) : float3(1.0);
            Lo += Lo1 * T;
            continue;
        }
        l.radius = 0.0;
        LightSample    ls  = EvalLocalLight(l, 0u, worldPos);
        if (all(ls.Li <= 0.0) || dot(s.N, ls.L) <= 0.0) continue;
        float3 T = ((l.flags & LOCAL_LIGHT_CAST_SHADOWS) != 0u)
                 ? TransmittanceToLight(alpha, worldPos, s.N, worldPos + ls.L * ls.dist) : float3(1.0);
        if (all(T <= 0.0)) continue;
        Lo += EvalSurfBRDFTimesNdotL(ls.L, ls.Li * T, V, s);
    }
    return Lo;
}

// Split-sum IBL ambient. envBRDF + specularIBL returned so the consumer's RT-reflection composite can swap
// specularIBL out for traced radiance above the roughness cutoff.
public struct IblResult { public float3 ambient; public float3 envBRDF; public float3 specularIBL;
                          public float3 diffuseIBL; }   // diffuseIBL: the kD*irradiance part of
// ambient, carrying the same ao/iblIntensity/sheen/coat attenuation, so a consumer whose RT channel
// supersedes unoccluded diffuse can subtract exactly what it replaces (see specularIBL's role).

// Unoccluded cosine-convolved sky irradiance for normal N, before albedo/kD/intensity. The convolution
// stores E/pi (LearnOpenGL convention), which is why the diffuse consumer multiplies by albedo with no
// 1/pi of its own. Exposed so a consumer can form the ratio against an OCCLUDED estimate of the same
// quantity and recover a per-pixel sky visibility. see pbr_shade.slang
public float3 IblIrradiance(float3 N) { return u_IrradianceMap.Sample(SkyDir(N)).rgb; }

// The unoccluded prefiltered sky along R at a roughness (the split-sum radiance, before envBRDF and intensity).
public float3 PrefilteredSky(float3 R, float roughness) { return u_PrefilteredMap.SampleLevel(SkyDir(R), roughness * 4.0).rgb; }

// specOcc scales the environment SPECULAR lobes (base spec, sheen env, coat env). They are otherwise
// applied with no occlusion at all beyond screen-space GTAO, which cannot know a point sits inside an
// arcade: measured against a path-traced reference that additive leak was ~0.05 radiance, larger than
// the scene's own mean, and it dominated every shadowed pixel (17x error in the darkest decile).
// The diffuse half needs no factor here -- pbr_shade subtracts it outright once GI carries the sky.
// Pass 1.0 to keep the legacy unoccluded behaviour.
public IblResult EvalIblAmbient(SurfaceBRDF s, float3 V, float ao, float iblIntensity, float specOcc)
{
    float3 diffuseIBL = u_IrradianceMap.Sample(SkyDir(s.N)).rgb * s.albedo;

    const float MAX_REFLECTION_LOD = 4.0;
    // Anisotropic bent reflection (McAuley/Filament): warp N toward the stretched-highlight axis.
    float3 R;
    if (abs(s.anisotropy) > 1.0e-3)
    {
        float3 dir  = (s.anisotropy >= 0.0) ? s.B : s.T;
        float3 nA   = cross(cross(dir, V), dir);
        float  bend = abs(s.anisotropy) * saturate(5.0 * s.roughness);
        R = reflect(-V, normalize(lerp(s.N, nA, bend)));
    }
    else
        R = reflect(-V, s.N);
    float3 prefilteredColor = u_PrefilteredMap.SampleLevel(SkyDir(R), s.roughness * MAX_REFLECTION_LOD).rgb;

    IblResult r;
    // invariant: envBRDF is the surface's specAlbedo and stays unoccluded (a traced reflection is already occluded);
    // only the cubemap term takes specOcc.
    r.envBRDF     = s.specAlbedo;
    r.specularIBL = prefilteredColor * r.envBRDF * specOcc;
    float3 diffusePart = s.diffuseW * diffuseIBL;
    float3 base = diffusePart + r.specularIBL;

    // Sheen under the coat: E_Sheen split-sum on the GGX prefilter (as Filament); layer scales fold into envBRDF.
    float sheenW = max(s.sheenColor.r, max(s.sheenColor.g, s.sheenColor.b));
    if (sheenW > 0.0)
    {
        float  sr = clamp(s.sheenRoughness, 0.04, 1.0);
        float3 sheenEnv = u_PrefilteredMap.SampleLevel(SkyDir(reflect(-V, s.N)), sr * MAX_REFLECTION_LOD).rgb
                        * (s.sheenColor * E_Sheen(max(dot(s.N, V), 0.0), sr)) * specOcc;
        base = base * s.sheenScale + sheenEnv;
    }
    if (s.clearcoat > 0.0)
    {
        // Coat env lobe: its albedo is exactly what coatScale removes from the layers below.
        float3 ccSpec = u_PrefilteredMap.SampleLevel(SkyDir(reflect(-V, s.N)), s.clearcoatRoughness * MAX_REFLECTION_LOD).rgb
                      * ((1.0 - s.coatScale) * specOcc);
        base = base * s.coatScale + ccSpec;
    }
    diffusePart   *= s.baseScale;
    r.envBRDF     *= s.baseScale;
    r.specularIBL *= s.baseScale;
    r.ambient    = base * ao * iblIntensity;
    r.diffuseIBL = diffusePart * ao * iblIntensity;
    return r;
}
