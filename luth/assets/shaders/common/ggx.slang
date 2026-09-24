// GGX microfacet core: NDF, the one Smith visibility term, Fresnel, sheen, VNDF sampling and the lobe pdfs.
// Resource-free so the energy-table bake (brdf_lut.slang) integrates exactly what every shading path evaluates;
// brdf.slang re-exports it and adds the tables and the layered surface. see arch/rendering-pipeline.md
static const float kPi = 3.14159265358979;

public float D_GGX(float3 N, float3 H, float roughness)
{
    float a = roughness * roughness; float a2 = a * a;        // GGX alpha = roughness^2
    float NdotH = max(dot(N, H), 0.0); float NdotH2 = NdotH * NdotH;
    float d = NdotH2 * (a2 - 1.0) + 1.0;
    return a2 / max(kPi * d * d, 1.0e-7);
}

public float3 F_Schlick(float cosT, float3 F0)
{
    return F0 + (1.0 - F0) * pow(clamp(1.0 - cosT, 0.0, 1.0), 5.0);
}

// Dielectric normal-incidence reflectance from IOR: F0 = ((n-1)/(n+1))^2. Ratio-of-products form (not the
// square of the quotient) so ior==1.5 lands on the 0.04 literal bit-for-bit under a correctly-rounded fp32
// divide; keeps default materials unchanged. The `specular` weight [0,1] then scales this (metals ignore it,
// the base F0 lerp targets albedo). invariant: default (ior 1.5, specular 1) == the old hardcoded 0.04.
public float DielectricF0FromIor(float ior)
{
    float dm = ior - 1.0;
    float dp = ior + 1.0;
    return (dm * dm) / (dp * dp);
}

// Exact unpolarized dielectric Fresnel. cosI = cosine on the incident side (clamped >0); eta = n_i/n_t
// (relative IOR along the incident side: entering = 1/ior, exiting = ior). Returns 1 beyond the critical
// angle (total internal reflection) -- the branch that keeps interior bounces energy-correct.
public float F_Dielectric(float cosI, float eta)
{
    cosI = clamp(cosI, 0.0, 1.0);
    float s2 = eta * eta * (1.0 - cosI * cosI);   // sin^2(theta_t) via Snell
    if (s2 >= 1.0) return 1.0;                     // total internal reflection
    float cosT = sqrt(1.0 - s2);
    float rs = (eta * cosI - cosT) / (eta * cosI + cosT);
    float rp = (cosI - eta * cosT) / (cosI + eta * cosT);
    return 0.5 * (rs * rs + rp * rp);
}

// Anisotropic GGX NDF (Heitz). at/ab = roughness^2 along the tangent/bitangent; reduces to D_GGX at at==ab.
public float D_GGX_Aniso(float ToH, float BoH, float NoH, float at, float ab)
{
    float  a2 = at * ab;
    float3 d  = float3(ab * ToH, at * BoH, a2 * NoH);
    float  k  = a2 / max(dot(d, d), 1.0e-12);
    return a2 * k * k / kPi;               // (at*ab)^3 / (pi * dot(d,d)^2) == 1/(pi*at*ab*(..)^2)
}

// Height-correlated anisotropic Smith visibility (Heitz 2014); folds the 1/(4*NoV*NoL) denominator.
public float V_SmithGGXCorrelated_Aniso(float ToV, float BoV, float NoV,
                                        float ToL, float BoL, float NoL, float at, float ab)
{
    float lambdaV = NoL * length(float3(at * ToV, ab * BoV, NoV));
    float lambdaL = NoV * length(float3(at * ToL, ab * BoL, NoL));
    return 0.5 / max(lambdaV + lambdaL, 1.0e-6);
}

// Isotropic height-correlated Smith visibility (== the aniso form at at==ab==alpha). invariant: the ONE masking-
// shadowing term of the GGX lobes: direct lights, the energy-table bake and the path tracer all use it, and
// G2/G1 is exactly what the VNDF sampler's weight reduces to. Folds 1/(4*NoV*NoL).
public float V_SmithGGXCorrelated(float NoV, float NoL, float alpha)
{
    float a2 = alpha * alpha;
    float lambdaV = NoL * sqrt(NoV * NoV * (1.0 - a2) + a2);
    float lambdaL = NoV * sqrt(NoL * NoL * (1.0 - a2) + a2);
    return 0.5 / max(lambdaV + lambdaL, 1.0e-6);
}

// ---- Estevez-Kulla 2017 production sheen (fabric / velvet / banners) ----
// "Charlie" sheen NDF: (2 + 1/a) * sin^(1/a) / (2*pi), a = sheenRoughness^2 (glTF KHR_materials_sheen /
// Filament perceptual remap). invariant: int D*NoH dwh == 1 for any alpha; the sin2h floor 2^-7 keeps
// the pow finite. Caller clamps sheenRoughness (coat-style [0.04,1]).
public float D_Charlie(float sheenRoughness, float NoH)
{
    float a = sheenRoughness * sheenRoughness;
    float invAlpha = 1.0 / a;
    float sin2h = max(1.0 - NoH * NoH, 0.0078125);
    return (2.0 + invAlpha) * pow(sin2h, invAlpha * 0.5) / (2.0 * kPi);
}

// Soft shadowing-masking: Smith Lambda numerically fit in log space (mirrored about x=0.5), coefficient
// sets at alpha 0/1 interpolated by (1-alpha)^2. Coeffs match the KHR_materials_sheen reference impl.
float LambdaSheenL(float x, float aG)
{
    float t = (1.0 - aG) * (1.0 - aG);
    float a = lerp(21.5473, 25.3245, t);
    float b = lerp(3.82987, 3.32435, t);
    float c = lerp(0.19823, 0.16801, t);
    float d = lerp(-1.97760, -1.27393, t);
    float e = lerp(-4.32054, -4.85967, t);
    return a / (1.0 + b * pow(x, c)) + d * x + e;
}
float LambdaSheen(float cosT, float aG)
{
    return (cosT < 0.5) ? exp(LambdaSheenL(cosT, aG))
                        : exp(2.0 * LambdaSheenL(0.5, aG) - LambdaSheenL(1.0 - cosT, aG));
}

// Height-UNcorrelated Smith combine (the paper's form; do NOT swap to the height-correlated one -- the fit
// was derived for this). Folds 1/(4*NoV*NoL) like the other V_*; the [0,1] clamp bounds grazing energy AND
// the PT f/pdf ratio. Cheaper fallback (unused): V_Neubelt = 1/(4*(NoL+NoV-NoL*NoV)), whose albedo
// overshoots 1 at grazing where the EK fit stays <= ~0.9.
public float V_Charlie(float sheenRoughness, float NoV, float NoL)
{
    float aG = sheenRoughness * sheenRoughness;
    float G  = 1.0 / (1.0 + LambdaSheen(NoV, aG) + LambdaSheen(NoL, aG));
    return clamp(G / (4.0 * NoV * NoL), 0.0, 1.0);
}

// Directional albedo of the shipped sheen lobe (D_Charlie * V_Charlie incl. its clamp): analytic fit
// (mean err ~2%, |abs| <= 0.03 for r in [0.15,1]). Bespoke because published fits target the Neubelt lobe
// (differs up to ~1.7x). One fit feeds the base energy comp + IBL sheen + the PT lobe weight, so all three
// paths stay matched. Self-clamps r (the 1/r^2 basis diverges outside the fit domain).
public float E_Sheen(float NoV, float sheenRoughness)
{
    float r  = clamp(sheenRoughness, 0.04, 1.0);
    float ir = 1.0 / r;
    float q0 = ((0.206010 * r + 0.226792) * r - 0.795040) + (0.168545 - 0.004546 * ir) * ir;
    float q1 = ((-5.311925 * r + 8.385109) * r - 4.158626) + (-0.651188 + 0.007145 * ir) * ir;
    float q2 = ((1.632468 * r - 0.764938) * r - 1.466601) + (0.951670 - 0.212060 * ir) * ir;
    float cap = ((-3.086316 * r + 6.473346) * r - 4.160183) * r + 1.524600;
    return min(min(exp(q0 + (q1 + q2 * NoV) * NoV), cap), 1.0);
}
// Smith G1 for GGX alpha: the VNDF pdf's masking term (G2 = V_SmithGGXCorrelated * 4 * NoV * NoL pairs with it).
public float G1_GGX(float NdotX, float alpha)
{
    float a2 = alpha * alpha;
    return 2.0 * NdotX / max(NdotX + sqrt(a2 + (1.0 - a2) * NdotX * NdotX), 1.0e-6);
}

// ---- Dielectric transmission (Walter 2007 rough-refraction GGX BTDF) ----
// Refraction half-vector, normalized into N's hemisphere. relEta = n_i/n_t on V's side; at L = -V
// (straight through) it collapses to N. A valid transmission config has VoH > 0, LoH < 0.
public float3 GlassHalfVector(float3 V, float3 L, float relEta, float3 N)
{
    float3 h = normalize(relEta * V + L);
    return (dot(h, N) < 0.0) ? -h : h;
}

// VNDF transmission pdf (reuses G1_GGX + D_GGX). d = relEta*VoH + LoH; transmission Jacobian |LoH|/d^2.
// Zero unless the sidedness is a valid refraction, so it composes into the PT mixture pdf cleanly.
public float PdfGlassBTDF(float3 N, float3 V, float3 L, float roughness, float relEta)
{
    float3 h   = GlassHalfVector(V, L, relEta, N);
    float  VoH = dot(V, h), LoH = dot(L, h);
    if (VoH <= 0.0 || LoH >= 0.0) return 0.0;
    float NoV = max(dot(N, V), 1.0e-4);
    float a   = roughness * roughness;
    float d   = relEta * VoH + LoH;
    float Dv  = G1_GGX(NoV, a) * VoH * D_GGX(N, h, roughness) / NoV;   // VNDF density
    return Dv * abs(LoH) / max(d * d, 1.0e-6);
}
// Sample a VNDF half-vector (Heitz 2018) given the tangent-space view Ve (N = +Z). Natively anisotropic:
// ax/ay = alpha along the tangent/bitangent (roughness^2 axes). The isotropic wrapper passes ax == ay.
public float3 SampleGGXVNDFAniso(float3 Ve, float ax, float ay, float u1, float u2)
{
    float3 Vh = normalize(float3(ax * Ve.x, ay * Ve.y, Ve.z));
    float  lensq = Vh.x * Vh.x + Vh.y * Vh.y;
    float3 T1 = lensq > 0.0 ? float3(-Vh.y, Vh.x, 0.0) * rsqrt(lensq) : float3(1.0, 0.0, 0.0);
    float3 T2 = cross(Vh, T1);
    float  r = sqrt(u1); float phi = 2.0 * kPi * u2;
    float  t1 = r * cos(phi); float t2 = r * sin(phi);
    float  sl = 0.5 * (1.0 + Vh.z);
    t2 = (1.0 - sl) * sqrt(max(0.0, 1.0 - t1 * t1)) + sl * t2;
    float3 Nh = t1 * T1 + t2 * T2 + sqrt(max(0.0, 1.0 - t1 * t1 - t2 * t2)) * Vh;
    return normalize(float3(ax * Nh.x, ay * Nh.y, max(1.0e-6, Nh.z)));
}
public float3 SampleGGXVNDF(float3 Ve, float alpha, float u1, float u2)
{
    return SampleGGXVNDFAniso(Ve, alpha, alpha, u1, u2);
}

public float PdfDiffuse(float3 N, float3 L) { return max(dot(N, L), 0.0) / kPi; }

public float PdfSpec(float3 N, float3 V, float3 L, float roughness)
{
    float3 H = normalize(V + L);
    float  NdotV = max(dot(N, V), 0.0);
    float  VdotH = max(dot(V, H), 0.0);
    float  alpha = roughness * roughness;
    float  Dv = G1_GGX(NdotV, alpha) * VdotH * D_GGX(N, H, roughness) / max(NdotV, 1.0e-4);
    return Dv / (4.0 * max(VdotH, 1.0e-4));
}

// Tangent-space anisotropic Smith G1 (w.z = cos). Reduces to G1_GGX at ax==ay.
public float G1_GGX_AnisoTS(float3 w, float ax, float ay)
{
    return 2.0 * w.z / max(w.z + length(float3(ax * w.x, ay * w.y, w.z)), 1.0e-6);
}

// Anisotropic VNDF pdf in tangent space (N = +Z): Vt/Lt are view/light in the rotated T/B/N frame.
public float PdfSpecAnisoTS(float3 Vt, float3 Lt, float ax, float ay)
{
    float3 Ht  = normalize(Vt + Lt);
    float  VoH = max(dot(Vt, Ht), 0.0);
    float  D   = D_GGX_Aniso(Ht.x, Ht.y, Ht.z, ax, ay);
    float  Dv  = G1_GGX_AnisoTS(Vt, ax, ay) * VoH * D / max(Vt.z, 1.0e-4);
    return Dv / (4.0 * max(VoH, 1.0e-4));
}
