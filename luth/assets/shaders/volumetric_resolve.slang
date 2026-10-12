// Volumetric fog temporal filter, before integration (Hillaire 2015): blends this frame's jittered, stochastic
// (S, sigma_t) froxel sample with the history reprojected to the froxel centre through last frame's
// un-jittered view and fog grid. These are point quantities in world space, so reprojection is exact up to the
// trilinear fetch. No neighbourhood clamp: the per-frame noise is the signal being averaged. Fresh on a view reset or
// off-grid. A sample the inject marked as hidden behind its pixel's surface (alpha = -1 - sigma_t) leaves the history
// as it was.
// see arch/rendering-pipeline.md
import globals;
import froxel;

[[vk::binding(0, 1)]] Sampler3D u_VolScratch;     // this frame's inject output (S, sigma_t)
[[vk::binding(1, 1)]] Sampler3D u_VolPrev;        // previous filtered (S, sigma_t)
[[vk::binding(2, 1)]] [[vk::image_format("rgba16f")]] RWTexture3D<float4> u_VolCurr;

struct PC
{
    float4x4 invView;
    uint     volDimX, volDimY, volDimZ;
    uint     historyValid;   // 0: the view reset this render (ViewHistory); take the fresh sample
};
[[vk::push_constant]] PC pc;

[shader("compute")]
[numthreads(8, 8, 4)]
void main(uint3 tid : SV_DispatchThreadID)
{
    const uint3 dim = uint3(pc.volDimX, pc.volDimY, pc.volDimZ);
    if (any(tid >= dim)) return;

    float4 fresh = u_VolScratch.Load(int4(tid, 0));
    const bool hidden = fresh.a < 0.0;
    if (hidden) fresh.a = -1.0 - fresh.a;
    float4 result = fresh;

    const float alpha = ubo.fogFrame.w;
    if (pc.historyValid != 0u && alpha < 1.0)
    {
        const float3 cell  = float3(tid) + 0.5;
        const float2 uv    = cell.xy / float2(dim.xy);
        const float  viewZ = FroxelZFromSlice(cell.z, ubo.fogGrid);
        const float2 ndcXY = uv * 2.0 - 1.0;
        const float3 vsPos = float3(ndcXY.x * viewZ / ubo.projection[0][0], ndcXY.y * viewZ / ubo.projection[1][1], -viewZ);
        const float3 x     = mul(pc.invView, float4(vsPos, 1.0)).xyz;

        const float4 clip = mul(ubo.prevViewProjection, float4(x, 1.0));
        if (clip.w > 1.0e-4)
        {
            // prevViewProjection carries last frame's TAA jitter; the froxel grid does not.
            float2 prevUV = (clip.xy / clip.w) * 0.5 + 0.5;
            // ApplyJitter shifts a point's uv by -jitter / size (slim_gbuffer's motion de-jitter adds it back too).
            if (ubo.viewportSize.x > 0.0) prevUV += ubo.prevJitter.xy / ubo.viewportSize;
            const float4 pg = ubo.prevFogGrid;
            const float  sPrev = FroxelSliceFromZ(clip.w, pg);   // perspective clip.w = view depth
            if (all(prevUV >= 0.0) && all(prevUV <= 1.0) && clip.w >= pg.x && clip.w <= pg.y)
            {
                float4 hist = u_VolPrev.SampleLevel(float3(prevUV, sPrev / pg.w), 0.0);
                hist.rgb *= ubo.exposureParams.y;   // pre-exposure change; sigma_t is unitless
                if (all(hist == hist) && all(abs(hist) < 60000.0))   // a non-finite history is no history
                    result = hidden ? hist : lerp(hist, fresh, alpha);
            }
        }
    }
    u_VolCurr[tid] = result;
}
