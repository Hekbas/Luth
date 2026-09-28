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
