// Path-traced reference mode: megakernel. Traces its own jittered primary rays (free
// AA on convergence), then a multi-bounce NEE walk with cosine/GGX-VNDF BSDF sampling, Russian-roulette
// termination, emission + environment-on-miss, progressively accumulated to an fp32 running mean.
// see arch/rendering-pipeline.md
import globals;
import clamp_stats;
import restir_common;       // PCG/luminance + the light model (lights.slang)
import restir_gi_common;    // BranchlessONB + SampleCosHemisphere + GI_PI
import brdf;                // the surface BSDF
import bsdf_sampling;       // lobe selection, mixture pdf, sampler (shared with the hit sky ray)
import material;
import material_bindings_rt; // FetchHitSurface + RtAlphaConfirm (Set 3 material, Set 4 bindless)
import sky;                 // full-resolution environment (Set 0 b7)
import visibility;          // TLAS (Set 0 b6) + the shared shadow-ray entry

[[vk::binding(0, 1)]] ByteAddressBuffer g_Lights;
[[vk::binding(0, 2)]] [[vk::image_format("rgba32f")]] RWTexture2D<float4> u_Accum;   // fp32 progressive mean
[[vk::binding(1, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> u_Color;   // display copy

struct PC
{
    float4x4     invViewProj;
    uint         frameSeed;
    uint         sampleCount;       // paths accumulated BEFORE this frame
    uint         samplesPerFrame;
    uint         maxBounces;
    uint         rrStartDepth;
    uint         reset;             // 1 -> ignore the accumulator this frame
    float        fireflyClamp;      // per-bounce indirect clamp
    float        pad0;
    uint         envReady;          // 1 -> IBL prefiltered env bound
    uint         pad1;
    GtGeomEntry* geomTable;
};
[[vk::push_constant]] PC pc;

// isBackdrop: the primary camera ray escaping (the sky the viewer looks at, skyboxIntensity + the sun disk). Every
// deeper bounce is transport and takes the lighting weight every realtime sky-on-miss uses (sky.slang).
float3 SampleEnv(float3 dir, bool isBackdrop) { return isBackdrop ? SkyBackdrop(dir) : SkyRadiance(dir); }

// Solid-angle pdf with which local-light NEE would have generated a hit on this emitter, seen from
// `dist` away at incidence `cosLight`. power_i = 2*pi*area_i*Lum(Le_i) and pmf_i = power_i/total give
// pdf_area = pmf/area = 2*pi*Lum(Le)/total, so the AREA CANCELS and the pdf follows from the hit's own
// emission plus the stored total, needing no hit->light-index reverse lookup. see LightTypes.h
//
// Returns 0 when no alias table exists, which is also the correct answer for an emitter NEE cannot
// reach: the gatherer drops skinned/deformable meshes and anything under minPowerLum, and BSDF sampling
// is then the only strategy in play, so the on-hit emission must keep full weight.
float EmitterNeePdfSolid(float3 Le, float dist, float cosLight)
{
    float total = LightTotalPower(g_Lights);
    if (total <= 0.0 || cosLight <= 1.0e-6) return 0.0;
    float pdfArea = 2.0 * GI_PI * Luminance(Le) / total;
    return pdfArea * (dist * dist) / cosLight;
}

// Whether a transmissive or blended surface lies between x and a light sample. Shadow rays ignore such surfaces
// (they never block light, the realtime contract), so NEE sees an emitter behind one while a BSDF ray cannot reach
// it directly; NEE then owns that emitter outright (weight 1) and the BSDF side gives it weight 0 (SamplePath).
bool CrossesNonShadowing(float3 x, float3 ng, float3 dir, float tMax)
{
    RayDesc ray; ray.Origin = HitRayOrigin(x, dot(ng, dir) >= 0.0 ? ng : -ng); ray.TMin = 0.0; ray.Direction = dir;
    ray.TMax = tMax;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(topLevelAS, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, GT_VIS_NONSHADOWING, ray);
    while (q.Proceed()) q.CommitNonOpaqueTriangleHit();
    return q.CommittedStatus() != COMMITTED_NOTHING;
}

// NEE over the one light distribution every realtime consumer draws from (lights.slang), plus the deterministic sun,
// through the shared visibility entry from the exact hit. Triangle emitters are reachable by BOTH strategies
// (SamplePath adds s.emission on any hit), so their NEE term carries a power-heuristic weight and the hit side the
// complement. Point, spot and sphere lights and the sun are not geometry no BSDF ray can hit: weight 1.
float3 DirectLighting(float3 x, float3 V, HitSurface s, SurfaceBRDF surf, LobeProbs lp, inout uint seed)
{
    RtAlphaConfirm alpha; alpha.geomTable = pc.geomTable;
    float3 Lo = float3(0.0);
    if (LightAliasCount(g_Lights) > 0u)
    {
        uint lightIndex; uint uvPacked; float invSourcePdf;
        DrawLightCandidate(g_Lights, seed, lightIndex, uvPacked, invSourcePdf);
        LightSample ls = ReSampleLight(g_Lights, lightIndex, uvPacked, x);
        if (dot(s.ns, ls.L) > 0.0 && invSourcePdf > 0.0
            && (!LightCastsShadow(g_Lights, lightIndex)
                || VisibleFromHit(alpha, x, s.ng, ls.L, ShadowTMaxFromHit(LightSampleIsArea(g_Lights, lightIndex), ls.dist))))
        {
            float3 contrib = EvalSurfBRDFTimesNdotL(ls.L, ls.Li, V, surf) * invSourcePdf;
            if ((lightIndex & LIGHT_TYPE_TRI) != 0u)
            {
                // Li already carries cos_light/d^2 and invSourcePdf is area measure, so this draw's solid-angle
                // density is d^2 / (invSourcePdf * cos_light). Weighted against the pdf the BSDF sampler would
                // have had for the same direction.
                TriLightData t  = LoadTriLight(g_Lights, lightIndex & LIGHT_INDEX_MASK);
                float3       nL = normalize(cross(t.e1, t.e2));
                float      cosL = abs(dot(nL, ls.L));
                if (cosL > 1.0e-6 && !CrossesNonShadowing(x, s.ng, ls.L, ShadowTMaxFromHit(true, ls.dist)))
                {
                    float pdfLight = (ls.dist * ls.dist) / (invSourcePdf * cosL);
                    float pdfBsdf  = BsdfPdfReflect(V, ls.L, s, surf, lp);
                    contrib *= MisPowerWeight(pdfLight, pdfBsdf);
                }
            }
            Lo += contrib;
        }
    }
    DirectionalLightData dl = LoadDirLight(g_Lights);
    if (dl.intensity > 0.0)
    {
        float3 Lsun = normalize(-dl.direction);
        if (dot(s.ns, Lsun) > 0.0 && VisibleFromHit(alpha, x, s.ng, Lsun, 1.0e30))
            Lo += EvalSurfBRDFTimesNdotL(Lsun, dl.color * dl.intensity, V, surf);
    }
    return Lo;
}

// One full sample path: jittered primary ray, then a multi-bounce NEE walk (punctual via NEE only,
// emissive via BSDF hit only, environment via miss only; disjoint, so no cross-technique MIS needed).
float3 SamplePath(int2 pixel, int2 size, inout uint seed)
{
    float jx = RandFromSeed(seed); float jy = RandFromSeed(seed);
    float2 uv  = (float2(pixel) + 0.5 + (float2(jx, jy) - 0.5)) / float2(size);
    float2 ndc = uv * 2.0 - 1.0;
    float4 farH = mul(pc.invViewProj, float4(ndc, 1.0, 1.0));
    float3 farP = farH.xyz / farH.w;
    float3 ro   = ubo.cameraPos;
    float3 rd   = normalize(farP - ro);

    float  tMin       = ubo.rtShadowParams.y;
    float3 radiance   = float3(0.0);
    float3 throughput = float3(1.0);
    float3 sigmaA     = float3(0.0);   // absorption of the medium the ray is currently inside
    float3 sigmaS     = float3(0.0);   // scattering coefficient (subsurface only; glass keeps this 0 = absorb-only)
    bool   inMedium   = false;         // single-medium tracking (no nesting); toggled on refraction enter/exit
    bool   specularPath = true;        // every bounce so far was the glass lobe -> keep env-through-glass sharp
    // Solid-angle pdf of the BSDF sample that produced the CURRENT ray, for MIS against light
    // sampling at the emitter this ray may hit. The camera ray is not a BSDF sample and no light
    // strategy competes for it, so bounce 0 keeps full weight (flagged by the < 0 sentinel).
    float  pdfBsdfPrev = -1.0;
    // The current ray left the previous vertex through a refraction, or skipped a blended surface on its way: an
    // emitter it reaches is NEE's alone (see CrossesNonShadowing).
    bool   crossedNonShadowing = false;

    for (uint bounce = 0u; bounce < pc.maxBounces; ++bounce)
    {
        RayDesc ray; ray.Origin = ro; ray.TMin = tMin; ray.Direction = rd; ray.TMax = 1.0e30;
        RayQuery<RAY_FLAG_NONE> rq;
        rq.TraceRayInline(topLevelAS, RAY_FLAG_NONE, GT_VIS_ALL, ray);
        // The RtConfirmAlphaCandidates loop, also noting the nearest blended surface the ray passed through.
        float tSkippedBlend = 1.0e30;
        while (rq.Proceed())
        {
            if (rq.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
            if (CandidatePasses(pc.geomTable, rq.CandidateInstanceID(), rq.CandidatePrimitiveIndex(),
                                rq.CandidateTriangleBarycentrics(), rq.CandidateObjectToWorld3x4(),
                                rq.WorldRayOrigin(), rq.WorldRayDirection(), rq.CandidateTriangleRayT()))
                rq.CommitNonOpaqueTriangleHit();
            else if (CandidateIsBlended(pc.geomTable, rq.CandidateInstanceID()))
                tSkippedBlend = min(tSkippedBlend, rq.CandidateTriangleRayT());
        }
        const float tCommitted = (rq.CommittedStatus() == COMMITTED_NOTHING) ? 1.0e30 : rq.CommittedRayT();
        crossedNonShadowing = crossedNonShadowing || tSkippedBlend < tCommitted;

        // Subsurface scattering medium: sample a free-flight collision before the boundary. A collision is an
        // interior scatter event (no surface interaction); reaching the boundary is an exit (the normal hit
        // below). invariant: sigmaS == 0 (every non-SSS path) skips this whole block, so the RNG stream stays
        // bit-identical. Scalar hero extinction + per-channel scatter albedo (spectral MIS is a follow-up).
        if (inMedium && (sigmaS.r + sigmaS.g + sigmaS.b) > 0.0)
        {
            bool   ssMiss = (rq.CommittedStatus() == COMMITTED_NOTHING);
            float  tB     = ssMiss ? 1.0e30 : rq.CommittedRayT();
            float3 sigT   = sigmaS + sigmaA;
            float  sigTh  = (sigT.r + sigT.g + sigT.b) * (1.0 / 3.0);   // mean hero extinction for the free-flight
            float  ts     = -log(max(1.0 - RandFromSeed(seed), 1.0e-6)) / max(sigTh, 1.0e-6);
            if (ts < tB)
            {
                ro         = ro + rd * ts;                             // advance to the collision, stay inside
                throughput *= sigmaS / max(sigT, float3(1.0e-6));      // per-channel single-scatter albedo (absorbs 1-alpha)
                float u1 = RandFromSeed(seed), u2 = RandFromSeed(seed);
                float z  = 1.0 - 2.0 * u1, rr = sqrt(max(0.0, 1.0 - z * z)), ph = 6.2831853 * u2;
                rd = float3(rr * cos(ph), rr * sin(ph), z);            // isotropic phase (Henyey-Greenstein g = 0)
                float pr = clamp(max(throughput.r, max(throughput.g, throughput.b)), 0.02, 1.0);
                if (RandFromSeed(seed) > pr) break;                    // absorbed: a dark medium terminates the walk
                throughput /= pr;
                continue;                                              // next step of the walk, still inMedium
            }
            // no collision before the boundary -> the ray exits at the surface (handled as the normal hit below)
        }

        if (rq.CommittedStatus() == COMMITTED_NOTHING)
        {
            // Firefly-clamp INDIRECT env hits, same as the hit path below: a sharp lobe (clear-coat / smooth
            // spec) mirroring a bright env light is high-variance and blows out at the grazing Fresnel rim.
            // The primary camera ray missing (bounce 0 = the sky background) stays unbiased.
            float3 envContrib = throughput * SampleEnv(rd, bounce == 0u);
            // fireflyClamp <= 0 is the UNBIASED reference mode: no clamping at all. Guarded explicitly
            // because `lum > 0` would otherwise scale every sample to zero.
            if (bounce > 0u && !specularPath)   // a glass-only path keeps the refracted env sharp
                envContrib = ClampAndReport(CLAMP_PT, envContrib, Luminance(envContrib), pc.fireflyClamp);
            radiance += envContrib;
            break;
        }

        float  t = rq.CommittedRayT();
        // Beer-Lambert for the absorbing glass medium only; the SSS medium's absorption is folded into the
        // collision walk's per-channel scatter albedo above, so it must not be double-applied here.
        if (inMedium && (sigmaS.r + sigmaS.g + sigmaS.b) <= 0.0) throughput *= exp(-sigmaA * t);
        float3 x = ro + rd * t;
        HitSurface s = FetchHitSurface(pc.geomTable, rq.CommittedInstanceID(), rq.CommittedPrimitiveIndex(),
                                       rq.CommittedTriangleBarycentrics(), rq.CommittedObjectToWorld3x4(), rd, x);

        float3 V = -rd;
        // Shared BRDF surface (base + clear-coat + anisotropy) from the hit; bitangent from tangent x tSign.
        SurfaceBRDF surf = MakeSurfaceBRDF(s.ns, s.T, cross(s.ns, s.T) * s.tSign, s.hasTangent, V,
                                           s.baseColor, s.metalness, s.roughness, s.specular,
                                           s.clearcoat, s.clearcoatRoughness, s.anisotropy, s.anisotropyRotation,
                                           s.transmission, s.ior, s.frontFace, s.sheenColor, s.sheenRoughness,
                                           s.subsurfaceColor, s.subsurfaceRadius, s.subsurfaceThickness);
        // On-hit emission. Weighted only when BOTH strategies could have produced this vertex: the ray
        // came from a BSDF sample (bounce > 0) AND the emitter is in the alias table NEE draws from.
        // EmitterNeePdfSolid returns 0 for emitters NEE cannot reach, which collapses the weight to 1.
        float3 emitted = s.emission;
        if (bounce > 0u && any(s.emission > 0.0) && GtIsEmissiveLight(pc.geomTable[rq.CommittedInstanceID()]))
        {
            float cosL     = abs(dot(s.ng, -rd));
            float pdfLight = EmitterNeePdfSolid(s.emission, t, cosL);
            if (crossedNonShadowing && pdfLight > 0.0) emitted = float3(0.0);
            else if (pdfBsdfPrev > 0.0)                 emitted *= MisPowerWeight(pdfBsdfPrev, pdfLight);
        }

        LobeProbs lp = ComputeLobeProbs(V, s, surf);
        // Subsurface: the random walk carries the diffuse light, so the surface evaluates neither the Lambert slot
        // nor the local SSS approximation (lp keeps the walk's entry weight).
        if (lp.sssActive) { surf.diffuseW = 0.0; surf.localSss = false; }
        float3 contrib = throughput * (emitted + DirectLighting(x, V, s, surf, lp, seed));
        // Firefly clamp INDIRECT contributions only (primary direct/emission stays unbiased).
        if (bounce > 0u)   // fireflyClamp <= 0 = unbiased reference: ClampAndReport only counts
            contrib = ClampAndReport(CLAMP_PT, contrib, Luminance(contrib), pc.fireflyClamp);
        radiance += contrib;
        specularPath = specularPath && (surf.transmission > 0.0);   // a non-glass hit ends the sharp-env exemption

        float3 newDir;
        bool   transmitted;
        float  pdfThis;
        if (!SampleBSDF(V, s, surf, lp, seed, newDir, throughput, transmitted, pdfThis)) break;
        // A transmitted/SSS direction leaves the reflection hemisphere BsdfPdfReflect prices, so it
        // cannot be MIS-paired with a light sample; fall back to full weight on the next hit.
        pdfBsdfPrev = transmitted ? -1.0 : pdfThis;
        crossedNonShadowing = transmitted && !lp.sssActive;   // a refraction; a subsurface walk is not a light path

        // Medium transition: refracting through the outward (front) side enters the medium, through the back
        // exits to air. Assignment (not toggle) self-heals open-mesh leaks; TIR keeps transmitted=false so the
        // internally-reflected ray stays inside and keeps absorbing. No nested media (single bool).
        if (transmitted)
        {
            inMedium = s.frontFace;
            if (max(surf.subsurfaceColor.r, max(surf.subsurfaceColor.g, surf.subsurfaceColor.b)) > 0.0)
            {
                // Subsurface entry seeds the scattering medium (Chiang albedo -> sigma); the back-face exit
                // clears it. sigmaS > 0 is what routes the medium block above into the scatter walk.
                SssSigma sg = SssAlbedoToSigma(surf.subsurfaceColor, surf.subsurfaceRadius);
                sigmaS = inMedium ? sg.sigmaS : float3(0.0);
                sigmaA = inMedium ? sg.sigmaA : float3(0.0);
            }
            else
            {
                sigmaS = float3(0.0);
                sigmaA = (inMedium && s.attenuationDistance > 0.0)
                       ? -log(max(s.attenuationColor, float3(1.0e-5))) / s.attenuationDistance
                       : float3(0.0);
            }
        }

        // Russian roulette after a few guaranteed bounces; /survival keeps the estimator unbiased.
        if (bounce >= pc.rrStartDepth)
        {
            float p = clamp(max(throughput.r, max(throughput.g, throughput.b)), 0.05, 1.0);
            if (RandFromSeed(seed) > p) break;
            throughput /= p;
        }

        // Continue from the exact hit, offset to the side the new ray travels into (transmission: the far side).
        ro   = HitRayOrigin(x, dot(s.ng, newDir) >= 0.0 ? s.ng : -s.ng);
        rd   = newDir;
        tMin = 0.0;
    }
    return radiance;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    int2 pixel = int2(tid.xy);
    int2 size  = int2(ubo.viewportSize);
    if (pixel.x >= size.x || pixel.y >= size.y) return;
    uint flatIdx = uint(pixel.y) * uint(size.x) + uint(pixel.x);

    uint seed = PcgHash(flatIdx ^ (pc.frameSeed * 2654435761u));
    uint spp  = max(pc.samplesPerFrame, 1u);

    float3 sum = float3(0.0);
    for (uint i = 0u; i < spp; ++i)
        sum += SamplePath(pixel, size, seed);

    // Unbiased running mean. Reset / first frame: this frame seeds; else blend by accumulated count.
    float3 result;
    if (pc.reset != 0u || pc.sampleCount == 0u)
    {
        result = sum / float(spp);
    }
    else
    {
        float3 old = u_Accum[uint2(pixel)].rgb;
        float  n   = float(pc.sampleCount);
        result = (old * n + sum) / (n + float(spp));
    }
    u_Accum[uint2(pixel)] = float4(result, 0.0);
    u_Color[uint2(pixel)] = float4(result, 1.0);
}
