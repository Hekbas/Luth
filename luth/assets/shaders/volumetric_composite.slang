// Volumetric fog composite: fog along each camera ray (froxel atlas inside the grid, closed-form medium beyond it)
// emitted as (fogColor, fogOpacity) for the standard alpha blend, i.e. scene * T + S. see arch/rendering-pipeline.md
import globals;
import froxel;

[[vk::binding(0, 1)]] Sampler2D sceneDepth;
[[vk::binding(1, 1)]] Sampler3D volIntegrated;
[[vk::binding(2, 1)]] Sampler2D blueNoise;   // 64^2 R8 NEAREST+REPEAT

[shader("fragment")]
float4 main([[vk::location(0)]] float2 v_TexCoord, float4 fragCoord : SV_Position) : SV_Target
{
    const float ndcDepth = sceneDepth.Sample(v_TexCoord).r;
    const bool  isSky    = ndcDepth >= 1.0;   // the clear value: far geometry is not sky (the tail would run to infinity)
    const float viewZ    = isSky ? 0.0 : FroxelDepthToViewZ(ndcDepth, ubo.nearZ, ubo.farZ);

    // A point on the far plane (ndc z = 1) sits at view depth farZ: its distance over farZ is the ray length per
    // unit view depth.
    const float4 farH    = mul(ubo.invViewProjection, float4(v_TexCoord * 2.0 - 1.0, 1.0, 1.0));
    const float3 toFar   = farH.xyz / farH.w - ubo.cameraPos;
    const float3 dir     = normalize(toFar);
    const float  rayPerZ = length(toFar) / ubo.farZ;

    // Blue-noise slice dither (+/-0.5 slice), offset per frame so TAA integrates it.
    float dither = 0.0;
    if (ubo.fogScatter.y != 0.0)
        dither = frac(blueNoise.Sample(fragCoord.xy / 64.0).r + ubo.fogScatter.z) - 0.5;

    const float4 f = FogAlongRay(volIntegrated, v_TexCoord, dir, rayPerZ, viewZ, dither);
    const float opacity = saturate(1.0 - f.a);
    const float3 color  = (opacity > 1.0e-6) ? f.rgb / opacity : float3(0.0);
    return float4(color, opacity);
}
