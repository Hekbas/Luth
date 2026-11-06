// The froxel fog grid and how a view ray reads it. Slices are logarithmic in view depth over the fog's own range
// (ubo.fogGrid: near, far, log(far / near), slice count), independent of the camera planes. Integrated texel i holds
// in-scatter and transmittance from the camera to the far face of slice i (slice 0 starts at the camera). Beyond the
// far face the medium is integrated in closed form along the ray (FogTail). see arch/rendering-pipeline.md
import globals;
import media;
import sky;

// Inverse of glm::perspectiveRH_ZO (Vulkan depth range 0..1).
public float FroxelDepthToViewZ(float ndcDepth, float nearZ, float farZ)
{
    return (nearZ * farZ) / (ndcDepth * (nearZ - farZ) + farZ);
}

// Continuous slice coordinate of a view depth: 0 at fogNear, N at fogFar (cell i spans [i, i + 1]).
public float FroxelSliceFromZ(float viewZ, float4 grid)
{
    return grid.w * log(max(viewZ, grid.x) / grid.x) / grid.z;
}

public float FroxelZFromSlice(float s, float4 grid)
{
    return grid.x * exp(s / grid.w * grid.z);
}

// Integrated (in-scatter, transmittance) at a view depth inside the grid. sliceOffset is a dither in slices.
public float4 FroxelLookup(Sampler3D integrated, float2 uv, float viewZ, float sliceOffset)
{
    const float4 grid  = ubo.fogGrid;
    const float  face1 = FroxelZFromSlice(1.0, grid);
    if (viewZ <= face1)
    {
        // Inside slice 0 (camera .. face 1): the integral grows ~linearly from nothing at the camera.
        const float4 v = integrated.SampleLevel(float3(uv, 0.5 / grid.w), 0.0);
        const float  f = saturate(viewZ / face1);
        return float4(v.rgb * f, lerp(1.0, v.a, f));
    }
    // Texel i sits at face i + 1, so a face coordinate s reads at (s - 1) + 0.5.
    const float s = clamp(FroxelSliceFromZ(viewZ, grid) + sliceOffset, 1.0, grid.w);
    return integrated.SampleLevel(float3(uv, (s - 0.5) / grid.w), 0.0);
}

// Mean sky radiance over the sphere: the last mip of each cube face, which subtend equal solid angles.
float3 SkyMeanRadiance()
{
    if (!SkyReady()) return float3(0.0);
    uint w, h, levels;
    u_EnvironmentMap.GetDimensions(0, w, h, levels);
    const float lod = float(max(levels, 1u) - 1u);
    float3 sum = u_EnvironmentMap.SampleLevel(float3( 1, 0, 0), lod).rgb + u_EnvironmentMap.SampleLevel(float3(-1, 0, 0), lod).rgb
               + u_EnvironmentMap.SampleLevel(float3( 0, 1, 0), lod).rgb + u_EnvironmentMap.SampleLevel(float3( 0,-1, 0), lod).rgb
               + u_EnvironmentMap.SampleLevel(float3( 0, 0, 1), lod).rgb + u_EnvironmentMap.SampleLevel(float3( 0, 0,-1), lod).rgb;
    return sum * (ubo.iblIntensity / 6.0);
}

// The global medium along any ray from o over distance dist (>= 1e29: to infinity), without the froxel grid.
// Transmittance is exact. In-scatter is unshadowed single scattering of the sun plus the sky's mean radiance
// (isotropic), integrated with 8 samples at equal transmittance steps: I = albedo * integral of J dT. Returns
// (in-scatter, transmittance).
public float4 FogSegment(float3 o, float3 dir, float dist)
{
    if (!MediumActive() || dist <= 0.0) return float4(0.0, 0.0, 0.0, 1.0);
    const Medium m = LoadMedium();
    const float  tau = (dist >= 1.0e29) ? OpticalDepthToInfinity(m, o, dir) : OpticalDepth(m, o, dir, dist);
    const float  T = exp(-tau);
    if (1.0 - T < 1.0e-6) return float4(0.0, 0.0, 0.0, T);

    const float3 sunE   = ubo.fogSun.rgb * ubo.fogSun.w;
    const float  phase  = PhaseHG(dot(ubo.sunToward.xyz, dir), m.g);
    const float3 skyAmb = SkyMeanRadiance() * ubo.fogScatter.w;
    float3 J = float3(0.0);
    for (int j = 0; j < 8; ++j)
    {
        const float Tj = 1.0 - (1.0 - T) * ((float(j) + 0.5) / 8.0);
        const float tj = DistanceAtOpticalDepth(m, o, dir, -log(Tj));
        const float3 xj = o + dir * max(tj, 0.0);
        J += sunE * phase * SunTransmittance(xj) + skyAmb;
    }
    return float4(m.albedo * (1.0 - T) * (J / 8.0) * ubo.fogScatter.x, T);
}

// The medium beyond the grid, from distance t0 to t1 along the camera ray (t1 >= 1e29: to infinity).
public float4 FogTail(float3 dir, float t0, float t1)
{
    return FogSegment(ubo.cameraPos + dir * t0, dir, (t1 >= 1.0e29) ? t1 : t1 - t0);
}

// Fog along a camera ray ending at view depth viewZ (sky: viewZ <= 0): (in-scatter, transmittance), composed so the
// lit result is color * T + S. dir is the world ray direction, rayPerZ its length per unit view depth.
public float4 FogAlongRay(Sampler3D integrated, float2 uv, float3 dir, float rayPerZ, float viewZ, float sliceOffset)
{
    const float far  = ubo.fogGrid.y;
    const bool  sky  = viewZ <= 0.0;
    const float zIn  = sky ? far : min(viewZ, far);
    float4 f = FroxelLookup(integrated, uv, zIn, sliceOffset);
    if (sky || viewZ > far)
    {
        const float4 tail = FogTail(dir, far * rayPerZ, sky ? 1.0e30 : viewZ * rayPerZ);
        f.rgb += f.a * tail.rgb;
        f.a   *= tail.a;
    }
    return f;
}
