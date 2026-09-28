// ReSTIR DI initial candidate generation (Bitterli 2020). Per pixel: RIS over M candidates drawn from the one
// power table over every local light and emissive triangle (unshadowed combined diffuse+spec target), then ONE
// shadow ray to the selected sample through the shared visibility entry. Writes a per-pixel reservoir;
// restir_shade consumes it. AsyncCompute.
// see arch/rendering-pipeline.md
import globals;
import restir_common;       // Reservoir + PCG/oct + the light model
import restir_di_target;    // RestirTargetPdf
import material;
import material_bindings_rt; // RtAlphaConfirm (Set 3 material, Set 4 bindless)
import visibility;
[[vk::binding(0, 1)]] ByteAddressBuffer g_Lights;
[[vk::binding(0, 2)]] Sampler2D u_SceneDepth;
[[vk::binding(1, 2)]] Sampler2D u_SlimNormal;     // RG16F oct
[[vk::binding(2, 2)]] RWStructuredBuffer<Reservoir> reservoirs;
[[vk::binding(7, 2)]] Sampler2D u_SlimRoughness;  // combined diffuse+spec target

struct PC
{
    float4x4     invViewProj;
    uint         candidateCount;   // M
    uint         frameSeed;
    int          gbufferScale;      // 1 = full-res; 2 = half-res DI (G-buffer reads remap to full)
    int          dispatchW;         // DI working (dispatch) resolution
    int          dispatchH;
    GtGeomEntry* geomTable;
};
[[vk::push_constant]] PC pc;

// Map a working-res pixel to the full-res G-buffer texel (depth/normal/roughness live at full res).
int2 GbufCoord(int2 p)
{
    if (pc.gbufferScale == 1) return p;
    float2 uv   = (float2(p) + 0.5) / float2(pc.dispatchW, pc.dispatchH);
    int2   full = int2(ubo.viewportSize);
    return clamp(int2(uv * float2(full)), int2(0), full - int2(1));
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    int2 pixel = int2(tid.xy);
    int2 size  = int2(pc.dispatchW, pc.dispatchH);
    if (pixel.x >= size.x || pixel.y >= size.y) return;
    uint flatIdx = uint(pixel.y) * uint(size.x) + uint(pixel.x);

    Reservoir r; ReservoirReset(r);

    float depth = u_SceneDepth.Load(int3(GbufCoord(pixel), 0)).r;
    if (depth >= 1.0 || LightAliasCount(g_Lights) == 0u) { reservoirs[flatIdx] = r; return; }   // sky / no lights

    float2 uv       = (float2(pixel) + 0.5) / float2(size);
    float2 uvR      = DejitterReconUV(uv, ubo.taaParams.zw);   // un-jittered recon; see globals
    float4 worldH   = mul(pc.invViewProj, float4(uvR * 2.0 - 1.0, depth, 1.0));
    float3 worldPos = worldH.xyz / worldH.w;
    float3 N        = OctDecode(u_SlimNormal.Load(int3(GbufCoord(pixel), 0)).rg);
    float3 V        = normalize(ubo.cameraPos - worldPos);
    float  rough    = u_SlimRoughness.Load(int3(GbufCoord(pixel), 0)).r;

    uint seed = PcgHash(flatIdx ^ pc.frameSeed);
    uint M    = max(pc.candidateCount, 1u);

    // RIS candidates from the unified power table; locals and triangles carry a quantised sample uv.
    for (uint i = 0u; i < M; ++i)
    {
        uint lightIndex; uint uvPacked; float invSourcePdf;
        DrawLightCandidate(g_Lights, seed, lightIndex, uvPacked, invSourcePdf);
        LightSample s = ReSampleLight(g_Lights, lightIndex, uvPacked, worldPos);
        float pHat    = (invSourcePdf > 0.0) ? RestirTargetPdf(N, V, s.L, s.Li, rough) : 0.0;
        ReservoirUpdate(r, lightIndex, uvPacked, pHat, pHat * invSourcePdf, RandFromSeed(seed));
    }
    ReservoirFinalize(r);

    // Visibility of the selected sample: fold into W (occluded -> 0). Lights that cast no shadow skip the ray.
    if (r.lightIndex != RESTIR_NO_LIGHT && r.W > 0.0 && LightCastsShadow(g_Lights, r.lightIndex))
    {
        LightSample s = ReSampleLight(g_Lights, r.lightIndex, r.uvPacked, worldPos);
        RtAlphaConfirm alpha; alpha.geomTable = pc.geomTable;
        if (!Visible(alpha, worldPos, N, s.L, ShadowTMax(LightSampleIsArea(g_Lights, r.lightIndex), s.dist))) r.W = 0.0;
    }

    reservoirs[flatIdx] = r;
}
