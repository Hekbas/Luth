// Sun-shadow visibility: one 1-spp rayQuery per pixel toward the sun, writing an R8 mask the PBR pass
// samples when ShadowingMode == RtShadows. Cutout candidates (material_bindings_rt) carve alpha-tested holes.
// Occluded = the ray commits an alpha-passing hit before the sun; escapes = lit.
import globals;
import material;
import material_bindings_rt;   // RtAlphaConfirm
import visibility;             // TLAS (Set 0 b6) + the shared shadow-ray entry
import lights;

// Set 1 b0: the light buffer (only the sun read). Set 2: scene depth + slim normal + R8 mask output.
[[vk::binding(0, 1)]] ByteAddressBuffer g_Lights;
[[vk::binding(0, 2)]] Sampler2D u_SceneDepth;
[[vk::binding(1, 2)]] Sampler2D u_SlimNormal;     // RG16F oct (Karis 2014)
[[vk::binding(2, 2)]] [[vk::image_format("r8")]] RWTexture2D<float> outShadowMask;

struct PC { GtGeomEntry* geomTable; };            // cutout alpha-test material fetch; 0 = none
[[vk::push_constant]] PC pc;

// Inverse of slim_gbuffer.frag's OctEncode. Decodes [0,1] RG16F -> unit world-space normal.
float3 OctDecode(float2 enc)
{
    enc = enc * 2.0 - 1.0;
    float3 n = float3(enc.xy, 1.0 - abs(enc.x) - abs(enc.y));
    float t = max(-n.z, 0.0);
    n.x += (n.x >= 0.0) ? -t : t;
    n.y += (n.y >= 0.0) ? -t : t;
    return normalize(n);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    int2  pixel = int2(tid.xy);
    uint2 size;  outShadowMask.GetDimensions(size.x, size.y);
    if (pixel.x >= int(size.x) || pixel.y >= int(size.y)) return;

    // CastShadows=false sentinel: bias[0] < 0 means shadows globally off. Write fully-lit and bail.
    if (ubo.shadowBias.x < 0.0) { outShadowMask[uint2(pixel)] = 1.0; return; }

    float2 uv    = (float2(pixel) + 0.5) / float2(size);
    float  depth = u_SceneDepth.SampleLevel(uv, 0.0).r;
    if (depth >= 1.0) { outShadowMask[uint2(pixel)] = 1.0; return; }   // skybox / cleared depth

    // ubo.invViewProjection = Inverse(viewProjection) (GlobalSubsystem): depth->world; replaces the GLSL's
    // per-pixel inverse() Slang lacks. ubo.projection carries the Vulkan Y-flip, so plain uv*2-1 NDC works.
    float4 ndcPos   = float4(uv * 2.0 - 1.0, depth, 1.0);
    float4 worldH   = mul(ubo.invViewProjection, ndcPos);
    float3 worldPos = worldH.xyz / worldH.w;

    float3 N = OctDecode(u_SlimNormal.SampleLevel(uv, 0.0).rg);

    float3 L = normalize(-LoadDirLight(g_Lights).direction);
    if (dot(N, L) <= 0.0) { outShadowMask[uint2(pixel)] = 0.0; return; }   // backface; self-shadowed

    RtAlphaConfirm alpha; alpha.geomTable = pc.geomTable;
    outShadowMask[uint2(pixel)] = Visible(alpha, worldPos, N, L, 1.0e30) ? 1.0 : 0.0;
}
