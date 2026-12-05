// Packed primary-surface guides for a denoiser with a fixed input format, at the internal extent:
//   viewZ           linear view depth. Sky takes a finite value past any denoising range: an INF would turn into a NaN
//                   in the filter's depth differences.
//   normalRoughness the layout NRD decodes for R10G10B10A2 with linear roughness: the world normal on an octahedron
//                   turned by 45 degrees (xy), and in z the roughness signed by the normal's z (the lower hemisphere).
//                   The 2-bit alpha is its material id, unused here.
import globals;
import svgf_common;

[[vk::binding(0, 1)]] Sampler2D u_Depth;
[[vk::binding(1, 1)]] Sampler2D u_Normal;   // slim oct normal
[[vk::binding(2, 1)]] Sampler2D u_Rough;    // slim perceptual roughness
[[vk::binding(3, 1)]] [[vk::image_format("r32f")]]     RWTexture2D<float>  outViewZ;
[[vk::binding(4, 1)]] [[vk::image_format("rgb10_a2")]] RWTexture2D<float4> outNormalRoughness;

static const float SKY_VIEW_Z    = 1.0e6;
static const float MIN_ROUGHNESS = 1.5 / 512.0;   // below this the sign in z would round away

float4 PackNormalRoughness(float3 N, float roughness)
{
    N /= abs(N.x) + abs(N.y) + abs(N.z);
    const float r = max(saturate(roughness), MIN_ROUGHNESS);
    return float4(0.5 * (N.x + N.y) + 0.5, 0.5 * (N.y - N.x) + 0.5, (N.z < 0.0 ? -r : r) * 0.5 + 0.5, 0.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    const int2 pixel = int2(tid.xy);
    if (any(pixel >= int2(ubo.viewportSize))) return;

    const float depth = u_Depth.Load(int3(pixel, 0)).r;
    if (depth >= 1.0)
    {
        outViewZ[pixel]           = SKY_VIEW_Z;
        outNormalRoughness[pixel] = PackNormalRoughness(float3(0.0, 0.0, 1.0), 1.0);
        return;
    }
    outViewZ[pixel]           = SvgfLinearizeDepth(depth);
    outNormalRoughness[pixel] = PackNormalRoughness(SvgfOctDecode(u_Normal.Load(int3(pixel, 0)).rg),
                                                    u_Rough.Load(int3(pixel, 0)).r);
}
