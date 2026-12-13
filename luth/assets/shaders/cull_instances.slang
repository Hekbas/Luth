// Two-pass occlusion cull, one invocation per cull item (one per drawable in the opaque/cutout buckets).
//   phase 0 (early): an opaque prepass item visible last frame and inside the frustum draws before the HZB.
//   phase 1 (late):  every item is tested against the frustum and the HZB built from the early depth; its
//                    visibility is stored for the next frame; an opaque item not drawn early but visible now
//                    draws late; every visible item joins the main list (slim G-buffer + forward).
// Writes per-item flag bits only; cull_compact.slang turns them into ordered, compacted indirect draws.
//
// CONTRACT: conservative. An item is dropped only when all 8 corners of its box fail one clip plane, or when its
// nearest depth is behind the farthest depth of every HZB texel covering its screen rect. Last frame's visibility
// only chooses early vs late, never whether an item draws, so a stale or garbage visibility bit costs time only.
// CONTRACT: GPUObjectData mirrors DrawCommand.h (192 B); CullItem / CullView mirror GeometrySubsystem.h.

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
    uint   object;   // GPUObjectData index (the draw's firstInstance)
    uint   slot;     // stable instance slot: indexes the per-view visibility history
    uint   bucket;
    uint   flags;    // CULL_ITEM_*
    float4 boxMin;   // object space
    float4 boxMax;
};

struct CullView
{
    float4x4 viewProjRel;   // the jittered camera-relative matrix the depth was rasterized with
    float4   cameraPos;
    uint     width;
    uint     height;
    uint     hzbLevels;
    uint     slotCapacity;
    uint4    hzbLevel[16];  // x = float offset into the pyramid, y = width, z = height
};

static const uint CULL_ITEM_PREPASS = 1u;   // opaque: drawn by the depth prepass (occluder)

static const uint FLAG_EARLY = 1u;
static const uint FLAG_LATE  = 2u;
static const uint FLAG_MAIN  = 4u;

static const uint OPT_OCCLUSION      = 1u;   // HZB test on; off = frustum only (reference runs)
static const uint OPT_VIS_VALID      = 2u;   // visibility history allocated and written before
static const uint OPT_DEBUG_BIAS     = 4u;   // negative control: test against a depth 25 % nearer (must false-cull)

struct PC
{
    CullView*      view;
    GPUObjectData* objects;
    CullItem*      items;
    uint*          visibility;
    uint*          flags;
    float*         hzb;
    uint           itemCount;
    uint           phase;
    uint           options;
    uint           pad;
};
[[vk::push_constant]] PC pc;

// invariant: the same arithmetic as the depth prepass (WorldToClip in common/globals.slang): world, then relative to the
// camera, then clip. One absolute float32 matrix puts the corner over a thousand ulps off the raster at 250 m.
float4 CornerToClip(float4x4 model, float3 corner, out float worldStep)
{
    float3 world = mul(model, float4(corner, 1.0)).xyz;
    // Rounding follows the size of the terms, not of the sum: a mesh baked far from its pivot cancels in the product.
    float3 terms = mul(abs(model), float4(abs(corner), 1.0)).xyz;
    worldStep = max(terms.x, max(terms.y, terms.z)) * 5.0e-7;   // the float32 term of TexelRayOffset
    return mul(pc.view.viewProjRel, float4(world - pc.view.cameraPos.xyz, 1.0));
}

// Nearest depth and the conservative pixel rect of the box; false when it cannot be projected (a corner on or
// behind the camera plane or in front of the near plane), which the caller treats as visible.
bool ProjectBox(float4x4 model, float3 bmin, float3 bmax, out bool outside, out float zNear, out int4 rect)
{
    uint outMask = 0x3Fu;
    bool projectable = true;
    float2 lo = float2(1e30, 1e30), hi = float2(-1e30, -1e30);
    zNear = 1.0;
    [unroll] for (uint i = 0; i < 8; ++i)
    {
        float3 c = float3((i & 1u) != 0u ? bmax.x : bmin.x, (i & 2u) != 0u ? bmax.y : bmin.y, (i & 4u) != 0u ? bmax.z : bmin.z);
        float worldStep;
        float4 p = CornerToClip(model, c, worldStep);
        uint m = 0u;
        m |= (p.x < -p.w) ? 1u  : 0u;
        m |= (p.x >  p.w) ? 2u  : 0u;
        m |= (p.y < -p.w) ? 4u  : 0u;
        m |= (p.y >  p.w) ? 8u  : 0u;
        m |= (p.z <  0.0) ? 16u : 0u;
        m |= (p.z >  p.w) ? 32u : 0u;
        outMask &= m;
        // Pulled towards the camera by the float32 step of a world position, which two instances round differently: up
        // close it is worth more depth ulps than the HZB test allows.
        float2 zw = p.zw - worldStep;
        if (zw.y <= 1e-6 || zw.x < 0.0) { projectable = false; continue; }
        float3 ndc = p.xyz / p.w;
        lo = min(lo, ndc.xy);
        hi = max(hi, ndc.xy);
        zNear = min(zNear, zw.x / zw.y);
    }
    outside = outMask != 0u;
    rect = int4(0, 0, 0, 0);
    if (!projectable) return false;
    // Pixel p is covered when its centre lies inside the projection; [floor(lo), floor(hi)] contains every such p.
    // One more pixel each side: the vertex shader evaluates the same transform in another order, so a silhouette
    // vertex near a pixel centre can round to the other side (measured: single false-culled pixels on Bistro).
    float2 dim = float2(pc.view.width, pc.view.height);
    float2 plo = floor((lo * 0.5 + 0.5) * dim) - 1.0;
    float2 phi = floor((hi * 0.5 + 0.5) * dim) + 1.0;
    rect = int4(int(clamp(plo.x, 0.0, dim.x - 1.0)), int(clamp(plo.y, 0.0, dim.y - 1.0)),
                int(clamp(phi.x, 0.0, dim.x - 1.0)), int(clamp(phi.y, 0.0, dim.y - 1.0)));
    return true;
}

// Level L texel t covers pixels [t << (L+1), (t+1) << (L+1)) (hzb_build.slang). Take the finest level where the
// rect spans at most two texels per axis and the max of those (up to) four.
bool Occluded(int4 rect, float zNear)
{
    uint L = 0u;
    [loop] while (L < pc.view.hzbLevels &&
                  (((rect.z >> (L + 1u)) - (rect.x >> (L + 1u))) > 1 || ((rect.w >> (L + 1u)) - (rect.y >> (L + 1u))) > 1))
        ++L;
    if (L >= pc.view.hzbLevels) return false;
    uint4 lv = pc.view.hzbLevel[L];
    int x0 = rect.x >> (L + 1u), x1 = min(rect.z >> (L + 1u), int(lv.y) - 1);
    int y0 = rect.y >> (L + 1u), y1 = min(rect.w >> (L + 1u), int(lv.z) - 1);
    float zFar = 0.0;
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x)
            zFar = max(zFar, pc.hzb[lv.x + uint(y) * lv.y + uint(x)]);
    if ((pc.options & OPT_DEBUG_BIAS) != 0u) zFar *= 0.75;
    // A few ulps toward visible: a decal flush to its wall compares the box corner, computed here, against the
    // rasterized depth of the same plane. Positive floats order like their bit patterns.
    return asuint(zNear) > asuint(zFar) + 4u;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    uint i = tid.x;
    if (i >= pc.itemCount) return;
    CullItem item = pc.items[i];
    GPUObjectData obj = pc.objects[item.object];

    bool outside; float zNear; int4 rect;
    bool projectable = ProjectBox(obj.model, item.boxMin.xyz, item.boxMax.xyz, outside, zNear, rect);
    bool prepass = (item.flags & CULL_ITEM_PREPASS) != 0u;
    bool visValid = (pc.options & OPT_VIS_VALID) != 0u && item.slot < pc.view.slotCapacity;
    bool wasVisible = visValid && pc.visibility[item.slot] != 0u;
    bool occlusion = (pc.options & OPT_OCCLUSION) != 0u;

    if (pc.phase == 0u)
    {
        pc.flags[i] = (occlusion && prepass && wasVisible && !outside) ? FLAG_EARLY : 0u;
        return;
    }

    uint f = pc.flags[i] & FLAG_EARLY;
    bool visible = !outside && !(occlusion && projectable && Occluded(rect, zNear));
    if (item.slot < pc.view.slotCapacity) pc.visibility[item.slot] = visible ? 1u : 0u;
    if (prepass)
    {
        if (visible && f == 0u) f |= FLAG_LATE;
        if (f != 0u)            f |= FLAG_MAIN;
    }
    else if (visible) f |= FLAG_MAIN;
    pc.flags[i] = f;
}
