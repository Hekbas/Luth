// Forward+ light-to-cluster assignment. One invocation per cluster: every local light's range sphere vs the
// cluster's view-space AABB; InterlockedAdd reserves a contiguous LightIndex range; the grid gets (offset, count)
// of stable local-light slots. Standalone Set 0. see arch/rendering-pipeline.md
import lights;

static const uint TILES_X = 16u, TILES_Y = 9u, SLICES_Z = 48u;
static const uint NUM_CLUSTERS = TILES_X * TILES_Y * SLICES_Z;
static const uint MAX_LIGHTS_PER_CLUSTER = 128u;

struct ClusterAABB { float4 minView; float4 maxView; };

[[vk::binding(0, 0)]] ByteAddressBuffer g_Lights;                       // the light buffer (lights.slang layout)
[[vk::binding(1, 0)]] StructuredBuffer<ClusterAABB> clusters;
[[vk::binding(2, 0)]] RWStructuredBuffer<uint2> grid;
[[vk::binding(3, 0)]] RWStructuredBuffer<uint> indices;
[[vk::binding(4, 0)]] RWStructuredBuffer<uint> counter;

struct PC
{
    float4x4 view;
    uint     localLightCount;
    uint     _pad1;
    uint     maxLightsPerCluster;
    uint     _pad;
};
[[vk::push_constant]] PC pc;

// points[] entry j: position@(48+j*32), range@(+12). Spots alias the same layout (pos+range first 16 B).
[shader("compute")]
[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    uint clusterID = tid.x;
    if (clusterID >= NUM_CLUSTERS) return;

    float3 cMin = clusters[clusterID].minView.xyz;
    float3 cMax = clusters[clusterID].maxView.xyz;

    uint local[MAX_LIGHTS_PER_CLUSTER];
    uint localCount = 0u;

    // Every live local light whose range sphere touches the cluster; the index is its stable slot. A rect or disk
    // windows range around each sampled point, so its sphere grows by the emitter's bounding radius.
    for (uint i = 0u; i < pc.localLightCount; ++i)
    {
        LocalLightData l = LoadLocalLight(g_Lights, i);
        if (LocalLightType(l) == LOCAL_LIGHT_NONE) continue;
        float3 posVS = mul(pc.view, float4(l.position, 1.0)).xyz;
        float3 closest = clamp(posVS, cMin, cMax);
        float3 d = posVS - closest;
        float reach = l.range + (LocalLightIsPlanar(l) ? l.radius : 0.0);
        if (dot(d, d) <= reach * reach && localCount < pc.maxLightsPerCluster)
        {
            local[localCount] = i;
            localCount += 1u;
        }
    }

    uint base = 0u;
    if (localCount > 0u) InterlockedAdd(counter[0], localCount, base);
    grid[clusterID] = uint2(base, localCount);
    for (uint k = 0u; k < localCount; ++k)
        indices[base + k] = local[k];
}
