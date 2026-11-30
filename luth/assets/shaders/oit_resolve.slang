// PPLL resolve: walk each pixel's node list, exact-sort the K nearest, order-independently merge the
// tail, under-composite front-to-back. Pixel = C + background * T with a coloured T. The blend (src=ONE
// dst=SRC_ALPHA) passes one grey share; the rest of T reads the pre-transparent scene copy, which is that background.
import oit_common;

[[vk::binding(0, 0)]] [[vk::image_format("r32ui")]] RWTexture2D<uint> oitHeads;
[[vk::binding(1, 0)]] ByteAddressBuffer g_Nodes;
[[vk::binding(2, 0)]] Sampler2D u_Backdrop;

struct PC { uint maxK; };
[[vk::push_constant]] PC pc;

static const uint OIT_MAX_K = 16u;

struct FOut
{
    [[vk::location(0)]] float4 color    : SV_Target0;
    [[vk::location(1)]] uint   entityID : SV_Target1;
};

OITNode LoadNode(uint it)
{
    const uint base = OitNodeOffset(it);
    const uint4 n = g_Nodes.Load4(base);
    OITNode o;
    o.color = n.x; o.through = n.y; o.depthAlpha = n.z; o.entityID = n.w; o.next = g_Nodes.Load(base + 16u);
    return o;
}

[shader("fragment")]
FOut main(float4 fragCoord : SV_Position)
{
    FOut o;
    int2 px   = int2(fragCoord.xy);
    uint head = oitHeads[px];
    if (head == OIT_EMPTY) discard;

    uint  keys  [OIT_MAX_K];
    uint  colors[OIT_MAX_K];
    uint  passes[OIT_MAX_K];
    uint  nearestEntity = 0u;
    uint  kept = 0u;
    float3 tailColor = float3(0.0);
    float3 tailTrans = float3(1.0);

    const uint K = min(pc.maxK, OIT_MAX_K);

    for (uint it = head, guard = 0u; it != OIT_EMPTY && guard < 1024u; ++guard)
    {
        OITNode n = LoadNode(it);
        it = n.next;

        if (kept < K)
        {
            uint i = kept;
            while (i > 0u && keys[i - 1u] > n.depthAlpha)
            {
                keys[i] = keys[i - 1u]; colors[i] = colors[i - 1u]; passes[i] = passes[i - 1u];
                --i;
            }
            keys[i] = n.depthAlpha; colors[i] = n.color; passes[i] = n.through;
            if (i == 0u) nearestEntity = n.entityID;
            ++kept;
        }
        else if (n.depthAlpha < keys[K - 1u])
        {
            tailColor += OitUnpackRGB9E5(colors[K - 1u]);
            tailTrans *= OitUnpackThrough(passes[K - 1u]);
            uint i = K - 1u;
            while (i > 0u && keys[i - 1u] > n.depthAlpha)
            {
                keys[i] = keys[i - 1u]; colors[i] = colors[i - 1u]; passes[i] = passes[i - 1u];
                --i;
            }
            keys[i] = n.depthAlpha; colors[i] = n.color; passes[i] = n.through;
            if (i == 0u) nearestEntity = n.entityID;
        }
        else
        {
            tailColor += OitUnpackRGB9E5(n.color);
            tailTrans *= OitUnpackThrough(n.through);
        }
    }

    float3 C = float3(0.0);
    float3 T = float3(1.0);
    for (uint i = 0u; i < kept; ++i)
    {
        C += T * OitUnpackRGB9E5(colors[i]);
        T *= OitUnpackThrough(passes[i]);
    }
    C += T * tailColor;
    T *= tailTrans;

    const float grey = min(T.r, min(T.g, T.b));
    if (any(T != grey.xxx)) C += u_Backdrop.Load(int3(px, 0)).rgb * (T - grey);
    o.color    = float4(C, grey);
    o.entityID = nearestEntity;
    return o;
}
