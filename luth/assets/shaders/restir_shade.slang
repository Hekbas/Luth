// ReSTIR DI final shading. Reads each pixel's resolved reservoir and writes the selected point light's
// contribution to the direct-lighting image. AsyncCompute.
//
// CONTRACT: this image stores DEMODULATED diffuse irradiance  E = Li * NdotL * W  (no albedo, no 1/PI).
// pbr.slang remodulates:  Lo += E * (albedo * (1-metallic) / PI). SVGF denoises E before remodulation.
// The spec output is the Fresnel-weighted lobe (F0 from the slim G-buffer, the forward pass's own reflectance) divided
// by the single-scatter specular albedo F0*A + B; pbr_shade multiplies back the surface's specAlbedo (which adds
// the multiple-scattering factor), so F0 and Fresnel cancel exactly and the denoiser sees a flat signal.
// Both outputs' ALPHA carries reservoir confidence saturate(M / confidenceNorm) for the SVGF reproject.
// Keep this contract in lockstep with pbr_shade.slang's read. see arch/rendering-pipeline.md
import globals;
import clamp_stats;
import restir_common;
import restir_di_target;
import brdf;                 // D_GGX / V_SmithGGXCorrelated + the albedo table (specular shade)

[[vk::binding(0, 1)]] ByteAddressBuffer g_Lights;
[[vk::binding(0, 2)]] Sampler2D u_SceneDepth;
[[vk::binding(1, 2)]] Sampler2D u_SlimNormal;
// Reads the final reservoir at b6 (spatial-reuse output, final visibility already folded into W), not b2;
// that same buffer then persists as next frame's temporal history.
[[vk::binding(6, 2)]] StructuredBuffer<Reservoir> reservoirs;
[[vk::binding(3, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> outDirectLighting;
[[vk::binding(7, 2)]] Sampler2D u_SlimRoughness;
[[vk::binding(8, 2)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> outDirectSpec;      // demodulated specular
[[vk::binding(9, 2)]] Sampler2D u_SlimF0;   // specular F0 (rgb), RGBA8 sRGB

struct PC
{
    float4x4 invViewProj;
    uint     candidateCount;
    uint     frameSeed;
    int      gbufferScale;
    int      dispatchW;
    int      dispatchH;
    float    diSpecClamp;    // luminance cap on the demodulated spec lobe (1/(4*NoV) blows up at grazing)
    uint2    _padGeomBDA;    // C++ RestirPC.geomTableBDA (initial pass only); keeps confidenceNorm at 96
    float    confidenceNorm; // reservoir M mapping to full denoiser confidence (output alpha)
};
[[vk::push_constant]] PC pc;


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

    float3 E = float3(0.0);
    float3 S = float3(0.0);   // demodulated specular (F0-free lobe)

    float depth = u_SceneDepth.Load(int3(GbufCoord(pixel), 0)).r;
    Reservoir r = reservoirs[flatIdx];
    if (depth < 1.0 && r.lightIndex != RESTIR_NO_LIGHT && r.W > 0.0)
    {
        float2 uv       = (float2(pixel) + 0.5) / float2(size);
        float2 uvR      = DejitterReconUV(uv, ubo.taaParams.zw);   // match reservoir recon; see globals
        float4 worldH   = mul(pc.invViewProj, float4(uvR * 2.0 - 1.0, depth, 1.0));
        float3 worldPos = worldH.xyz / worldH.w;
        float3 N        = OctDecode(u_SlimNormal.Load(int3(GbufCoord(pixel), 0)).rg);

        LightSample sl = ReSampleLight(g_Lights, r.lightIndex, r.uvPacked, worldPos);
        float3 L  = sl.L;
        float3 Li = sl.Li * UnpackTransmit(r.transmit);   // the final sample's glass colour (spatial pass)
        E = Li * max(dot(N, L), 0.0) * r.W;

        // Specular with the surface's Fresnel: S = Li*D*Vis*F(HoV)*NoL*W.
        float3 V     = normalize(ubo.cameraPos - worldPos);
        float  rough = u_SlimRoughness.Load(int3(GbufCoord(pixel), 0)).r;
        float3 H     = normalize(V + L);
        float  NoV   = max(dot(N, V), 1.0e-4);
        float  NoL   = max(dot(N, L), 0.0);
        float3 F0    = u_SlimF0.Load(int3(GbufCoord(pixel), 0)).rgb;
        S = Li * (D_GGX(N, H, rough) * V_SmithGGXCorrelated(NoV, max(NoL, 1.0e-4), rough * rough) * NoL)
              * F_Schlick(max(dot(H, V), 0.0), F0) * r.W;

        // A2: emissive triangles are geometry, so RT reflections already trace their glossy image below the
        // roughness cutoff. Route a triangle emitter's spec complementarily to the reflection composite
        // (which weights by 1 - smoothstep) so the two never double-count on a glossy surface. Point lights
        // are not geometry -> keep full spec; diffuse E carries no reflection overlap and is never scaled.
        if ((r.lightIndex & LIGHT_TYPE_TRI) != 0u && ubo.reflParams.x > 0.5)
            S *= smoothstep(ubo.reflParams.y, ubo.reflParams.z, rough);

        // Cap the grazing spec spike before the denoiser smears it; diffuse is left to the boiling filter.
        S = ClampAndReport(CLAMP_DI_SPEC, S, Luminance(S), pc.diSpecClamp);

        // Demodulate the roughness/view response AFTER the clamp (clamp semantics unchanged); the
        // denoiser filters the flat(ter) signal, pbr_shade.slang multiplies DiSpecRho back. With the
        // DiSpecular denoiser off the pair must be an exact no-op.
        float2 dfg = DfgLookup(NoV, rough);
        S /= max(F0 * dfg.x + dfg.y, float3(1.0e-2));
    }

    // Never poison SVGF / remodulation with a non-finite value (parity with the GI shade guard).
    if (any(isnan(E)) || any(isinf(E))) E = float3(0.0);
    if (any(isnan(S)) || any(isinf(S))) S = float3(0.0);

    // Alpha carries reservoir confidence for the motion-variant SVGF reproject's history-cap control
    // (empty / post-boil reservoirs re-converge fast). Both outputs share one reservoir -> one value.
    float conf = saturate(float(r.M) / max(pc.confidenceNorm, 1.0));
    outDirectLighting[pixel] = float4(E, conf);
    outDirectSpec[pixel]     = float4(S, conf);
}
