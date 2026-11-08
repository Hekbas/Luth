// Directional albedo of the rough dielectric interface (RG16F over (NoV, roughness, relative IOR), GlassEnergyCoord):
// x = the reflected share, y = reflected + transmitted. Integrates the shipped glass lobe (the one Smith term, the
// same VNDF sampler, exact Fresnel), so 1 / y is exactly the energy a lossless interface loses to masking.
// Standalone Set 0. see arch/rendering-pipeline.md
import ggx;

[[vk::binding(0, 0)]] [[vk::image_format("rg16f")]] RWTexture3D<float4> outLUT;

float2 IntegrateGlass(float NoV, float roughness, float relEta)
{
    float3 V = float3(sqrt(1.0 - NoV * NoV), 0.0, NoV);   // tangent space, N = +Z
    float  a = roughness * roughness;
    float  R = 0.0, T = 0.0;
    const uint SAMPLE_COUNT = 4096u;
    for (uint i = 0u; i < SAMPLE_COUNT; ++i)
    {
        float  u1  = (float(i) + 0.5) / float(SAMPLE_COUNT);
        float  u2  = float(reversebits(i)) * 2.3283064365386963e-10;
        float3 H   = SampleGGXVNDF(V, a, u1, u2);
        float  F   = F_Dielectric(dot(V, H), relEta);
        float3 Lr  = reflect(-V, H);
        if (Lr.z > 0.0) R += F * V_SmithGGXCorrelated(NoV, Lr.z, a) * 4.0 * NoV * Lr.z / max(G1_GGX(NoV, a), 1.0e-6);
        if (F >= 1.0) continue;   // total internal reflection
        float3 Lt  = refract(-V, H, relEta);
        if (Lt.z < 0.0) T += (1.0 - F) * G1_GGX(-Lt.z, a);
    }
    return float2(R, R + T) / float(SAMPLE_COUNT);
}

[shader("compute")]
[numthreads(8, 8, 8)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid >= k_GlassEnergySize)) return;
    float3 p = GlassEnergyParams(tid);
    outLUT[tid] = float4(IntegrateGlass(max(p.x, 1.0e-3), max(p.y, 0.02), p.z), 0.0, 1.0);
}
