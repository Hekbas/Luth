// Skybox fragment: the full-resolution environment cube * sky intensity, plus the analytic sun disk (display only).
import globals;

[[vk::binding(7, 0)]] SamplerCube u_EnvironmentMap;

struct FIn { [[vk::location(0)]] float3 texCoord; };

[shader("fragment")]
float4 main(FIn i) : SV_Target
{
    const float3 w = normalize(i.texCoord);
    float3 color = u_EnvironmentMap.SampleLevel(SkyDir(w), 0.0).rgb * ubo.skyboxIntensity + SunDisk(w);
    return float4(color, 1.0);
}
