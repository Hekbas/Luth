// Lighting at a ray hit, shared by the ReSTIR GI secondary vertex and the RT reflection hit: the full surface BSDF
// toward the vertex that sees the hit, one local-light sample from the same distribution the path tracer draws,
// the deterministic sun, and the sky through one BSDF-sampled ray that must escape (sky only ever arrives through a
// traced miss, never as unoccluded irradiance). The path tracer runs the same terms plus its MIS weight for
// emitters it can also reach by BSDF sampling. see arch/rendering-pipeline.md
import globals;
import material;
import material_bindings_rt;   // HitSurface + RtAlphaConfirm
import restir_common;          // light buffer accessors + DrawLightCandidate / ReSampleLight
import brdf;
import bsdf_sampling;
import sky;
import visibility;

// The BSDF surface of a fetched hit, seen from V (V = direction back toward the vertex the hit radiance goes to).
public SurfaceBRDF HitSurfaceBRDF(HitSurface s, float3 V)
{
    return MakeSurfaceBRDF(s.ns, s.T, cross(s.ns, s.T) * s.tSign, s.hasTangent, V, s.baseColor, s.metalness,
                           s.roughness, s.specular, s.clearcoat, s.clearcoatRoughness, s.anisotropy,
                           s.anisotropyRotation, s.transmission, s.ior, s.frontFace, s.sheenColor, s.sheenRoughness,
                           s.subsurfaceColor, s.subsurfaceRadius, s.subsurfaceThickness);
}

// Reflected radiance toward V from one local-light sample (x invSourcePdf) plus the sun. No emission and no MIS:
// callers own the emitter partition (DI owns emissive lights at primary pixels, GI drops them at the hit).
public float3 HitDirectLighting(ByteAddressBuffer lb, GtGeomEntry* geomTable, float3 x, float3 V, HitSurface hs,
                                SurfaceBRDF surf, inout uint seed)
{
    RtAlphaConfirm alpha; alpha.geomTable = geomTable;
    float3 Lo = float3(0.0);
    if (LightAliasCount(lb) > 0u)
    {
        uint lightIndex; uint uvPacked; float invSourcePdf;
        DrawLightCandidate(lb, seed, lightIndex, uvPacked, invSourcePdf);
        LightSample ls = ReSampleLight(lb, lightIndex, uvPacked, x);
        if (invSourcePdf > 0.0 && dot(hs.ns, ls.L) > 0.0
            && (!LightCastsShadow(lb, lightIndex)
                || VisibleFromHit(alpha, x, hs.ng, ls.L, ShadowTMaxFromHit(LightSampleIsArea(lb, lightIndex), ls.dist))))
            Lo += EvalSurfBRDFTimesNdotL(ls.L, ls.Li, V, surf) * invSourcePdf;
    }
    DirectionalLightData dl = LoadDirLight(lb);
    if (dl.intensity > 0.0)
    {
        float3 Lsun = normalize(-dl.direction);
        if (dot(hs.ns, Lsun) > 0.0 && VisibleFromHit(alpha, x, hs.ng, Lsun, 1.0e30))
            Lo += EvalSurfBRDFTimesNdotL(Lsun, dl.color * dl.intensity, V, surf);
    }
    return Lo;
}

// Sky reflected toward V through one BSDF sample: the environment if that direction escapes the scene's solid
// geometry, else nothing (the bounce beyond is the world-space cache's job). Unbiased for the sky-only next bounce.
public float3 HitSkyLighting(GtGeomEntry* geomTable, float3 x, float3 V, HitSurface hs, SurfaceBRDF surf,
                             inout uint seed)
{
    if (!SkyReady()) return float3(0.0);
    LobeProbs lp = ComputeLobeProbs(V, hs, surf);
    float3 dir; float3 tp = float3(1.0); bool transmitted; float pdf;
    if (!SampleBSDF(V, hs, surf, lp, seed, dir, tp, transmitted, pdf) || transmitted) return float3(0.0);
    RtAlphaConfirm alpha; alpha.geomTable = geomTable;
    return VisibleFromHit(alpha, x, hs.ng, dir, 1.0e30) ? tp * SkyRadiance(dir) : float3(0.0);
}
