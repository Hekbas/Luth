// ReSTIR GI initial 1-bounce path-sample generation (Ouyang 2021). Per pixel: reconstruct the primary
// hit x_v, cosine-sample one hemisphere direction, trace to the secondary hit x_s, shade its outgoing
// radiance L_o toward x_v (the shared hit lighting), store a GI reservoir (M=1). Reconnection Jacobian is applied
// later (temporal/spatial reuse), never here. AsyncCompute. see arch/rendering-pipeline.md
import globals;
import clamp_stats;
import restir_common;
import restir_gi_common;
import material;
import material_bindings_rt;   // FetchHitSurface + RtAlphaConfirm (Set 3 material, Set 4 bindless)
import brdf;                   // SurfaceBRDF
import hit_shading;
import sky;                    // full-resolution environment (Set 0 b7)
import visibility;             // TLAS (Set 0 b6)

static const bool GI_USE_SCAFFOLD_LO = false;   // debug: constant albedo + receiver-facing normal

// Set 1 b0: the light buffer (lights.slang). Set 2: scene depth + slim normal + GI reservoir (write).
[[vk::binding(0, 1)]] ByteAddressBuffer g_Lights;
[[vk::binding(0, 2)]] Sampler2D u_SceneDepth;
[[vk::binding(1, 2)]] Sampler2D u_SlimNormal;     // RG16F oct
[[vk::binding(2, 2)]] RWStructuredBuffer<GIReservoir> reservoirs;

// Virtual distance for a sky sample. Far enough that the reconnection Jacobian's dO/dN and
// cosN/cosO ratios both land at ~1 (a distant sample needs no reweighting between neighbours) and
// that the spatial pass's visibility ray toward samplePos becomes a real sky-occlusion test, while
// staying well inside f32 range (d2 ~ 1e10). samplePos is only ever used to derive a DIRECTION --
// neither GiTargetFunction nor restir_gi_shade applies 1/d^2 -- so the magnitude is free.
static const float GI_SKY_DIST = 1.0e5;

struct PC
{
    float4x4     invViewProj;
    uint         frameSeed;
    float        secondaryAlbedo;   // scaffold constant only
    float        maxIndirect;       // firefly clamp on L_o luminance
    int          gbufferScale;      // 1 = full-res; 2 = half-res GI (G-buffer reads remap to full)
    int          dispatchW;         // GI working (dispatch) resolution
    int          dispatchH;
    GtGeomEntry* geomTable;         // 64-bit handle; 0 before the first real TLAS build
};
[[vk::push_constant]] PC pc;

// Map a working-res pixel to the full-res G-buffer texel (depth/normal live at full res).
int2 GiGuide(int2 p)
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

    GIReservoir r; GIReservoirReset(r);

    float depth = u_SceneDepth.Load(int3(GiGuide(pixel), 0)).r;
    if (depth >= 1.0) { reservoirs[flatIdx] = r; return; }   // sky -> empty sample

    float2 octNv    = u_SlimNormal.Load(int3(GiGuide(pixel), 0)).rg;
    float3 Nv       = OctDecode(octNv);
    float2 uv       = (float2(pixel) + 0.5) / float2(size);
    float2 uvR      = DejitterReconUV(uv, ubo.taaParams.zw);   // un-jittered recon; see globals
    float4 worldH   = mul(pc.invViewProj, float4(uvR * 2.0 - 1.0, depth, 1.0));
    float3 worldPos = worldH.xyz / worldH.w;

    uint seed = PassSeed(flatIdx, pc.frameSeed, 3u);

    // Cosine-sample one bounce; pdf = cos/pi. Sequence the two stream draws into locals (argument
    // evaluation order is unspecified, so an inline float2(rand, rand) would pick u.x/u.y arbitrarily).
    float u0 = RandFromSeed(seed);
    float u1 = RandFromSeed(seed);
    float  pdf;
    float3 d = SampleCosHemisphere(Nv, float2(u0, u1), pdf);

    // Trace the bounce to the closest hit (no terminate flag -> committed = nearest).
    float  tMin   = ubo.rtShadowParams.y;
    float3 origin = worldPos + Nv * ubo.rtShadowParams.z + d * tMin;
    RayDesc ray; ray.Origin = origin; ray.TMin = tMin; ray.Direction = d; ray.TMax = 1.0e30;
    RayQuery<RAY_FLAG_NONE> rq;
    rq.TraceRayInline(topLevelAS, RAY_FLAG_NONE, GT_VIS_ALL, ray);
    RtConfirmAlphaCandidates(rq, pc.geomTable);
    if (rq.CommittedStatus() == COMMITTED_NOTHING)
    {
        // Sky on miss. Dropping it was why lowering iblIntensity went dark instead of handing the
        // environment to GI: the UNOCCLUDED EvalIblAmbient term was the only sky->diffuse path, so a
        // sunlit courtyard showed bright sky through its arches lighting nothing. path_trace and
        // rt_reflections already sample env here; GI was the one consumer that discarded it.
        // Scaled by iblIntensity (the lighting weight), not skyboxIntensity (the backdrop weight).
        // pbr_shade subtracts ibl.diffuseIBL when GI is on so the sky is not counted twice.
        float3 Lsky = SkyRadiance(d);

        // Same generation-time clamp the hit path applies: an env map's sun disk is a small very bright
        // solid angle, which is a firefly under cosine sampling. NOTE this now bounds overall sky
        // brightness too, so maxIndirect (default 10) may need raising for a bright environment.
        Lsky = ClampAndReport(CLAMP_GI, Lsky, Luminance(Lsky), pc.maxIndirect);

        float3 xs    = worldPos + d * GI_SKY_DIST;
        float  pHat  = GiTargetFunction(xs, Lsky, worldPos, Nv);
        float  w     = (pdf > 0.0) ? pHat / pdf : 0.0;
        GIReservoirUpdate(r, xs, Lsky, OctEncode(-d), w, 0.5);   // virtual surface faces the receiver
        GIReservoirFinalize(r, pHat);
        r.age             = 0u;
        r.visPos          = worldPos;
        r.visNormalPacked = f32tof16(octNv.x) | (f32tof16(octNv.y) << 16);

        reservoirs[flatIdx] = r;
        return;
    }
    float  t  = rq.CommittedRayT();
    float3 xs = origin + d * t;

    // Secondary surface: the geometric normal drives ray offsets and the normal stored in the reservoir (the
    // reconnection Jacobian wants the stable one); the shading normal drives the BSDF, as in the path tracer.
    // L_o toward x_v: emission unless x_s is a DI-owned emissive light (ReSTIR DI owns that emitter->x_v transport,
    // the MIS-free partition), plus the shared hit lighting with the surface's full BSDF at V = -d. Its continuation
    // ray takes emitters' emission only when NEE cannot sample them, so the light sample needs no MIS; the rest of
    // the path beyond x_s comes from the radiance cache. see arch/rendering-pipeline.md
    float3 ns;
    float3 Lo;
    if (GI_USE_SCAFFOLD_LO)
    {
        ns = normalize(worldPos - xs);
        Lo = float3(pc.secondaryAlbedo);
    }
    else
    {
        HitSurface hs = FetchHitSurface(pc.geomTable, rq.CommittedInstanceID(), rq.CommittedPrimitiveIndex(),
                                        rq.CommittedTriangleBarycentrics(), rq.CommittedObjectToWorld3x4(), d, xs);
        xs = hs.pos;
        ns = hs.ng;
        SurfaceBRDF surf = HitSurfaceBRDF(hs, -d);
        bool hitIsEmitter = GtIsEmissiveLight(pc.geomTable[rq.CommittedInstanceID()]);
        Lo = (hitIsEmitter ? float3(0.0) : hs.emission)
           + HitDirectLighting(g_Lights, pc.geomTable, xs, -d, hs, surf, seed)
           + HitIndirectLighting(g_Lights, pc.geomTable, xs, -d, hs, surf, seed);
    }

    // The path's one firefly control, on the secondary radiance before it enters spatiotemporal reuse (the
    // sky-on-miss branch above applies the same control to its sample).
    Lo = ClampAndReport(CLAMP_GI, Lo, Luminance(Lo), pc.maxIndirect);

    // Single-candidate reservoir; GIReservoirUpdate seeds the sample even at w=0 (a valid x_s; see
    // restir_gi_common). W -> 1/pdf when lit (target cancels in finalize), 0 when unlit.
    float pHat = GiTargetFunction(xs, Lo, worldPos, Nv);
    float w    = (pdf > 0.0) ? pHat / pdf : 0.0;
    GIReservoirUpdate(r, xs, Lo, OctEncode(ns), w, 0.5);
    GIReservoirFinalize(r, pHat);
    r.age             = 0u;
    r.visPos          = worldPos;                                       // self-carried receiver pos
    r.visNormalPacked = f32tof16(octNv.x) | (f32tof16(octNv.y) << 16);  // self-carried receiver normal

    reservoirs[flatIdx] = r;
}
