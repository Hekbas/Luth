// Lighting at a ray hit, shared by the ReSTIR GI secondary vertex, the RT reflection hit and the radiance cache's
// update paths: the full surface BSDF toward the vertex that sees them, one local-light sample from the same
// distribution the path tracer draws, the deterministic sun, an environment sample, and one BSDF-sampled ray that
// takes the sky on a miss and the world-space radiance cache on a hit (sky only ever arrives through a traced ray,
// never as unoccluded irradiance). see arch/rendering-pipeline.md
import globals;
import material;
import material_bindings_rt;   // HitSurface + RtAlphaConfirm
import restir_common;          // light buffer accessors + DrawLightCandidate / ReSampleLight
import restir_gi_common;       // SampleCosHemisphere
import brdf;
import bsdf_sampling;
import sky;
import visibility;
import radiance_cache;
import env_sampling;

// The BSDF surface of a fetched hit, seen from V (V = direction back toward the vertex the hit radiance goes to).
public SurfaceBRDF HitSurfaceBRDF(HitSurface s, float3 V)
{
    return MakeSurfaceBRDF(s.ns, s.T, cross(s.ns, s.T) * s.tSign, s.hasTangent, V, s.baseColor, s.metalness,
                           s.roughness, s.specular, s.clearcoat, s.clearcoatRoughness, s.anisotropy,
                           s.anisotropyRotation, s.transmission, s.ior, s.frontFace, s.sheenColor, s.sheenRoughness,
                           s.subsurfaceColor, s.subsurfaceRadius, s.subsurfaceThickness);
}

// invariant: one light sample plus the sun, no emission and no MIS; callers own the emitter partition.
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
        if (invSourcePdf > 0.0 && dot(hs.ns, ls.L) > 0.0)
        {
            float3 T = LightCastsShadow(lb, lightIndex)
                     ? TransmittanceFromHit(alpha, x, hs.ng, ls.L, ShadowTMaxFromHit(LightSampleIsArea(lb, lightIndex), ls.dist))
                     : float3(1.0);
            Lo += EvalSurfBRDFTimesNdotL(ls.L, ls.Li * T, V, surf) * invSourcePdf;
        }
    }
    DirectionalLightData dl = LoadDirLight(lb);
    if (dl.intensity > 0.0)
    {
        float3 Lsun = normalize(-dl.direction);
        if (dot(hs.ns, Lsun) > 0.0)
            Lo += EvalSurfBRDFTimesNdotL(Lsun, dl.color * dl.intensity * TransmittanceFromHit(alpha, x, hs.ng, Lsun, 1.0e30),
                                         V, surf);
    }
    return Lo;
}

// Sky through an environment-table sample, MIS-weighted against the BSDF ray of HitIndirectLighting.
public float3 HitEnvLighting(GtGeomEntry* geomTable, float3 x, float3 V, HitSurface hs, SurfaceBRDF surf, LobeProbs lp,
                             inout uint seed)
{
    if (!CacheFlag(CACHE_ENV_IS) || !EnvTableReady() || !SkyReady()) return float3(0.0);
    float u0 = RandFromSeed(seed), u1 = RandFromSeed(seed), u2 = RandFromSeed(seed), u3 = RandFromSeed(seed);
    float pdfEnv;
    float3 L = SampleEnvDirection(u0, u1, u2, u3, pdfEnv);
    if (pdfEnv <= 0.0 || dot(hs.ns, L) <= 0.0) return float3(0.0);
    RtAlphaConfirm alpha; alpha.geomTable = geomTable;
    const float3 T = TransmittanceFromHit(alpha, x, hs.ng, L, 1.0e30);
    if (all(T <= 0.0)) return float3(0.0);
    float pdfBsdf = BsdfPdfReflect(V, L, hs, surf, lp);
    return EvalSurfBRDFTimesNdotL(L, SkyRadiance(L) * T, V, surf) * (MisPowerWeight(pdfEnv, pdfBsdf) / pdfEnv);
}

// MIS weight of a BSDF-sampled ray that reached the sky, against HitEnvLighting's sample.
public float EnvMisWeightForBsdf(float pdfBsdf, float3 dir)
{
    if (!CacheFlag(CACHE_ENV_IS) || !EnvTableReady() || pdfBsdf <= 0.0) return 1.0;
    return MisPowerWeight(pdfBsdf, EnvPdf(dir));
}

static const float HIT_PI = 3.14159265358979;

// invariant: beyond the first ray-traced vertex surfaces are treated as fully rough: outgoing = albedo x E / pi with
// the albedo every lobe has toward V (diffuse, specular with multiscatter, coat). Energy is exact; lobe shape is not.
public float3 FullyRoughAlbedo(SurfaceBRDF surf)
{
    return (surf.albedo * surf.diffuseW + surf.specAlbedo) * surf.baseScale + (1.0 - surf.coatScale);
}

// Emission a ray brings back from a hit that NEE does not already sample (the emitter partition).
public float3 UnsampledEmission(GtGeomEntry* geomTable, uint customIndex, HitSurface ht)
{
    return GtIsEmissiveLight(geomTable[customIndex]) ? float3(0.0) : ht.emission;
}

// Direct irradiance on the face (x, n): one light sample, the sun and an environment sample (MIS against the cosine
// continuation the cache paths use), each shadow-tested.
public float3 HitIrradianceDirect(ByteAddressBuffer lb, GtGeomEntry* geomTable, float3 x, float3 n, inout uint seed)
{
    RtAlphaConfirm alpha; alpha.geomTable = geomTable;
    float3 E = float3(0.0);
    if (LightAliasCount(lb) > 0u)
    {
        uint lightIndex; uint uvPacked; float invSourcePdf;
        DrawLightCandidate(lb, seed, lightIndex, uvPacked, invSourcePdf);
        LightSample ls = ReSampleLight(lb, lightIndex, uvPacked, x);
        const float c = dot(n, ls.L);
        if (invSourcePdf > 0.0 && c > 0.0)
        {
            float3 T = LightCastsShadow(lb, lightIndex)
                     ? TransmittanceFromHit(alpha, x, n, ls.L, ShadowTMaxFromHit(LightSampleIsArea(lb, lightIndex), ls.dist))
                     : float3(1.0);
            E += ls.Li * T * (c * invSourcePdf);
        }
    }
    DirectionalLightData dl = LoadDirLight(lb);
    if (dl.intensity > 0.0)
    {
        float3 Lsun = normalize(-dl.direction);
        const float c = dot(n, Lsun);
        if (c > 0.0) E += dl.color * TransmittanceFromHit(alpha, x, n, Lsun, 1.0e30) * (dl.intensity * c);
    }
    if (CacheFlag(CACHE_ENV_IS) && EnvTableReady() && SkyReady())
    {
        float u0 = RandFromSeed(seed), u1 = RandFromSeed(seed), u2 = RandFromSeed(seed), u3 = RandFromSeed(seed);
        float pdfEnv;
        float3 L = SampleEnvDirection(u0, u1, u2, u3, pdfEnv);
        const float c = dot(n, L);
        if (pdfEnv > 0.0 && c > 0.0)
            E += SkyRadiance(L) * TransmittanceFromHit(alpha, x, n, L, 1.0e30)
               * (c * MisPowerWeight(pdfEnv, c / HIT_PI) / pdfEnv);
    }
    return E;
}

// MIS weight of a cosine-sampled ray that reached the sky, against HitIrradianceDirect's environment sample.
public float EnvMisWeightForCosine(float3 dir, float cosine)
{
    if (!CacheFlag(CACHE_ENV_IS) || !EnvTableReady()) return 1.0;
    return MisPowerWeight(cosine / HIT_PI, EnvPdf(dir));
}

// The cache's radiance for a committed cache-ray hit, from the hit's geometry alone (no material decode). With the
// footprint rule a hit closer than its voxel does not count: the voxel would light its own neighbourhood.
public bool QueryCacheHit(GtGeomEntry* geomTable, inout RayQuery<RAY_FLAG_NONE> rq, float3 dir, bool footprint, out float3 L)
{
    L = float3(0.0);
    if (!CacheFlag(CACHE_ON)) return false;
    HitGeometry g = GatherHitGeometry(geomTable, rq.CommittedInstanceID(), rq.CommittedPrimitiveIndex(),
                                      rq.CommittedTriangleBarycentrics(), rq.CommittedObjectToWorld3x4(), dir);
    if (footprint && rq.CommittedRayT() < CacheVoxelSize(g.pos)) return false;
    return CacheQuery(g.pos, g.ng, L);
}

// One cosine-sampled ray's irradiance estimate on the face (x, n): pi x the radiance it brings back (sky on a miss,
// the cache on a hit, nothing while the entry is untrusted).
float3 IrradianceOneRay(GtGeomEntry* geomTable, float3 x, float3 n, inout uint seed)
{
    float u0 = RandFromSeed(seed), u1 = RandFromSeed(seed);
    float pdf;
    float3 d = SampleCosHemisphere(n, float2(u0, u1), pdf);
    RayQuery<RAY_FLAG_NONE> rq;
    if (!TraceCacheRay(geomTable, HitRayOrigin(x, n), d, rq))
    {
        RtAlphaConfirm alpha; alpha.geomTable = geomTable;
        return HIT_PI * SkyRadiance(d) * TransmittanceFromHit(alpha, x, n, d, 1.0e30) * EnvMisWeightForCosine(d, dot(n, d));
    }
    float3 L;
    return QueryCacheHit(geomTable, rq, d, false, L) ? HIT_PI * L : float3(0.0);
}

// What the cache would hold for a hit, estimated on the spot: unsampled emission plus the fully rough albedo times
// direct irradiance and one more cosine bounce into the cache, over pi. SHaRC's footprint rule continues the path
// here; stopping at direct light would drop a bounce and feed the loss back.
public float3 RadianceOnTheSpot(ByteAddressBuffer lb, GtGeomEntry* geomTable, HitSurface ht, uint customIndex, float3 dir,
                                inout uint seed)
{
    float3 E = HitIrradianceDirect(lb, geomTable, ht.pos, ht.ng, seed) + IrradianceOneRay(geomTable, ht.pos, ht.ng, seed);
    return UnsampledEmission(geomTable, customIndex, ht) + FullyRoughAlbedo(HitSurfaceBRDF(ht, -dir)) * E * (1.0 / HIT_PI);
}

// Radiance a traced ray brings back from the surface it hit: the cache's entry, or the on-the-spot estimate when the
// hit is inside its voxel's reach or the entry is not trusted yet (only then is the material decoded).
public float3 RadianceFromCacheRay(ByteAddressBuffer lb, GtGeomEntry* geomTable, inout RayQuery<RAY_FLAG_NONE> rq,
                                   float3 origin, float3 dir, inout uint seed)
{
    float3 L;
    if (QueryCacheHit(geomTable, rq, dir, true, L)) return L;
    HitSurface ht = FetchHitSurface(geomTable, rq.CommittedInstanceID(), rq.CommittedPrimitiveIndex(),
                                    rq.CommittedTriangleBarycentrics(), rq.CommittedObjectToWorld3x4(), dir,
                                    origin + dir * rq.CommittedRayT());
    return RadianceOnTheSpot(lb, geomTable, ht, rq.CommittedInstanceID(), dir, seed);
}

// The world ray of cache paths: SOLID like a shadow ray (transmissive and blended surfaces pass light), cutouts
// alpha-tested. The cache therefore never holds glass, and a window passes sky and bounce alike.
public bool TraceCacheRay(GtGeomEntry* geomTable, float3 origin, float3 dir, inout RayQuery<RAY_FLAG_NONE> rq)
{
    RayDesc ray; ray.Origin = origin; ray.TMin = 0.0; ray.Direction = dir; ray.TMax = 1.0e30;
    rq.TraceRayInline(topLevelAS, RAY_FLAG_NONE, GT_VIS_SOLID, ray);
    RtConfirmAlphaCandidates(rq, geomTable);
    return rq.CommittedStatus() != COMMITTED_NOTHING;
}

// Indirect light at a hit: an environment sample plus one BSDF ray, taking the sky on a miss and the cache on a hit.
// Without the cache a hit adds nothing (one-bounce behaviour).
public float3 HitIndirectLighting(ByteAddressBuffer lb, GtGeomEntry* geomTable, float3 x, float3 V, HitSurface hs,
                                  SurfaceBRDF surf, inout uint seed)
{
    LobeProbs lp = ComputeLobeProbs(V, hs, surf);
    float3 Lo = HitEnvLighting(geomTable, x, V, hs, surf, lp, seed);
    float3 dir; float3 tp = float3(1.0); bool transmitted; float pdf;
    if (!SampleBSDF(V, hs, surf, lp, seed, dir, tp, transmitted, pdf) || transmitted) return Lo;
    const float3 origin = HitRayOrigin(x, dot(hs.ng, dir) >= 0.0 ? hs.ng : -hs.ng);
    RayQuery<RAY_FLAG_NONE> rq;
    if (!TraceCacheRay(geomTable, origin, dir, rq))
    {
        // The cache ray passes transmissive surfaces (SOLID mask): the sky arrives through them tinted.
        RtAlphaConfirm alpha; alpha.geomTable = geomTable;
        const float3 T = TransmittanceFromHit(alpha, x, dot(hs.ng, dir) >= 0.0 ? hs.ng : -hs.ng, dir, 1.0e30);
        return Lo + tp * T * SkyRadiance(dir) * EnvMisWeightForBsdf(pdf, dir);
    }
    if (!CacheFlag(CACHE_ON)) return Lo;
    return Lo + tp * RadianceFromCacheRay(lb, geomTable, rq, origin, dir, seed);
}
