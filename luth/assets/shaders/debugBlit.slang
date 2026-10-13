// Frame-debugger preview: the viewport's display transform (common/color) at exposure 1, so an intermediate
// radiance target reads the way the composite would show it.
import color;

[[vk::binding(0, 0)]] Sampler2D u_InputTexture;
struct FIn { [[vk::location(0)]] float2 uv; };
struct PC { int transfer; };   // the composite's display transfer
[[vk::push_constant]] PC pc;

[shader("fragment")]
float4 main(FIn i) : SV_Target
{
    const float3 hdr = u_InputTexture.Sample(i.uv).rgb;
    return float4(DisplayTransform(hdr, LOOK_NONE, 1.0, 1.0, 1.0, pc.transfer), 1.0);
}
