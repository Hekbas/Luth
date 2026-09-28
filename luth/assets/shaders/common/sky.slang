// The environment as a light source for ray-traced paths: every ray that escapes the scene reads the full-resolution
// sky here, so GI, reflections, hit shading and the path tracer see one sky. see arch/rendering-pipeline.md
import globals;

// Set 0 b7: full-resolution environment cube; partially bound, valid once ubo.skyParams.w = 1.
[[vk::binding(7, 0)]] public SamplerCube u_EnvironmentMap;

public bool SkyReady() { return ubo.skyParams.w > 0.5; }

// Sky radiance lighting the scene along a world direction (the iblIntensity-weighted environment).
public float3 SkyRadiance(float3 dir)
{
    return SkyReady() ? u_EnvironmentMap.SampleLevel(SkyDir(dir), 0.0).rgb * ubo.iblIntensity : float3(0.0);
}

// What a camera ray that escapes sees: the backdrop weight plus the visible sun disk.
public float3 SkyBackdrop(float3 dir)
{
    return SkyReady() ? u_EnvironmentMap.SampleLevel(SkyDir(dir), 0.0).rgb * ubo.skyboxIntensity + SunDisk(dir)
                      : float3(0.0);
}
