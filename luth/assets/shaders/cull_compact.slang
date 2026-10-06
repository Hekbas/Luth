// Order-preserving compaction of cull_instances.slang's flags into indirect draws. One workgroup per bucket walks
// the bucket's items in item order with a workgroup prefix sum, so the k-th surviving item lands at command k and
// the draw order equals the CPU order: coplanar ties resolve the same way every run (an atomic append would not).
// Writes every bucket's count each dispatch, so no count buffer clear is needed.
//   phase 0: EARLY list.   phase 1: LATE and MAIN lists.
// CONTRACT: list l of bucket b occupies commands [l * itemCapacity + first(b), + count(b)); counts[l * bucketCapacity + b].

struct GPUObjectData
{
    float4x4 model;
    float4x4 prevModel;
    float4   boundingSphere;
    uint     materialIndex;
    uint     shadeMode;
    uint     entityID;
    uint     boneOffset;
    uint     indexCount;
    uint     firstIndex;
    int      vertexOffset;
    uint     prevBoneOffset;
    uint2    deformedBdaCurr;
    uint2    deformedBdaPrev;
};

struct CullItem
{
    uint   object;
    uint   slot;
    uint   bucket;
    uint   flags;
    float4 boxMin;
    float4 boxMax;
};

struct DrawCommand
{
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int  vertexOffset;
    uint firstInstance;
};

// Per-view counters for the harness, summed over the frame (host-visible ring slot, zeroed by the CPU).
struct CullStats
{
    uint draws[3];      // early, late, main
    uint triangles[3];
    uint items;
    uint pad[7];
};

struct PC
{
    GPUObjectData* objects;
    CullItem*      items;
    uint2*         buckets;     // (first item, item count)
    uint*          flags;
    DrawCommand*   commands;
    uint*          counts;
    CullStats*     stats;       // null: no stats this frame
    uint           itemCapacity;
    uint           bucketCapacity;
    uint           phase;
    uint           pad;
};
[[vk::push_constant]] PC pc;

static const uint GROUP = 256u;
static const uint LIST_EARLY = 0u, LIST_LATE = 1u, LIST_MAIN = 2u;

// Exclusive prefix over the group by a shared-memory scan (Hillis-Steele, log2(256) = 8 steps): no subgroup size or
// layout assumption, so the order holds on any device. Both lists scan together, packed 16:16 (a chunk is 256 items).
groupshared uint gsScan[2][GROUP];
groupshared uint gsRun[2];
groupshared uint gsTris[2];

[shader("compute")]
[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 lid : SV_GroupThreadID)
{
    const uint b = gid.x;
    const uint2 bucket = pc.buckets[b];
    const uint t = lid.x;

    // Up to two lists per phase: (EARLY) or (LATE, MAIN).
    const uint listA = pc.phase == 0u ? LIST_EARLY : LIST_LATE;
    const uint bitA  = pc.phase == 0u ? 1u : 2u;
    const uint lists = pc.phase == 0u ? 1u : 2u;

    if (t == 0u) { gsRun[0] = 0u; gsRun[1] = 0u; gsTris[0] = 0u; gsTris[1] = 0u; }
    GroupMemoryBarrierWithGroupSync();

    for (uint base = 0u; base < bucket.y; base += GROUP)
    {
        const uint local = base + t;
        const uint item = bucket.x + local;
        const uint f = local < bucket.y ? pc.flags[item] : 0u;
        const uint takeA = (f & bitA) != 0u ? 1u : 0u;
        const uint takeB = (lists > 1u && (f & 4u) != 0u) ? 1u : 0u;   // MAIN (phase 1 only)

        uint ping = 0u;
        gsScan[0][t] = takeA | (takeB << 16);
        GroupMemoryBarrierWithGroupSync();
        for (uint off = 1u; off < GROUP; off <<= 1)
        {
            const uint v = gsScan[ping][t] + (t >= off ? gsScan[ping][t - off] : 0u);
            gsScan[ping ^ 1u][t] = v;
            ping ^= 1u;
            GroupMemoryBarrierWithGroupSync();
        }
        const uint inclusive = gsScan[ping][t];
        const uint total     = gsScan[ping][GROUP - 1u];
        const uint exclusive = inclusive - (takeA | (takeB << 16));

        [unroll] for (uint l = 0u; l < 2u; ++l)
        {
            const bool take = (l == 0u ? takeA : takeB) != 0u;
            if (!take) continue;
            const uint pos = gsRun[l] + ((exclusive >> (16u * l)) & 0xFFFFu);
            CullItem it = pc.items[item];
            GPUObjectData obj = pc.objects[it.object];
            DrawCommand c;
            c.indexCount    = obj.indexCount;
            c.instanceCount = 1u;
            c.firstIndex    = obj.firstIndex;
            c.vertexOffset  = obj.vertexOffset;
            c.firstInstance = it.object;
            const uint list = l == 0u ? listA : LIST_MAIN;
            pc.commands[list * pc.itemCapacity + bucket.x + pos] = c;
            InterlockedAdd(gsTris[l], obj.indexCount / 3u);   // integer sum: order-independent
        }
        GroupMemoryBarrierWithGroupSync();
        if (t == 0u) { gsRun[0] += total & 0xFFFFu; gsRun[1] += total >> 16; }
        GroupMemoryBarrierWithGroupSync();
    }

    if (t == 0u)
    {
        pc.counts[listA * pc.bucketCapacity + b] = gsRun[0];
        if (lists > 1u) pc.counts[LIST_MAIN * pc.bucketCapacity + b] = gsRun[1];
        if (pc.stats != nullptr)
        {
            [unroll] for (uint l = 0u; l < 2u; ++l)
            {
                if (l >= lists) break;
                const uint list = l == 0u ? listA : LIST_MAIN;
                if (gsRun[l] > 0u)  InterlockedAdd(pc.stats.draws[list], gsRun[l]);
                if (gsTris[l] > 0u) InterlockedAdd(pc.stats.triangles[list], gsTris[l]);
            }
            if (pc.phase == 1u) InterlockedAdd(pc.stats.items, bucket.y);
        }
    }
}
