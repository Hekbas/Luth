// Infinite world-space grid (fractal LOD). Reconstructs the world ray per fragment, intersects Y=0, draws
// three crossfading grid decades. Reuses fullscreen vert. GridGlobals mirrors GlobalUniforms (Set 0 b0).
import globals;
import color;

[[vk::binding(1, 0)]] Sampler2D u_SceneDepth;

struct PC
{
    float4 axisXColor;
    float4 axisZColor;
    float4 gridColor;
    float  majorScale;
    float  fadeStart;
    float  fadeEnd;
    float  lineThickness;
    float2 jitter;
    int    transfer;   // the composite's display transfer (PostProcessSettings::displayTransfer)
};
[[vk::push_constant]] PC pc;

struct FIn { [[vk::location(0)]] float2 uv; };

float GridLine(float2 worldPos, float2 width, float scale, float thickness)
{
    float2 coord = worldPos / scale;
    float2 derivative = width / scale;
    float2 grid = abs(frac(coord - 0.5) - 0.5) / max(derivative, float2(1e-8));
    float line = min(grid.x, grid.y);
    return 1.0 - min(line / max(thickness, 0.001), 1.0);
}

float2 AxisMask(float2 p, float2 width, float thickness)
{
    float2 aa = width * thickness;
    float zAxis = 1.0 - smoothstep(0.0, aa.x, abs(p.x));
    float xAxis = 1.0 - smoothstep(0.0, aa.y, abs(p.y));
    return float2(xAxis, zAxis);
}

[shader("fragment")]
float4 main(FIn i) : SV_Target
{
    // The image under the grid is resolved: its pixel sits at the jittered ndc minus the offset ApplyJitter gave the projection.
    const float2 ndc     = i.uv * 2.0 - 1.0 - pc.jitter * 2.0 / ubo.viewportSize;
    const float3 nearRel = ClipToWorldRel(ubo.invViewProjRel, float3(ndc, 0.0));   // near to far: also right for orthographic
    const float3 rayDir  = normalize(ClipToWorldRel(ubo.invViewProjRel, float3(ndc, 1.0)) - nearRel);

    // The hit stays relative to the camera: world coordinates are too coarse for the depth and the line derivatives far out.
    if (abs(rayDir.y) < 1e-6) discard;
    const float t = -(ubo.cameraPos.y + nearRel.y) / rayDir.y;
    if (t < 0.0) discard;
    const float3 hitRel = nearRel + t * rayDir;
    const float2 hit    = ubo.cameraPos.xz + hitRel.xz;
    const float2 width  = fwidth(hitRel.xz);

    const float distXZ = length(hitRel.xz);
    if (distXZ > pc.fadeEnd) discard;

    const float4 gridClip = mul(ubo.viewProjRel, float4(hitRel, 1.0));
    const float  gridNdcZ = gridClip.z / gridClip.w;
    if (u_SceneDepth.Sample(i.uv).r < gridNdcZ) discard;

    float baseSize     = max(pc.majorScale, 0.001);
    float subdivisions = 10.0;
    float camHeight    = max(abs(ubo.cameraPos.y), 1e-3);
    float rawLod       = log(camHeight / baseSize) / log(subdivisions);
    float lodLevel     = max(rawLod, 1.0);
    float lodFade      = frac(lodLevel);
    float lvl          = floor(lodLevel);

    float lodF = baseSize * pow(subdivisions, lvl - 1.0);
    float lodM = baseSize * pow(subdivisions, lvl);
    float lodC = baseSize * pow(subdivisions, lvl + 1.0);

    float lineF = GridLine(hit, width, lodF, pc.lineThickness * 0.75);
    float lineM = GridLine(hit, width, lodM, pc.lineThickness * 1.0);
    float lineC = GridLine(hit, width, lodC, pc.lineThickness);

    float aF = lineF * pow(1.0 - lodFade, 2.0);
    float aM = lineM;
    float aC = lineC * lodFade;
    float lineAlpha = max(max(aF, aM), aC);

    float4 color = float4(pc.gridColor.rgb, lineAlpha * pc.gridColor.a);

    float2 axis = AxisMask(hit, width, pc.lineThickness * 1.25);
    color.rgb = lerp(color.rgb, pc.axisXColor.rgb, axis.x);
    color.a   = max(color.a, axis.x * pc.axisXColor.a);
    color.rgb = lerp(color.rgb, pc.axisZColor.rgb, axis.y);
    color.a   = max(color.a, axis.y * pc.axisZColor.a);

    float globalFade = 1.0 - smoothstep(pc.fadeStart, pc.fadeEnd, distXZ);
    float angleFade  = smoothstep(0.0, 0.5, abs(rayDir.y));
    color.a *= globalFade * angleFade;

    if (color.a <= 0.001) discard;
    // Drawn over the display-encoded output (after the composite), so encode the authored linear colour
    // with the composite's curve; blending in encoded space is the usual overlay convention.
    color.rgb = DisplayEncode(color.rgb, pc.transfer);   // composited over the encoded LDR image
    return color;
}
