// ReSTIR DI combined diffuse+spec RIS target, DI-shader-only. Twin of restir_di_target.glsl.
// GI_PI is internal here (the GI path defines its own); only RestirTargetPdf is exported.
// see arch/rendering-pipeline.md
import restir_common;   // Luminance
import brdf;            // D_GGX / V_SmithGGXCorrelated

static const float GI_PI = 3.14159265359;

// pHat = Lum(Li) NoL (1 + pi D Vis): F0- and albedo-free, importance-samples both lobes (pi balances diffuse's 1/pi).
public float RestirTargetPdf(float3 N, float3 V, float3 L, float3 Li, float roughness)
{
    float  NoL  = max(dot(N, L), 0.0);
    float3 H    = normalize(V + L);
    float  NoV  = max(dot(N, V), 1.0e-4);
    float  spec = GI_PI * D_GGX(N, H, roughness) * V_SmithGGXCorrelated(NoV, max(NoL, 1.0e-4), roughness * roughness);
    return Luminance(Li) * NoL * (1.0 + spec);
}

// Target of a reservoir's sample at a surface; 0 for an empty one. invariant: a merge weighs EVERY sample, the canonical
// one included, with the target it divides by later. The targetPdf stored by an earlier pass may belong to a slightly
// different surface, and the ratio of the two then multiplies W on every trip through the history.
public float RestirSampleTarget(ByteAddressBuffer lights, uint lightIndex, uint uvPacked, float3 P, float3 N, float3 V,
                                float roughness)
{
    if (lightIndex == RESTIR_NO_LIGHT) return 0.0;
    LightSample s = ReSampleLight(lights, lightIndex, uvPacked, P);
    return RestirTargetPdf(N, V, s.L, s.Li, roughness);
}

// BASIC W, finite and bounded by what the shade pass can store: E = Li NoL W in fp16. `s` is the winner at this pixel.
// invariant: the bound never includes the target's specular factor, which reaches 1e4 at a glossy highlight: capping
// target x W would darken the diffuse light around it.
public float RestirBoundedW(float wSum, float selPi, float selTgt, float piSum, LightSample s, float3 N)
{
    const float unitE = max(s.Li.x, max(s.Li.y, s.Li.z)) * max(dot(N, s.L), 0.0);
    const float W = BasicW(wSum, selPi, selTgt, piSum);
    return unitE > 0.0 ? min(W, 65504.0 / unitE) : W;
}
