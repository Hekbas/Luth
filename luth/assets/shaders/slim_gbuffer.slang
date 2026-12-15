// Slim G-buffer fragment: the surface authority for the screen-space RT passes. Runs the same decode the forward
// pass shades with (graph variant via the registry, finished normal, vertex colour, geometric specular AA) and writes
// oct normal (RG16F) + roughness (R8) + NDC motion (RG16F) + material ID (R16U) + specular F0 (RGBA8 sRGB). Cutout
// alpha-tests the holes so RT shadow/reflection recon + GTAO sample the surface behind. see arch/rendering-pipeline.md
import globals;
import material;
import material_bindings_raster;   // GetMaterial + RasterFetch + SpecularAA (Set 1 bindless, Set 2 material SSBO)
import mat_graph_registry;         // EvalGraphVariant: stock decode (variant 0) or the project's graph override

struct FIn
{
    [[vk::location(0)]] float2 uv0;
    [[vk::location(1)]] float2 uv1;
    [[vk::location(2)]] float3 T;
    [[vk::location(3)]] float3 B;
    [[vk::location(4)]] float3 N;
    [[vk::location(5)]] float4 currClip;
    [[vk::location(6)]] float4 prevClip;
    [[vk::location(7)]] nointerpolation uint materialIndex;
    [[vk::location(8)]] float4 color;      // per-vertex colour (linear RGBA)
    [[vk::location(9)]] float3 worldPos;   // graph context (WorldPos / ViewDir nodes)
};

struct FOut
{
    [[vk::location(0)]] float2 normal     : SV_Target0;   // RG16F oct
    [[vk::location(1)]] float  roughness  : SV_Target1;   // R8
    [[vk::location(2)]] float2 motion     : SV_Target2;   // RG16F NDC delta
    [[vk::location(3)]] uint   materialID : SV_Target3;   // R16U
    [[vk::location(4)]] float4 specularF0 : SV_Target4;   // RGBA8 sRGB: SurfaceF0 (rgb)
};

// Karis 2014 octahedral encode -> [0,1] for RG16F.
float2 OctEncode(float3 n)
{
    n /= (abs(n.x) + abs(n.y) + abs(n.z));
    float2 enc = (n.z >= 0.0) ? n.xy : (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return enc * 0.5 + 0.5;
}

[shader("fragment")]
FOut main(FIn i, bool frontFacing : SV_IsFrontFace)
{
    FOut o;
    GPUMaterialData m = GetMaterial(i.materialIndex);
    RasterFetch rf;
    rf.mipBias     = RasterMipBias(m);
    rf.paramBase   = i.materialIndex * MAT_GRAPH_STRIDE;
    rf.texBase     = i.materialIndex * MAT_TEX_STRIDE;
    float3 viewDir = normalize(ubo.cameraPos - i.worldPos);
    rf.worldPos    = i.worldPos;
    rf.viewDir     = viewDir;
    rf.time        = ubo.time;
    rf.ndotv       = saturate(dot(normalize(i.N), viewDir));
    rf.worldNormal = normalize(i.N);
    rf.tangentViewDir = float3(dot(viewDir, i.T), dot(viewDir, i.B), dot(viewDir, normalize(i.N)));
    MaterialInputs mi = EvalGraphVariant<RasterFetch>(GraphVariant(m.flags), m, i.uv0, i.uv1, rf);
    mi.baseColor *= i.color;   // vertex colour, as the forward pass applies it

    // Cutout alpha test (opaque carries alphaCutoff == 0 and never discards): the forward pass's exact test.
    if (mi.baseColor.a < m.alphaCutoff) discard;

    float3 N = FinishShadingNormal<RasterFetch>(mi, m, i.uv0, i.uv1, i.T, i.B, i.N, true, rf);
    if (!frontFacing) N = -N;   // back face of a double-sided material
    o.normal = OctEncode(N);

    o.roughness  = SpecularAA(mi.roughness, N, ubo.specAaParams.xy);
    o.specularF0 = float4(SurfaceF0(mi), 1.0);

    // Motion in NDC: source-side de-jittered so the attachment carries pure scene displacement.
    float2 jitterCurr = ubo.taaParams.zw  * 2.0 / ubo.viewportSize;
    float2 jitterPrev = ubo.prevJitter.xy * 2.0 / ubo.viewportSize;
    float2 currNDC = i.currClip.xy / i.currClip.w;
    float2 prevNDC = i.prevClip.xy / i.prevClip.w;
    o.motion = (currNDC + jitterCurr) - (prevNDC + jitterPrev);

    o.materialID = i.materialIndex & 0xFFFFu;
    return o;
}
