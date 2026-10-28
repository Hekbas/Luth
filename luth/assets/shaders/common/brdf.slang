// The engine's surface BSDF: one layered GGX + Lambert model with its energy terms, evaluated identically by
// raster forward/transparent shading, ReSTIR DI/GI, RT reflections and the path tracer. Lobe math lives in ggx;
// this module adds the directional-albedo table and the composition. see arch/rendering-pipeline.md
__exported import ggx;

static const float kPi = 3.14159265358979;

// invariant: directional-albedo table baked by brdf_lut.slang from ggx (VNDF + the one Smith term): x = A = int (1 - Fc) G2/G1,
// y = B = int Fc G2/G1 over the VNDF, indexed by (NoV, roughness). Single-scatter specular albedo for F0 is
// F0 * A + B; the lobe's total single-scatter energy is E = A + B. Global Set 0 b3 is in every pipeline layout.
[[vk::binding(3, 0)]] public Sampler2D u_BrdfLUT;

public float2 DfgLookup(float NoV, float roughness)
{
    return u_BrdfLUT.SampleLevel(float2(saturate(NoV), saturate(roughness)), 0.0).rg;
}

// Turquin 2019 multiple-scattering factor 1 + F0 (1 - E) / E; view-only, so every path applies it identically.
public float3 MsCompensation(float2 dfg, float3 F0)
{
    float E = max(dfg.x + dfg.y, 0.05);   // floor: a back-facing normal-mapped N must not explode the factor
    return 1.0 + F0 * (1.0 / E - 1.0);
}

// Specular directional albedo including multiple scattering: the fraction of light the GGX lobe reflects.
public float3 SpecAlbedoMs(float2 dfg, float3 F0) { return (F0 * dfg.x + dfg.y) * MsCompensation(dfg, F0); }

public struct SurfaceBRDF
{
    public float3 N, T, B;    // T/B pre-rotated by anisotropyRotation, orthonormalized vs N
    public float3 albedo;
    public float  metallic, roughness;
    public float  dielectricF0;   // IOR-derived base reflectance x specular weight; the F0 lerp targets albedo at metallic=1
    public float  clearcoat, clearcoatRoughness;
    public float  anisotropy;   // 0 (or tangentless mesh) -> isotropic
    public float  transmission; // dielectric transmission weight [0,1]
    public float  relEta;       // n_incident/n_transmitted on V's side (entering 1/ior, exiting ior)
    public float3 sheenColor;   // production-sheen reflectance (linear); 0 = no sheen
    public float  sheenRoughness;
    public float3 subsurfaceColor;  // SSS diffusion surface albedo A (linear, per-RGB); 0 = no SSS
    public float  subsurfaceRadius; // SSS mean-free-path (world units)
    public float  subsurfaceThickness;  // SSS thin-shell back-scatter depth [0,1]; thin -> more glow

    // View-dependent energy terms, filled once per shading point by MakeSurfaceBRDF from the albedo table.
    // invariant: every consumer reads these instead of recomputing a coupling, so a lobe loses to the layers
    // above it the same amount on every path (OpenPBR-style albedo scaling, view-side).
    public float3 F0;          // base specular reflectance (dielectric F0 lerped to albedo by metallic)
    public float3 msComp;      // base-lobe multiple-scattering factor
    public float3 specAlbedo;  // base specular albedo with ms: the split-sum environment BRDF
    public float  diffuseW;    // Lambert weight: (1 - metallic)(1 - dielectric spec albedo)(1 - transmission)
    public float  coatMs;      // coat-lobe multiple-scattering factor (F0 0.04)
    public float  sheenScale;  // 1 - sheen albedo: what the sheen layer leaves of the base below it
    public float  coatScale;   // 1 - coat albedo: what the coat leaves of everything below it (sheen included)
    public float  baseScale;   // sheenScale * coatScale: the base lobes' share, for signals delivered without layers
    // Thin-walled glass (SetThinSheet): the slab's reflectance and base-colour-tinted transmittance at the macro
    // normal, both per channel, summing to 1 for clear white glass.
    public bool   thinSheet;
    public float3 sheetR, sheetT;
    public float  glassMs;     // sheet multiple-scattering factor: its reflectance is constant over the lobe, so 1 / E
    // false where the PT random walk carries subsurface light, so the surface does not count it twice.
    public bool   localSss;
}

// Shading frame plus the view-dependent energy terms (base and coat albedos at NoV), built once per surface.
public SurfaceBRDF MakeSurfaceBRDF(float3 N, float3 T, float3 B, bool hasTangent, float3 V, float3 albedo,
                                   float metallic, float roughness, float specular, float clearcoat,
                                   float clearcoatRoughness, float anisotropy, float anisotropyRotation,
                                   float transmission, float ior, bool frontFace,
                                   float3 sheenColor, float sheenRoughness,
                                   float3 subsurfaceColor, float subsurfaceRadius, float subsurfaceThickness)
{
    SurfaceBRDF s;
    s.N = N; s.albedo = albedo; s.metallic = metallic; s.roughness = roughness;
    s.dielectricF0 = specular * DielectricF0FromIor(ior);   // 0.04 at the ior=1.5 / specular=1 default
    s.clearcoat = clearcoat; s.clearcoatRoughness = clamp(clearcoatRoughness, 0.04, 1.0);
    s.transmission = transmission;
    s.relEta = frontFace ? (1.0 / max(ior, 1.0)) : max(ior, 1.0);   // enter: 1/ior, exit: ior
    s.sheenColor = sheenColor; s.sheenRoughness = sheenRoughness;
    s.subsurfaceColor = subsurfaceColor; s.subsurfaceRadius = subsurfaceRadius; s.subsurfaceThickness = subsurfaceThickness;

    float3 To = T - dot(T, N) * N;                       // project the tangent onto the surface plane
    bool   ok = hasTangent && dot(To, To) > 1.0e-8;
    s.anisotropy = ok ? anisotropy : 0.0;                // no frame -> isotropic (aniso disabled)
    To = ok ? normalize(To) : float3(1.0, 0.0, 0.0);
    float3 Bo = cross(N, To);
    if (dot(Bo, B) < 0.0) Bo = -Bo;                      // preserve mesh handedness (raster tangent.w / RT tSign)

    float th = anisotropyRotation * (2.0 * kPi);
    float c = cos(th), sn = sin(th);
    s.T =  c * To + sn * Bo;
    s.B = -sn * To + c * Bo;

    float  NoV  = max(dot(N, V), 1.0e-4);
    float2 dfg  = DfgLookup(NoV, roughness);   // NoV below the table's first texel clamps to it (sampler edge)
    s.F0         = lerp(float3(s.dielectricF0), albedo, metallic);
    s.msComp     = MsCompensation(dfg, s.F0);
    s.specAlbedo = (s.F0 * dfg.x + dfg.y) * s.msComp;
    float  eDiel = SpecAlbedoMs(dfg, float3(s.dielectricF0)).x;
    float  tw    = transmission * (1.0 - metallic);
    s.diffuseW   = (1.0 - metallic) * saturate(1.0 - eDiel) * (1.0 - tw);

    s.sheenScale = 1.0;
    float sheenW = max(sheenColor.r, max(sheenColor.g, sheenColor.b));
    if (sheenW > 0.0)
        s.sheenScale = 1.0 - sheenW * E_Sheen(NoV, clamp(sheenRoughness, 0.04, 1.0));
    s.coatMs = 1.0;
    s.coatScale = 1.0;
    if (clearcoat > 0.0)
    {
        float2 dfgC = DfgLookup(NoV, s.clearcoatRoughness);
        s.coatMs    = MsCompensation(dfgC, float3(0.04)).x;
        s.coatScale = saturate(1.0 - clearcoat * (0.04 * dfgC.x + dfgC.y) * s.coatMs);
    }
    s.baseScale = s.sheenScale * s.coatScale;
    s.localSss  = true;
    s.thinSheet = false; s.sheetR = float3(0.0); s.sheetT = float3(0.0); s.glassMs = 1.0;
    return s;
}

// Make a transmissive surface a thin-walled sheet: air on both sides, so both faces see the same entering interface
// and neither totally reflects. invariant: call right after MakeSurfaceBRDF, before any evaluation or sampling.
public void SetThinSheet(inout SurfaceBRDF s, float3 V, float ior, float3 sigma, float thickness)
{
    s.thinSheet = true;
    s.relEta    = 1.0 / max(ior, 1.0);
    ThinSlab(abs(dot(s.N, V)), ior, sigma, thickness, s.sheetR, s.sheetT);
    s.sheetT *= saturate(s.albedo);
    float2 dfg = DfgLookup(max(dot(s.N, V), 1.0e-4), s.roughness);
    s.glassMs    = 1.0 / max(dfg.x + dfg.y, 0.05);
    s.specAlbedo = lerp(s.specAlbedo, s.sheetR, s.transmission * (1.0 - s.metallic));
}

// ---- Subsurface scattering (skin / wax / marble): local diffusion approx + the PT random-walk inversion ----
// Burley Eq.5 (searchlight) shape s(A) = 1.85 - A + 7|A-0.8|^3 -- monotone-decreasing, so the per-channel
// profile width A/s(A) is widest for the brightest channel (red bleeds furthest) under one scalar radius.
static const float kSssWrap    = 0.5;   // subsurfaceRadius (world units) -> [0,1] terminator-wrap scale (tuning)
static const float kSssDistort = 0.3;   // back-scatter light-bend toward N (Frostbite distortion, tuning)
static const float kSssPower   = 4.0;   // back-scatter view falloff exponent (tuning)

float3 SssProfileShape(float3 A) { return 1.85 - A + 7.0 * pow(abs(A - 0.8), 3.0); }   // Burley Eq.5, per channel

// Front scatter: soften + tint the terminator. The per-channel wrapped cosine adds light beyond the hard
// NdotL horizon; the SSS term is only that EXTRA, tinted by subsurfaceColor (0 in the fully-lit region).
float3 SssWrapDiffuse(float3 L, SurfaceBRDF s)
{
    float  NdotL = dot(s.N, L);
    float3 w  = saturate(kSssWrap * s.subsurfaceRadius) * (s.subsurfaceColor / max(SssProfileShape(s.subsurfaceColor), 1.0e-3));
    float3 Cw = saturate((NdotL + w) / (1.0 + w));
    return s.subsurfaceColor * max(Cw - saturate(NdotL), float3(0.0)) / kPi;
}

// Back scatter (Frostbite / Barre-Brisebois): light transmitted through thin regions toward the viewer.
// Thin (low thickness) glows more; carries its own view geometry (no NdotL factor).
float3 SssTranslucency(float3 L, float3 V, SurfaceBRDF s)
{
    float3 Ht   = normalize(L + s.N * kSssDistort);
    float  back = pow(saturate(dot(V, -Ht)), kSssPower);
    return s.subsurfaceColor * (back * (1.0 - saturate(s.subsurfaceThickness)));
}

// Chiang 2016 reparameterization for the PT random walk: surface albedo A -> single-scatter albedo alpha +
// the extinction from the authored mfp. sigma_s = alpha*sigma_t, sigma_a = (1-alpha)*sigma_t (per channel).
public struct SssSigma { public float3 sigmaS; public float3 sigmaA; }
public SssSigma SssAlbedoToSigma(float3 A, float radius)
{
    float3 alpha  = 1.0 - exp((-5.09406 + (2.61188 - 4.31805 * A) * A) * A);   // Horner of Chiang's cubic fit
    float3 d      = 1.9 - alpha + 3.5 * (alpha - 0.8) * (alpha - 0.8);         // diffuse-transmission scaling
    float3 sigmaT = 1.0 / max(radius * d, 1.0e-4);
    SssSigma o;
    o.sigmaS = alpha * sigmaT;
    o.sigmaA = (1.0 - alpha) * sigmaT;
    return o;
}

// Layered evaluate-at-surface-point, f(V,L) * NdotL * radiance: base GGX (iso or aniso) with multiple-scattering
// compensation + Lambert at diffuseW, under the sheen and clear-coat layers (each attenuating what lies below by its
// own view-side albedo: sheenScale / coatScale), plus the subsurface wrap/translucency with sub-horizon support.
// see arch/rendering-pipeline.md
public float3 EvalSurfBRDFTimesNdotL(float3 L, float3 radiance, float3 V, SurfaceBRDF s)
{
    float sssW      = max(s.subsurfaceColor.r, max(s.subsurfaceColor.g, s.subsurfaceColor.b));
    bool  sssActive = sssW > 0.0 && s.localSss;
    float NdotL     = dot(s.N, L);
    // Below the horizon only subsurface contributes; the reflection lobes have no sub-horizon support.
    if (NdotL <= 0.0)
        return sssActive ? (SssWrapDiffuse(L, s) + SssTranslucency(L, V, s)) * radiance : float3(0.0);
    float  NoL = max(NdotL, 1.0e-4);

    float3 H   = normalize(V + L);
    float  NoV = max(dot(s.N, V), 1.0e-4);
    float  NoH = max(dot(s.N, H), 0.0);
    float  HoV = max(dot(H, V), 0.0);
    float3 F   = F_Schlick(HoV, s.F0);
    float3 ms  = s.msComp;
    if (s.transmission > 0.0)
    {
        // The glass share reflects by the exact dielectric Fresnel (with total reflection), a thin sheet by its slab
        // reflectance.
        float  tw = s.transmission * (1.0 - s.metallic);
        float3 Fg = s.thinSheet ? s.sheetR * s.glassMs : F_Dielectric(HoV, s.relEta) * ms;
        F  = lerp(F * ms, Fg, tw);
        ms = float3(1.0);
    }

    // invariant: no microfacet lobe for V below the shading normal, where the VNDF pdf is zero (PT f / pdf).
    bool  viewAbove = dot(s.N, V) > 0.0;
    float a = s.roughness * s.roughness;
    float3 spec;
    if (abs(s.anisotropy) > 1.0e-3)
    {
        float at = clamp(a * (1.0 + s.anisotropy), 1.6e-3, 1.0);
        float ab = clamp(a * (1.0 - s.anisotropy), 1.6e-3, 1.0);
        spec = D_GGX_Aniso(dot(s.T, H), dot(s.B, H), NoH, at, ab)
             * V_SmithGGXCorrelated_Aniso(dot(s.T, V), dot(s.B, V), NoV, dot(s.T, L), dot(s.B, L), NoL, at, ab) * F;
    }
    else
        spec = D_GGX(s.N, H, s.roughness) * V_SmithGGXCorrelated(NoV, NoL, a) * F;

    float3 base = s.diffuseW * s.albedo / kPi + (viewAbove ? spec * ms : float3(0.0));

    // Sheen (Charlie) over the base, clear coat over both; each layer's scale is its own view-side albedo.
    float sheenW = max(s.sheenColor.r, max(s.sheenColor.g, s.sheenColor.b));
    if (sheenW > 0.0)
    {
        float sr = clamp(s.sheenRoughness, 0.04, 1.0);
        base = base * s.sheenScale + s.sheenColor * (D_Charlie(sr, NoH) * V_Charlie(sr, NoV, NoL));
    }
    if (s.clearcoat > 0.0)
    {
        float ccR  = s.clearcoatRoughness;
        float Fc   = 0.04 + 0.96 * pow(1.0 - HoV, 5.0);   // coat F0 0.04 (IOR 1.5)
        float coat = viewAbove ? s.clearcoat * s.coatMs * D_GGX(s.N, H, ccR) * V_SmithGGXCorrelated(NoV, NoL, ccR * ccR) * Fc
                               : 0.0;
        base = base * s.coatScale + float3(coat);
    }

    // Subsurface (NdotL > 0 side): additive local diffusion approx carrying its own geometry. The true non-local
    // transport is the path_trace random walk. see arch/rendering-pipeline.md
    float3 sssTerms = sssActive ? (SssWrapDiffuse(L, s) + SssTranslucency(L, V, s)) : float3(0.0);
    return (base * NdotL + sssTerms) * radiance;
}

// CONTRACT: symmetric BTDF -- the (eta_o/eta_i)^2 radiance-compression factor is intentionally omitted; a
// camera path through a closed interface enters AND exits so it cancels, and the raster refraction seam
// carries no such factor. PdfGlassBTDF + path_trace's mixture weight assume this convention. Separable
// Smith G2 = G1(V)*G1(L) keeps eval/pdf mutually consistent. see arch/rendering-pipeline.md
public float3 EvalGlassBTDFTimesNdotL(float3 L, float3 V, SurfaceBRDF s)
{
    float tw = s.transmission * (1.0 - s.metallic);
    if (tw <= 0.0) return float3(0.0);
    float3 h   = GlassHalfVector(V, L, s.relEta, s.N);
    float  VoH = dot(V, h), LoH = dot(L, h);
    if (VoH <= 0.0 || LoH >= 0.0) return float3(0.0);
    float NoV = max(dot(s.N, V), 1.0e-4);
    float NoL = abs(dot(s.N, L));
    float a   = s.roughness * s.roughness;
    float F   = F_Dielectric(VoH, s.relEta);
    float d   = s.relEta * VoH + LoH;
    float ft  = D_GGX(s.N, h, s.roughness) * G1_GGX(NoV, a) * G1_GGX(NoL, a)
              * VoH * (-LoH) / max(NoV * d * d, 1.0e-6);   // f_t * |NoL|, the |NoL| denom cancelled
    // Achromatic clear interface: the transmission tint is the VOLUME absorption (attenuationColor, applied
    // as Beer-Lambert in the PT medium / raster beer term), NOT baseColor -- keeps raster == RT and lets a
    // clear glass stay clear regardless of its albedo.
    return float3(tw * (1.0 - F) * ft);
}
