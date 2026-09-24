// BSDF importance sampling for ray-traced paths: lobe-selection probabilities from the surface's own albedos, the
// one-sample mixture pdf, and the sampler. One module so the path tracer, the hit sky ray and the sampler/pdf
// consistency test all draw and price directions identically. see arch/rendering-pipeline.md
import material;        // HitSurface
import restir_common;   // Luminance, RandFromSeed
import restir_gi_common;   // BranchlessONB, SampleCosHemisphere
import brdf;

// Lobe-selection probabilities plus the constants the pdf needs. Consumes NO randomness, so BsdfPdfReflect can
// price a direction the sampler did not choose with exactly the mixture SampleBSDF divides by.
public struct LobeProbs
{
    public float pCoat, pSpec, pTrans, pDiff;
    public float ccR;
    public bool  anisoActive, sssActive;
    public float walkWeight;   // subsurface: the share of light entering the random walk (the Lambert slot)
};

// Lobe-selection probabilities from the same view-side albedos the BSDF composes with (specAlbedo, diffuseW, the
// layer scales), so selection follows each lobe's actual energy. Unbiased for any split: the one-sample mixture pdf
// below divides by exactly these. A small floor keeps a dim lobe sampleable.
public LobeProbs ComputeLobeProbs(float3 V, HitSurface s, SurfaceBRDF surf)
{
    LobeProbs lp;
    lp.anisoActive = abs(surf.anisotropy) > 1.0e-3;
    lp.sssActive   = max(surf.subsurfaceColor.r, max(surf.subsurfaceColor.g, surf.subsurfaceColor.b)) > 0.0;
    float NoV    = max(dot(s.ns, V), 1.0e-4);
    float sheenW = max(surf.sheenColor.r, max(surf.sheenColor.g, surf.sheenColor.b));
    float tw     = surf.transmission * (1.0 - s.metalness);
    float wSpec  = Luminance(surf.specAlbedo) * surf.baseScale;
    // Glass: the transmitted share rides the diffuse-side probability (diffuseW already excludes it).
    float wDiffT = (Luminance(s.baseColor) * surf.diffuseW + tw) * surf.baseScale;
    float wSheen = (sheenW > 0.0) ? Luminance(surf.sheenColor * E_Sheen(NoV, surf.sheenRoughness)) * surf.coatScale : 0.0;
    float wCoat  = 1.0 - surf.coatScale;
    float total  = max(wSpec + wDiffT + wSheen + wCoat, 1.0e-4);
    lp.pCoat  = (surf.clearcoat > 0.0) ? clamp(wCoat / total, 0.0, 0.9) : 0.0;
    float pSpecCond = clamp(wSpec / max(wSpec + wDiffT + wSheen, 1.0e-4), 0.05, 0.95);
    lp.pSpec  = (1.0 - lp.pCoat) * pSpecCond;
    float pDiffT = (1.0 - lp.pCoat) * (1.0 - pSpecCond);
    float tShare = (tw > 0.0) ? saturate(tw / max(Luminance(s.baseColor) * surf.diffuseW + tw, 1.0e-4)) : 0.0;
    lp.pTrans = pDiffT * tShare;
    lp.pDiff  = pDiffT * (1.0 - tShare);
    lp.ccR    = surf.clearcoatRoughness;
    lp.walkWeight = surf.diffuseW * surf.baseScale;
    return lp;
}

// Reflection-side one-sample mixture pdf at an ARBITRARY L (solid-angle measure). Mirrors the sum
// SampleBSDF divides by, so an NEE direction and a BSDF-sampled direction are priced identically --
// the precondition for MIS weights that sum to 1.
public float BsdfPdfReflect(float3 V, float3 L, HitSurface s, SurfaceBRDF surf, LobeProbs lp)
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
              + (lp.sssActive ? 0.0 : lp.pDiff) * PdfDiffuse(s.ns, L);   // the SSS diffuse slot only transmits
    if (lp.pTrans > 0.0)
    {
        float3 Hh = normalize(V + L);
        pdf += lp.pTrans * F_Dielectric(dot(V, Hh), surf.relEta) * PdfSpec(s.ns, V, L, surf.roughness);
    }
    return pdf;
}

// Power heuristic (beta = 2), Veach. Guards the all-zero case so a degenerate pair weights to 1 on the
// strategy that actually produced the sample rather than returning NaN.
public float MisPowerWeight(float pdfThis, float pdfOther)
{
    float a = pdfThis * pdfThis;
    float b = pdfOther * pdfOther;
    return (a + b > 0.0) ? (a / (a + b)) : 1.0;
}

// BSDF importance sampling: pick clear-coat / (anisotropic) base-specular / dielectric-glass / diffuse lobe by the
// LobeProbs split, sample it, weight by one-sample mixture MIS. Returns the next direction + whether it transmitted;
// multiplies `tp` by f*cos/pdf. The glass lobe does its Fresnel reflect/refract split by renormalizing the
// lobe-select draw, so every material consumes exactly 3 RandFromSeed draws.
public bool SampleBSDF(float3 V, HitSurface s, SurfaceBRDF surf, LobeProbs lp, inout uint seed, out float3 newDir, inout float3 tp, out bool transmitted, out float outPdf)
{
    transmitted = false;
    outPdf = 0.0;
    bool  anisoActive = lp.anisoActive;
    bool  sssActive   = lp.sssActive;
    float pCoat = lp.pCoat, pSpec = lp.pSpec, pTrans = lp.pTrans, pDiff = lp.pDiff;
    float ccR   = lp.ccR;
    float ccA   = ccR * ccR;

    // Isotropic frame for the coat + isotropic base;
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
    if (sssActive && transmitted) { tp *= lp.walkWeight / max(pDiff, 1.0e-4); outPdf = pDiff; return true; }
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
            + (sssActive ? 0.0 : pDiff) * PdfDiffuse(s.ns, newDir);
        // The glass lobe also generates reflections; fold its reflection density into the MIS sum so mixed
        // glass reflection is unbiased.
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

