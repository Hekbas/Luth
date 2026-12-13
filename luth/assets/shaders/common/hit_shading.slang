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
__exported import bsdf_sampling;   // HitSurfaceBRDF for the passes that shade through this module
import sky;
import visibility;
import radiance_cache;
import env_sampling;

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
                     ? TransmittanceToLightFromHit(alpha, x, hs.ng, ls.L, ls.dist, LightSampleIsArea(lb, lightIndex))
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
                     ? TransmittanceToLightFromHit(alpha, x, n, ls.L, ls.dist, LightSampleIsArea(lb, lightIndex))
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

// The glass a cache ray passed up to its hit, or to the sky. Whatever a cache ray brings back takes
// this factor, as shadow rays do (IrradianceOneRay leaves it out on a hit, for cost); without it coloured glass tints the
// direct light alone.
public float3 CacheRayTint(GtGeomEntry* geomTable, inout RayQuery<RAY_FLAG_NONE> rq, float3 origin, float3 dir)
{
    if (ubo.rtShadowParams.w < 0.5) return float3(1.0);
    RtAlphaConfirm alpha; alpha.geomTable = geomTable;
    return GlassTransmittance(alpha, origin, dir, rq.CommittedStatus() == COMMITTED_NOTHING ? 1.0e30 : rq.CommittedRayT());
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
    const float3 origin = HitRayOrigin(x, n);
    RayQuery<RAY_FLAG_NONE> rq;
    if (!TraceCacheRay(geomTable, origin, d, rq))
        return HIT_PI * SkyRadiance(d) * CacheRayTint(geomTable, rq, origin, d) * EnvMisWeightForCosine(d, dot(n, d));
    float3 L;
    return QueryCacheHit(geomTable, rq, d, false, L) ? HIT_PI * L : float3(0.0);   // a hit's glass tint left out: 1 ms on Bistro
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

// Follow a path that refracted into closed glass at hs until it leaves, choosing reflection or refraction at each face by
// its Fresnel: a straight crossing would pass the light that the side walls of a block reflect totally. Faces are smooth
// on the way out (the entry already spread the path). On return origin and dir are the ray that continues outside, or the
// one that reaches a solid inside the glass; tp holds the absorption and the exit's tint.
// Other glass inside this one is passed untinted. invariant: a path still inside after the last leg leaves whole.
void WalkClosedGlass(GtGeomEntry* geomTable, HitSurface hs, SurfaceBRDF surf, inout float3 origin, inout float3 dir,
                     inout float3 tp, inout uint seed)
{
    const float3 sigma = AttenuationSigma(hs.attenuationColor, hs.attenuationDistance);
    const float  ior   = max(hs.ior, 1.0);
    const uint   kLegs = 6u;
    RtAlphaConfirm alpha; alpha.geomTable = geomTable;
    uint nested = 0u;   // closed glass entered inside this one: its faces are passed, not taken for the exit
    [loop] for (uint leg = 0u; leg < kLegs; ++leg)
    {
        RayDesc ray; ray.Origin = origin; ray.TMin = 0.0; ray.Direction = dir; ray.TMax = 1.0e30;
        RayQuery<RAY_FLAG_NONE> rq;
        rq.TraceRayInline(topLevelAS, RAY_FLAG_NONE, GT_VIS_ALL, ray);
        RtConfirmAlphaCandidates(rq, geomTable);
        if (rq.CommittedStatus() == COMMITTED_NOTHING) return;   // an open mesh: nothing to absorb over
        tp *= exp(-sigma * rq.CommittedRayT());
        const GPUMaterialData m = alpha.MaterialAt(geomTable[rq.CommittedInstanceID()].materialSlot);
        if (m.transmission <= 0.0 && (m.flags & FLAG_ALPHA_BLEND) == 0u) return;   // a solid: the cache ray meets it again

        const HitGeometry g = GatherHitGeometry(geomTable, rq.CommittedInstanceID(), rq.CommittedPrimitiveIndex(),
                                                rq.CommittedTriangleBarycentrics(), rq.CommittedObjectToWorld3x4(), dir);
        const float cosI = dot(dir, g.ns);   // g.ns points out of its mesh
        const bool sheet = m.transmission <= 0.0 || (m.flags & FLAG_THIN_WALLED) != 0u;   // a decal or a pane
        if (sheet || cosI <= 0.0 || nested > 0u)
        {
            if (!sheet) nested = (cosI <= 0.0) ? nested + 1u : nested - 1u;
            origin = HitRayOrigin(g.pos, -g.ng);
            continue;
        }
        if (leg + 1u < kLegs && RandFromSeed(seed) < F_Dielectric(cosI, ior))
        {
            dir    = reflect(dir, g.ns);
            origin = HitRayOrigin(g.pos, g.ng);   // g.ng faces the ray, so it points into the glass
            continue;
        }
        const float3 d = refract(dir, -g.ns, ior);
        if (dot(d, d) > 0.0) dir = d;
        origin = HitRayOrigin(g.pos, dot(g.ng, dir) >= 0.0 ? g.ng : -g.ng);
        tp *= GlassInterfaceTint(hs.baseColor) * (surf.transmission * (1.0 - surf.metallic) * surf.baseScale);
        return;
    }
}

// Indirect light at a hit: an environment sample plus one BSDF ray, taking the sky on a miss and the cache on a hit.
// Without the cache a hit adds nothing (one-bounce behaviour). throughGlass: a BSDF ray that enters or crosses glass goes
// on to what lies behind it, and a bounce takes the tint of glass on its way; false for the reflection pass, which traces
// the view behind the glass itself and leaves that second-bounce tint out (2 ms on Bistro at 1080p).
public float3 HitIndirectLighting(ByteAddressBuffer lb, GtGeomEntry* geomTable, float3 x, float3 V, HitSurface hs,
                                  SurfaceBRDF surf, bool throughGlass, inout uint seed)
{
    LobeProbs lp = ComputeLobeProbs(V, hs, surf);
    float3 Lo = HitEnvLighting(geomTable, x, V, hs, surf, lp, seed);
    float3 dir; float3 tp = float3(1.0); bool transmitted; float pdf;
    if (!SampleBSDF(V, hs, surf, lp, seed, dir, tp, transmitted, pdf)) return Lo;
    if (transmitted && (!throughGlass || lp.sssActive)) return Lo;
    float3 origin = HitRayOrigin(x, dot(hs.ng, dir) >= 0.0 ? hs.ng : -hs.ng);
    if (transmitted && !surf.thinSheet && hs.frontFace) WalkClosedGlass(geomTable, hs, surf, origin, dir, tp, seed);
    RayQuery<RAY_FLAG_NONE> rq;
    const bool hit = TraceCacheRay(geomTable, origin, dir, rq);
    if (hit && !CacheFlag(CACHE_ON)) return Lo;
    if (!hit || throughGlass) tp *= CacheRayTint(geomTable, rq, origin, dir);
    // A crossing has no light-sampling partner: full weight.
    if (!hit) return Lo + tp * SkyRadiance(dir) * (transmitted ? 1.0 : EnvMisWeightForBsdf(pdf, dir));
    return Lo + tp * RadianceFromCacheRay(lb, geomTable, rq, origin, dir, seed);
}
