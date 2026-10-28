// BSDF importance sampling for ray-traced paths: lobe-selection probabilities from the surface's own albedos, the
// one-sample mixture pdf, and the sampler. One module so the path tracer, the hit sky ray and the sampler/pdf
// consistency test all draw and price directions identically. see arch/rendering-pipeline.md
import material;        // HitSurface
import restir_common;   // Luminance, RandFromSeed
import restir_gi_common;   // BranchlessONB, SampleCosHemisphere
import brdf;

// invariant: consumes no randomness, so BsdfPdfReflect prices any direction with SampleBSDF's exact mixture.
public struct LobeProbs
{
    public float pCoat, pSpec, pTrans, pDiff;
    public float ccR;
    public bool  anisoActive, sssActive;
    public float walkWeight;   // subsurface: the share of light entering the random walk (the Lambert slot)
};

// Lobe selection by each lobe's view-side albedo, floored so a dim lobe stays sampleable (unbiased for any split).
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

// The BSDF surface of a fetched ray hit, seen from V (V = direction back toward the vertex the hit radiance goes to).
public SurfaceBRDF HitSurfaceBRDF(HitSurface s, float3 V)
{
    SurfaceBRDF surf = MakeSurfaceBRDF(s.ns, s.T, cross(s.ns, s.T) * s.tSign, s.hasTangent, V, s.baseColor, s.metalness,
                                       s.roughness, s.specular, s.clearcoat, s.clearcoatRoughness, s.anisotropy,
                                       s.anisotropyRotation, s.transmission, s.ior, s.frontFace, s.sheenColor,
                                       s.sheenRoughness, s.subsurfaceColor, s.subsurfaceRadius, s.subsurfaceThickness);
    if (s.thinWalled && s.transmission > 0.0)
        SetThinSheet(surf, V, s.ior, AttenuationSigma(s.attenuationColor, s.attenuationDistance), s.thickness);
    return surf;
}

// The glass lobe's reflect share at half-vector H: Fresnel for a closed interface, the sheet's split when thin.
float GlassReflectProb(float3 V, float3 H, SurfaceBRDF surf)
{
    if (!surf.thinSheet) return F_Dielectric(dot(V, H), surf.relEta);
    float r = surf.sheetR.r + surf.sheetR.g + surf.sheetR.b, t = surf.sheetT.r + surf.sheetT.g + surf.sheetT.b;
    return (r + t > 0.0) ? r / (r + t) : 1.0;
}

// invariant: reflection-side mixture pdf at any L, the sum SampleBSDF divides by, so MIS weights sum to 1.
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
        pdf += lp.pTrans * GlassReflectProb(V, Hh, surf) * PdfSpec(s.ns, V, L, surf.roughness);
    }
    return pdf;
}

// Veach power heuristic (beta 2); a degenerate all-zero pair weights 1 instead of NaN.
public float MisPowerWeight(float pdfThis, float pdfOther)
{
    float a = pdfThis * pdfThis;
    float b = pdfOther * pdfOther;
    return (a + b > 0.0) ? (a / (a + b)) : 1.0;
}

// invariant: one-sample mixture sampling of the LobeProbs split; every material consumes exactly 3 RandFromSeed
// draws (glass reuses the lobe-select draw for its reflect/refract split). Multiplies tp by f*cos/pdf.
public bool SampleBSDF(float3 V, HitSurface s, SurfaceBRDF surf, LobeProbs lp, inout uint seed, out float3 newDir, inout float3 tp, out bool transmitted, out float outPdf)
{
    transmitted = false;
    outPdf = 0.0;
    bool  anisoActive = lp.anisoActive;
    bool  sssActive   = lp.sssActive;
    float pCoat = lp.pCoat, pSpec = lp.pSpec, pTrans = lp.pTrans, pDiff = lp.pDiff;
    float ccR   = lp.ccR;
    float ccA   = ccR * ccR;

    // Isotropic frame for coat and isotropic base; the anisotropic base uses the rotated tangent frame.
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
        // VNDF half-vector, then a Fresnel reflect/refract split on the renormalized lobe-select u.
        float3 Vt = float3(dot(V, t), dot(V, bt), dot(V, s.ns));
        float3 Ht = SampleGGXVNDF(Vt, surf.roughness * surf.roughness, ua, ub);
        float3 H  = Ht.x * t + Ht.y * bt + Ht.z * s.ns;
        float  ur = (u - (pCoat + pSpec)) / max(pTrans, 1.0e-8);
        if (surf.thinSheet)
        {
            // Thin sheet: reflect off the microfacet lobe, or cross straight (no bend, no medium) with the slab's
            // transmittance. The straight crossing is a delta event, so it carries no pdf for MIS.
            const float pR = GlassReflectProb(V, H, surf);
            if (ur < pR) newDir = reflect(-V, H);
            else
            {
                newDir = -V; transmitted = true;
                float tw = surf.transmission * (1.0 - s.metalness);
                tp *= tw * surf.sheetT / max(pTrans * (1.0 - pR), 1.0e-8);
                outPdf = 0.0;
                return true;
            }
        }
        else
        {
            float Fr = F_Dielectric(dot(V, H), surf.relEta);        // == 1 under total internal reflection
            if (ur < Fr) newDir = reflect(-V, H);
            else       { newDir = refract(-V, H, surf.relEta); transmitted = true; }
        }
    }
    else
    {
        float pdfIgnore;
        // Subsurface enters the interior walk by a cosine transmit to -ns; otherwise a Lambert bounce.
        newDir = SampleCosHemisphere(sssActive ? -s.ns : s.ns, float2(ua, ub), pdfIgnore);
        if (sssActive) transmitted = true;
    }

    float NdotL = dot(s.ns, newDir);
    // Unit-albedo transmit into the walk, which supplies the colour: f/pdf = 1/pDiff.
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
        // Glass also reflects: its reflection density joins the mixture sum.
        if (pTrans > 0.0)
        {
            float3 Hh = normalize(V + newDir);
            pdf += pTrans * GlassReflectProb(V, Hh, surf) * PdfSpec(s.ns, V, newDir, surf.roughness);
        }
    }
    if (pdf <= 0.0) return false;
    tp *= fCos / pdf;
    outPdf = pdf;
    return true;
}

