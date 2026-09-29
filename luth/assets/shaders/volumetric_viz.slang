// Volumetric fog debug viz. Mode 0 = extinction heat-map (sigma_t x scale) at the surface's slice; mode 1 = the
// integrated in-scatter in front of the surface (log10-encoded). Alpha-blended onto LDR. see arch/rendering-pipeline.md
import globals;
import froxel;

[[vk::binding(0, 1)]] Sampler2D u_SceneDepth;
[[vk::binding(1, 1)]] Sampler3D u_VolFiltered;     // (S, sigma_t)
[[vk::binding(2, 1)]] Sampler3D u_VolIntegrated;   // (in-scatter, transmittance)

struct PC
{
    uint  mode;     // 0 = density, 1 = in-scatter
    float scale;    // user-tunable display multiplier
    float overlayAlpha;
};
[[vk::push_constant]] PC pc;

float3 HeatColor(float t)
{
    t = clamp(t, 0.0, 1.0);
    if (t < 0.33)      return lerp(float3(0.0, 0.2, 0.7), float3(0.0, 0.7, 0.2), smoothstep(0.0, 0.33, t));
    else if (t < 0.66) return lerp(float3(0.0, 0.7, 0.2), float3(0.95, 0.85, 0.1), smoothstep(0.33, 0.66, t));
    else               return lerp(float3(0.95, 0.85, 0.1), float3(0.95, 0.15, 0.05), smoothstep(0.66, 1.0, t));
}

[shader("fragment")]
float4 main([[vk::location(0)]] float2 v_TexCoord, float4 fragCoord : SV_Position) : SV_Target
{
    float ndcDepth = u_SceneDepth.Sample(v_TexCoord).r;
    if (ndcDepth >= 0.9999) return float4(0.0);   // sky -> skip

    const float viewZ = FroxelDepthToViewZ(ndcDepth, ubo.nearZ, ubo.farZ);
    if (pc.mode == 0u)
    {
        const float s = clamp(FroxelSliceFromZ(viewZ, ubo.fogGrid), 0.5, ubo.fogGrid.w - 0.5);
        float d = u_VolFiltered.Sample(float3(v_TexCoord, s / ubo.fogGrid.w)).a * pc.scale;
        return float4(HeatColor(clamp(d, 0.0, 1.0)), pc.overlayAlpha);
    }
    else
    {
        // In-scatter is HDR; log10-encode for diagnostic spread.
        float3 s = FroxelLookup(u_VolIntegrated, v_TexCoord, viewZ, 0.0).rgb * pc.scale;
        float3 log_s = log(s + float3(1.0)) * 0.434;  // log10(s+1)
        return float4(clamp(log_s, float3(0.0), float3(1.0)), pc.overlayAlpha);
    }
}
