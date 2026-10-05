// Max-depth pyramid (standard Z: far = 1) for the occlusion cull, as a float buffer. Level 0 is ceil(W/2) x ceil(H/2)
// over the depth image; level L+1 halves level L the same way. Texel t of level L is the max over source texels
// 2t and 2t+1 of the level below (the second clamped at an odd edge), so it covers pixels [t << (L+1), (t+1) << (L+1))
// clipped to the image: no source texel is ever skipped, which keeps the cull test conservative.
// One dispatch per level; the C++ side barriers between them.

[[vk::binding(0, 0)]] Texture2D<float> sceneDepth;

struct PC
{
    float* hzb;
    uint   srcOffset;
    uint   srcW;
    uint   srcH;
    uint   dstOffset;
    uint   dstW;
    uint   dstH;
    uint   fromDepth;
    uint   pad;
};
[[vk::push_constant]] PC pc;

float Src(uint x, uint y)
{
    x = min(x, pc.srcW - 1u);
    y = min(y, pc.srcH - 1u);
    if (pc.fromDepth != 0u) return sceneDepth.Load(int3(int(x), int(y), 0));
    return pc.hzb[pc.srcOffset + y * pc.srcW + x];
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= pc.dstW || tid.y >= pc.dstH) return;
    uint sx = tid.x * 2u, sy = tid.y * 2u;
    float d = max(max(Src(sx, sy), Src(sx + 1u, sy)), max(Src(sx, sy + 1u), Src(sx + 1u, sy + 1u)));
    pc.hzb[pc.dstOffset + tid.y * pc.dstW + tid.x] = d;
}
