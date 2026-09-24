// GGX directional-albedo table (RG16F over (NoV, roughness)): x = A = E[(1 - Fc) G2/G1], y = B = E[Fc G2/G1]
// under the visible-normal distribution. Integrates the shipped lobe through ggx (same D, the one Smith term,
// the same VNDF sampler), so F0 * A + B is exactly the single-scatter albedo every path evaluates and A + B is
// the energy the multiple-scattering compensation restores. Standalone Set 0. see arch/rendering-pipeline.md
import ggx;

[[vk::binding(0, 0)]] [[vk::image_format("rg16f")]] RWTexture2D<float4> outLUT;

float RadicalInverse_VdC(uint bits)
{
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return float(bits) * 2.3283064365386963e-10;
}

// VNDF importance sampling makes the per-sample weight f*cos/pdf = Fresnel * G2/G1(V): bounded by 1, so 4096
// Hammersley samples resolve the table well below its RG16F precision even at roughness 0.04.
float2 IntegrateBRDF(float NoV, float roughness)
{
    float3 V = float3(sqrt(1.0 - NoV * NoV), 0.0, NoV);   // tangent space, N = +Z
    float  a = roughness * roughness;
    float  A = 0.0, B = 0.0;
    const uint SAMPLE_COUNT = 4096u;
    for (uint i = 0u; i < SAMPLE_COUNT; ++i)
    {
        float  u1 = (float(i) + 0.5) / float(SAMPLE_COUNT);
        float  u2 = RadicalInverse_VdC(i);
        float3 H  = SampleGGXVNDF(V, a, u1, u2);
        float3 L  = reflect(-V, H);
        float  NoL = L.z;
        if (NoL <= 0.0) continue;
        float VoH = saturate(dot(V, H));
        float G2  = V_SmithGGXCorrelated(NoV, NoL, a) * 4.0 * NoV * NoL;
        float w   = G2 / max(G1_GGX(NoV, a), 1.0e-6);
        float Fc  = pow(1.0 - VoH, 5.0);
        A += (1.0 - Fc) * w;
        B += Fc * w;
    }
    return float2(A, B) / float(SAMPLE_COUNT);
}

[shader("compute")]
[numthreads(16, 16, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    uint w, h; outLUT.GetDimensions(w, h);
    int2 texCoord = int2(tid.xy);
    if (texCoord.x >= int(w) || texCoord.y >= int(h)) return;

    // Texel centres: a bilinear SampleLevel at (NoV, roughness) reads exactly these abscissae.
    float NoV       = max((float(texCoord.x) + 0.5) / float(w), 1.0e-3);
    float roughness = max((float(texCoord.y) + 0.5) / float(h), 0.02);
    outLUT[texCoord] = float4(IntegrateBRDF(NoV, roughness), 0.0, 1.0);
}
