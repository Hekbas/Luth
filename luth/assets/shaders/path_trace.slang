// Path-traced reference mode: megakernel. Traces its own jittered primary rays (free
// AA on convergence), then a multi-bounce NEE walk with cosine/GGX-VNDF BSDF sampling, Russian-roulette
// termination, emission + environment-on-miss, progressively accumulated to an fp32 running mean.
// see arch/rendering-pipeline.md
import globals;
import clamp_stats;
import restir_common;       // light structs + PCG/luminance + PointLightRadiance
import restir_gi_common;    // BranchlessONB + SampleCosHemisphere + GI_PI
import brdf;                // Cook-Torrance + GGX-VNDF sampling + lobe pdfs
import material;
import material_bindings_rt; // FetchHitSurface + RtConfirmAlphaCandidates (Set 3 material, Set 4 bindless)

[[vk::binding(7, 0)]] SamplerCube u_EnvironmentMap;   // full-resolution sky radiance (not the 128 px prefilter)
[[vk::binding(6, 0)]] RaytracingAccelerationStructure topLevelAS;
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

// LightBuffer header = DirectionalLightData(32) + count(4) + pad[3](12); points[] (32 B each) at offset 48.
DirectionalLightData LoadDirLight()
{
    DirectionalLightData d;
    d.direction = asfloat(g_Lights.Load3(0));
    d.intensity = asfloat(g_Lights.Load(12));
    d.color     = asfloat(g_Lights.Load3(16));
    d._pad      = 0.0;
    return d;
}

// isBackdrop: the primary camera ray escaping, i.e. the sky the viewer looks at, which is what
// skyboxIntensity weights. Every deeper bounce is TRANSPORT and takes iblIntensity, the environment
// LIGHTING weight -- the same scalar ReSTIR GI's sky-on-miss uses, so the realtime path and this
// reference agree on how bright the environment is. Conflating the two made the oracle disagree with
// the renderer by whatever ratio the user had set between them. see ViewRenderSettings.h
float3 SampleEnv(float3 dir, bool isBackdrop)
{
    if (pc.envReady == 0u) return float3(0.0);
    const float weight = isBackdrop ? ubo.skyboxIntensity : ubo.iblIntensity;
    // The sun disk only for the camera ray: every deeper vertex meets the sun through NEE (delta light).
    return u_EnvironmentMap.SampleLevel(SkyDir(dir), 0.0).rgb * weight + (isBackdrop ? SunDisk(dir) : float3(0.0));
}

// Shadow ray: true iff `dir` is unoccluded from x up to maxDist (Wächter-Binder geometric-normal offset).
bool Visible(float3 x, float3 offsetN, float3 dir, float maxDist)
{
    float  sMin  = ubo.rtShadowParams.y;
    float3 sOrig = x + offsetN * (ubo.rtShadowParams.z * 0.5) + dir * sMin;
    RayDesc ray; ray.Origin = sOrig; ray.TMin = sMin; ray.Direction = dir; ray.TMax = max(maxDist, sMin);
    RayQuery<RAY_FLAG_NONE> sq;
    sq.TraceRayInline(topLevelAS, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, GT_VIS_SOLID, ray);
    RtConfirmAlphaCandidates(sq, pc.geomTable);
    return sq.CommittedStatus() == COMMITTED_NOTHING;
}

// Full-BRDF NEE at (x, surface s) with view dir V. One random point light (x count undoes the 1/count
// pick pdf) + deterministic sun, each shadow-rayed.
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

// Local-light NEE over the unified [points | tris] alias table -- the same seam ReSTIR GI and RT
// reflections draw from -- plus the deterministic sun. This replaced a uniform point-light pick: the
// emissive triangles the v3.10.0 arc added were never sampled here, so an emissive-lit scene converged
// only by brute-force BSDF hits, which is both noisy and clamped dark.
//
// Triangle emitters are reachable by BOTH strategies (SamplePath adds s.emission on any hit), so their
// NEE term carries a power-heuristic weight and the hit side carries the complement. Point lights and
// the sun are delta lights no BSDF sample can ever hit, so they stay at weight 1.
float3 DirectLighting(float3 x, float3 V, HitSurface s, SurfaceBRDF surf, LobeProbs lp, inout uint seed)
{
    float3 Lo = float3(0.0);
    if (LightPointCount(g_Lights) + LightTriCount(g_Lights) > 0u)
    {
        uint lightIndex; uint uvPacked; float invSourcePdf;
        DrawLightCandidate(g_Lights, seed, lightIndex, uvPacked, invSourcePdf);
        LightSample ls = ReSampleLight(g_Lights, lightIndex, uvPacked, x);
        if (dot(s.ns, ls.L) > 0.0 && invSourcePdf > 0.0
            && Visible(x, s.ng, ls.L, ls.dist - 2.0 * ubo.rtShadowParams.y))
        {
            float3 contrib = EvalSurfBRDFTimesNdotL(ls.L, ls.Li, V, surf) * invSourcePdf;
            if ((lightIndex & LIGHT_TYPE_TRI) != 0u)
            {
                // Li already carries cos_light/d^2 and invSourcePdf is area measure, so this draw's
                // solid-angle density is d^2 / (invSourcePdf * cos_light). Weighted against the pdf the
                // BSDF sampler would have had for the same direction.
                TriLight t   = LoadTriL(g_Lights, lightIndex & LIGHT_INDEX_MASK);
                float3   nL  = normalize(cross(t.e1, t.e2));
                float    cosL = abs(dot(nL, ls.L));
                if (cosL > 1.0e-6)
                {
                    float pdfLight = (ls.dist * ls.dist) / (invSourcePdf * cosL);
                    float pdfBsdf  = BsdfPdfReflect(V, ls.L, s, surf, lp);
                    contrib *= MisPowerWeight(pdfLight, pdfBsdf);
                }
            }
            Lo += contrib;
        }
    }
    DirectionalLightData dl = LoadDirLight();
    if (dl.intensity > 0.0)
    {
        float3 Lsun = normalize(-dl.direction);
        if (dot(s.ns, Lsun) > 0.0 && Visible(x, s.ng, Lsun, 1.0e30))
            Lo += EvalSurfBRDFTimesNdotL(Lsun, dl.color * dl.intensity, V, surf);
    }
    return Lo;
}

// BSDF importance sampling: pick clear-coat / (anisotropic) base-specular / dielectric-glass / diffuse lobe,
// sample it, weight by one-sample mixture MIS. Returns the next direction + whether it transmitted; multiplies
// `tp` by f*cos/pdf. The glass lobe carves probability from the diffuse side and does its Fresnel reflect/refract
// split by renormalizing the lobe-select draw, so it stays exactly 3 RandFromSeed draws for every material.
// invariant: at clearcoat==0 && anisotropy==0 && transmission==0 the lobe count, branch order, and draw
// consumption match the legacy diffuse/spec split exactly (pTrans folds to +0.0), so legacy paths are bit-identical.
// Lobe-selection probabilities plus the two derived constants the pdf needs. Consumes NO randomness, so
// lifting it out of SampleBSDF leaves that function's RNG draw order (and the bit-identical legacy stream
// invariant below) untouched, while letting BsdfPdfReflect price a direction the sampler did not choose.
struct LobeProbs
{
    float pCoat, pSpec, pTrans, pDiff;
    float ccR;
    bool  anisoActive, sssActive;
};

LobeProbs ComputeLobeProbs(float3 V, HitSurface s, SurfaceBRDF surf)
{
    LobeProbs lp;
    lp.anisoActive = abs(surf.anisotropy) > 1.0e-3;
    float3 F0    = lerp(float3(surf.dielectricF0), s.baseColor, s.metalness);
    float  wDiff = Luminance((1.0 - s.metalness) * s.baseColor);
    float  wSpec = Luminance(F0);
    float  NoV   = max(dot(s.ns, V), 1.0e-4);
    float  wCoat = s.clearcoat * (0.04 + 0.96 * pow(1.0 - NoV, 5.0));
    float  sheenW = max(surf.sheenColor.r, max(surf.sheenColor.g, surf.sheenColor.b));
    float  wSheen = (sheenW > 0.0) ? Luminance(surf.sheenColor * E_Sheen(NoV, surf.sheenRoughness)) : 0.0;
    lp.sssActive = max(surf.subsurfaceColor.r, max(surf.subsurfaceColor.g, surf.subsurfaceColor.b)) > 0.0;
    lp.pCoat = (s.clearcoat > 0.0) ? clamp(wCoat / max(wDiff + wSheen + wSpec + wCoat, 1.0e-4), 0.0, 0.5) : 0.0;
    float  pSpecCond = clamp(wSpec / max(wDiff + wSheen + wSpec, 1.0e-4), 0.1, 0.9);
    lp.pSpec  = (1.0 - lp.pCoat) * pSpecCond;
    float  pDiffT = (1.0 - lp.pCoat) * (1.0 - pSpecCond);
    float  tw     = surf.transmission * (1.0 - s.metalness);
    lp.pTrans = pDiffT * tw;
    lp.pDiff  = pDiffT * (1.0 - tw);
    lp.ccR    = clamp(s.clearcoatRoughness, 0.04, 1.0);
    return lp;
}

// Reflection-side one-sample mixture pdf at an ARBITRARY L (solid-angle measure). Mirrors the sum
// SampleBSDF divides by, so an NEE direction and a BSDF-sampled direction are priced identically --
// the precondition for MIS weights that sum to 1.
float BsdfPdfReflect(float3 V, float3 L, HitSurface s, SurfaceBRDF surf, LobeProbs lp)
{
    if (dot(s.ns, L) <= 0.0) return 0.0;
    float pdfSpec;
    if (lp.anisoActive)
    {
        float a  = s.roughness * s.roughness;
        float at = clamp(a * (1.0 + surf.anisotropy), 1.6e-3, 1.0);
        float ab = clamp(a * (1.0 - surf.anisotropy), 1.6e-3, 1.0);
        float3 Vt = float3(dot(V, surf.T), dot(V, surf.B), dot(V, s.ns));
        float3 Lt = float3(dot(L, surf.T), dot(L, surf.B), dot(L, s.ns));
        pdfSpec = PdfSpecAnisoTS(Vt, Lt, at, ab);
    }
    else
        pdfSpec = PdfSpec(s.ns, V, L, s.roughness);

    float pdf = lp.pCoat * PdfSpec(s.ns, V, L, lp.ccR)
              + lp.pSpec * pdfSpec
              + lp.pDiff * PdfDiffuse(s.ns, L);
    if (lp.pTrans > 0.0)
    {
        float3 Hh = normalize(V + L);
        pdf += lp.pTrans * F_Dielectric(dot(V, Hh), surf.relEta) * PdfSpec(s.ns, V, L, surf.roughness);
    }
    return pdf;
}

// Power heuristic (beta = 2), Veach. Guards the all-zero case so a degenerate pair weights to 1 on the
// strategy that actually produced the sample rather than returning NaN.
float MisPowerWeight(float pdfThis, float pdfOther)
{
    float a = pdfThis * pdfThis;
    float b = pdfOther * pdfOther;
    return (a + b > 0.0) ? (a / (a + b)) : 1.0;
}

bool SampleBSDF(float3 V, HitSurface s, SurfaceBRDF surf, inout uint seed, out float3 newDir, inout float3 tp, out bool transmitted, out float outPdf)
{
    transmitted = false;
    outPdf = 0.0;
    bool   anisoActive = abs(surf.anisotropy) > 1.0e-3;
    float3 F0    = lerp(float3(surf.dielectricF0), s.baseColor, s.metalness);
    float  wDiff = Luminance((1.0 - s.metalness) * s.baseColor);
    float  wSpec = Luminance(F0);
    float  NoV   = max(dot(s.ns, V), 1.0e-4);
    float  wCoat = s.clearcoat * (0.04 + 0.96 * pow(1.0 - NoV, 5.0));
    // Sheen rides the cosine lobe (hemisphere support, f/pdf bounded by the V_Charlie clamp): no lobe of
    // its own, no RNG draw; it only biases SELECTION toward the diffuse side where sheen is bright.
    // invariant: at sheenColor == 0, wSheen == +0.0 keeps every probability below bit-identical to the
    // legacy stream (x + (+0.0) == x for x >= +0.0; no draw added or moved).
    float  sheenW = max(surf.sheenColor.r, max(surf.sheenColor.g, surf.sheenColor.b));
    float  wSheen = (sheenW > 0.0) ? Luminance(surf.sheenColor * E_Sheen(NoV, surf.sheenRoughness)) : 0.0;
    // Subsurface re-routes the diffuse lobe into an interior random walk; it adds no lobe and no selection
    // bias, so at subsurfaceColor == 0 the whole block below is bit-identical (sssActive false).
    bool   sssActive = max(surf.subsurfaceColor.r, max(surf.subsurfaceColor.g, surf.subsurfaceColor.b)) > 0.0;
    float  pCoat = (s.clearcoat > 0.0) ? clamp(wCoat / max(wDiff + wSheen + wSpec + wCoat, 1.0e-4), 0.0, 0.5) : 0.0;
    // One-sample MIS is unbiased for any p in (0,1); the [0.1,0.9] clamp trades variance to never starve
    // the rare-but-bright specular highlight (or a metal's diffuse 10%). Base split is scaled by (1-pCoat).
    float  pSpecCond = clamp(wSpec / max(wDiff + wSheen + wSpec, 1.0e-4), 0.1, 0.9);
    float  pSpec  = (1.0 - pCoat) * pSpecCond;
    float  pDiffT = (1.0 - pCoat) * (1.0 - pSpecCond);   // legacy diffuse-side total; the glass lobe carves from it
    // Transmission carves the diffuse-side probability. invariant: at tw==0, pTrans = pDiffT*0.0 = +0.0 (the glass
    // branch is unreachable) and pDiff = pDiffT*1.0 = pDiffT bit-for-bit, so the legacy stream stays unchanged.
    float  tw     = surf.transmission * (1.0 - s.metalness);
    float  pTrans = pDiffT * tw;
    float  pDiff  = pDiffT * (1.0 - tw);
    float  ccR   = clamp(s.clearcoatRoughness, 0.04, 1.0);
    float  ccA   = ccR * ccR;

    // Isotropic frame for the coat + isotropic base (keeps the aniso==0 && coat==0 stream bit-identical);
    // the anisotropic base samples in the rotated hit tangent frame instead.
    float3 t, bt; BranchlessONB(s.ns, t, bt);
    float  u  = RandFromSeed(seed);
    float  ua = RandFromSeed(seed);
    float  ub = RandFromSeed(seed);
    if (u < pCoat)
    {
        float3 Vt = float3(dot(V, t), dot(V, bt), dot(V, s.ns));
        float3 Ht = SampleGGXVNDF(Vt, ccA, ua, ub);
        newDir    = reflect(-V, Ht.x * t + Ht.y * bt + Ht.z * s.ns);
    }
    else if (u < pCoat + pSpec)
    {
        if (anisoActive)
        {
            float a  = s.roughness * s.roughness;
            float at = clamp(a * (1.0 + surf.anisotropy), 1.6e-3, 1.0);
            float ab = clamp(a * (1.0 - surf.anisotropy), 1.6e-3, 1.0);
            float3 Vt = float3(dot(V, surf.T), dot(V, surf.B), dot(V, s.ns));
            float3 Ht = SampleGGXVNDFAniso(Vt, at, ab, ua, ub);
            newDir    = reflect(-V, Ht.x * surf.T + Ht.y * surf.B + Ht.z * s.ns);
        }
        else
        {
            float3 Vt = float3(dot(V, t), dot(V, bt), dot(V, s.ns));
            float3 Ht = SampleGGXVNDF(Vt, s.roughness * s.roughness, ua, ub);
            newDir    = reflect(-V, Ht.x * t + Ht.y * bt + Ht.z * s.ns);
        }
    }
    else if (u < pCoat + pSpec + pTrans)
    {
        // Dielectric interface: sample a VNDF half-vector (isotropic glass lobe), then a Fresnel-weighted
        // reflect/refract split reusing the lobe-select u renormalized over this branch (no extra RNG draw).
        float3 Vt = float3(dot(V, t), dot(V, bt), dot(V, s.ns));
        float3 Ht = SampleGGXVNDF(Vt, surf.roughness * surf.roughness, ua, ub);
        float3 H  = Ht.x * t + Ht.y * bt + Ht.z * s.ns;
        float  Fr = F_Dielectric(dot(V, H), surf.relEta);        // == 1 under total internal reflection
        float  ur = (u - (pCoat + pSpec)) / max(pTrans, 1.0e-8);
        if (ur < Fr) newDir = reflect(-V, H);
        else       { newDir = refract(-V, H, surf.relEta); transmitted = true; }
    }
    else
    {
        float pdfIgnore;
        // Subsurface: the diffuse transport is a random walk through the interior (SamplePath medium loop);
        // enter/exit by a cosine transmit to the far side of the interface (-ns). Else a Lambert bounce.
        newDir = SampleCosHemisphere(sssActive ? -s.ns : s.ns, float2(ua, ub), pdfIgnore);
        if (sssActive) transmitted = true;
    }

    float NdotL = dot(s.ns, newDir);
    // Subsurface diffuse transmit (unit-albedo cosine into the interior): the colour comes from the interior
    // random walk, so f/pdf reduces to 1/pDiff. Bypasses the glass reflect/refract accounting below.
    if (sssActive && transmitted) { tp *= 1.0 / max(pDiff, 1.0e-4); outPdf = pDiff; return true; }
    if (!transmitted && NdotL <= 0.0) return false;   // reflection below the surface: terminate
    if ( transmitted && NdotL >= 0.0) return false;   // refraction must cross to the far side

    float3 fCos;
    float  pdf;
    if (transmitted)
    {
        fCos = EvalGlassBTDFTimesNdotL(newDir, V, surf);
        float3 h  = GlassHalfVector(V, newDir, surf.relEta, s.ns);
        float  Fr = F_Dielectric(dot(V, h), surf.relEta);
        pdf = pTrans * (1.0 - Fr) * PdfGlassBTDF(s.ns, V, newDir, surf.roughness, surf.relEta);
    }
    else
    {
        fCos = EvalSurfBRDFTimesNdotL(newDir, float3(1.0), V, surf);
        float pdfSpec;
        if (anisoActive)
        {
            float a  = s.roughness * s.roughness;
            float at = clamp(a * (1.0 + surf.anisotropy), 1.6e-3, 1.0);
            float ab = clamp(a * (1.0 - surf.anisotropy), 1.6e-3, 1.0);
            float3 Vt = float3(dot(V, surf.T), dot(V, surf.B), dot(V, s.ns));
            float3 Lt = float3(dot(newDir, surf.T), dot(newDir, surf.B), dot(newDir, s.ns));
            pdfSpec = PdfSpecAnisoTS(Vt, Lt, at, ab);
        }
        else
            pdfSpec = PdfSpec(s.ns, V, newDir, s.roughness);

        pdf = pCoat * PdfSpec(s.ns, V, newDir, ccR)
            + pSpec * pdfSpec
            + pDiff * PdfDiffuse(s.ns, newDir);
        // The glass lobe also generates reflections; fold its reflection density into the MIS sum so mixed
        // glass reflection is unbiased. At pTrans==0 this adds +0.0 (legacy value + stream untouched).
        if (pTrans > 0.0)
        {
            float3 Hh = normalize(V + newDir);
            pdf += pTrans * F_Dielectric(dot(V, Hh), surf.relEta) * PdfSpec(s.ns, V, newDir, surf.roughness);
        }
    }
    if (pdf <= 0.0) return false;
    tp *= fCos / pdf;
    outPdf = pdf;
    return true;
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

    for (uint bounce = 0u; bounce < pc.maxBounces; ++bounce)
    {
        RayDesc ray; ray.Origin = ro; ray.TMin = tMin; ray.Direction = rd; ray.TMax = 1.0e30;
        RayQuery<RAY_FLAG_NONE> rq;
        rq.TraceRayInline(topLevelAS, RAY_FLAG_NONE, GT_VIS_ALL, ray);
        RtConfirmAlphaCandidates(rq, pc.geomTable);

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
        SurfaceBRDF surf = MakeSurfaceBRDF(s.ns, s.T, cross(s.ns, s.T) * s.tSign, s.hasTangent,
                                           s.baseColor, s.metalness, s.roughness, s.specular,
                                           s.clearcoat, s.clearcoatRoughness, s.anisotropy, s.anisotropyRotation,
                                           s.transmission, s.ior, s.frontFace, s.sheenColor, s.sheenRoughness,
                                           s.subsurfaceColor, s.subsurfaceRadius, s.subsurfaceThickness);
        // On-hit emission. Weighted only when BOTH strategies could have produced this vertex: the ray
        // came from a BSDF sample (bounce > 0) AND the emitter is in the alias table NEE draws from.
        // EmitterNeePdfSolid returns 0 for emitters NEE cannot reach, which collapses the weight to 1.
        float3 emitted = s.emission;
        if (bounce > 0u && pdfBsdfPrev > 0.0 && any(s.emission > 0.0)
            && GtIsEmissiveLight(pc.geomTable[rq.CommittedInstanceID()]))
        {
            float cosL     = abs(dot(s.ng, -rd));
            float pdfLight = EmitterNeePdfSolid(s.emission, t, cosL);
            emitted *= MisPowerWeight(pdfBsdfPrev, pdfLight);
        }

        LobeProbs lp = ComputeLobeProbs(V, s, surf);
        float3 contrib = throughput * (emitted + DirectLighting(x, V, s, surf, lp, seed));
        // Firefly clamp INDIRECT contributions only (primary direct/emission stays unbiased).
        if (bounce > 0u)   // fireflyClamp <= 0 = unbiased reference: ClampAndReport only counts
            contrib = ClampAndReport(CLAMP_PT, contrib, Luminance(contrib), pc.fireflyClamp);
        radiance += contrib;
        specularPath = specularPath && (surf.transmission > 0.0);   // a non-glass hit ends the sharp-env exemption

        float3 newDir;
        bool   transmitted;
        float  pdfThis;
        if (!SampleBSDF(V, s, surf, seed, newDir, throughput, transmitted, pdfThis)) break;
        // A transmitted/SSS direction leaves the reflection hemisphere BsdfPdfReflect prices, so it
        // cannot be MIS-paired with a light sample; fall back to full weight on the next hit.
        pdfBsdfPrev = transmitted ? -1.0 : pdfThis;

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

        // Transmitted rays continue on the far (-ng) side; reflections stay on the +ng side.
        ro = x + (transmitted ? -s.ng : s.ng) * (ubo.rtShadowParams.z * 0.5) + newDir * tMin;
        rd = newDir;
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
