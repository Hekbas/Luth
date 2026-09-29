// Front-to-back march through the filtered (S, sigma_t) froxels, S = sigma_s * J. Each invocation walks one (x, y)
// column; texel i receives the in-scatter and transmittance from the camera to the far face of slice i (slice 0
// starts at the camera, see common/froxel.slang). CONTRACT (Hillaire 2015, energy-conserving step): accum += T * S *
// (1 - exp(-sigma_t dt)) / sigma_t, dt the ray length across the slice (not its view-depth extent).
// see arch/rendering-pipeline.md
[[vk::binding(0, 0)]] Sampler3D u_Filtered;   // (S, sigma_t) from the resolve
[[vk::binding(1, 0)]] [[vk::image_format("rgba16f")]] RWTexture3D<float4> u_Integrated;

struct PC
{
    float4 grid;      // fog grid: near, far, log(far / near), slice count
    float4 tanHalf;   // xy = tan of the half-FOV in x / y (0 for orthographic)
    uint   volDimX, volDimY, volDimZ, _pad;
};
[[vk::push_constant]] PC pc;

float FaceZ(float s) { return pc.grid.x * exp(s / pc.grid.w * pc.grid.z); }

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= pc.volDimX || tid.y >= pc.volDimY) return;

    const float2 ndc     = (float2(tid.xy) + 0.5) / float2(pc.volDimX, pc.volDimY) * 2.0 - 1.0;
    const float  rayPerZ = length(float3(ndc * pc.tanHalf.xy, 1.0));

    float3 accum = float3(0.0);
    float  T     = 1.0;
    float  zPrev = 0.0;
    for (uint z = 0u; z < pc.volDimZ; ++z)
    {
        const float  zFace = FaceZ(float(z) + 1.0);
        const float  dt    = (zFace - zPrev) * rayPerZ;
        zPrev = zFace;
        const float4 m     = u_Filtered.Load(int4(int3(tid.xy, int(z)), 0));
        const float  sigT  = max(m.a, 0.0);
        const float  stepT = exp(-sigT * dt);
        accum += T * ((sigT > 1.0e-7) ? m.rgb * ((1.0 - stepT) / sigT) : m.rgb * dt);
        T     *= stepT;
        u_Integrated[uint3(tid.xy, z)] = float4(accum, T);
    }
}
