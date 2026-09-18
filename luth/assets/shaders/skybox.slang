// Skybox fragment: samples the full-resolution environment cube * skybox intensity.
import globals;

[[vk::binding(7, 0)]] SamplerCube u_EnvironmentMap;

struct FIn { [[vk::location(0)]] float3 texCoord; };

[shader("fragment")]
float4 main(FIn i) : SV_Target
{
    float3 color = u_EnvironmentMap.SampleLevel(i.texCoord, 0.0).rgb * ubo.skyboxIntensity;
    return float4(color, 1.0);
}
