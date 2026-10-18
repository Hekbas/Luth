// World-space radiance cache, SHaRC-style (NVIDIA RTX SHaRC) spatial hash. An entry holds the radiance leaving the
// surfaces in its voxel that face one dominant axis, as fully rough surfaces: emission NEE does not sample plus
// albedo x irradiance / pi (hit_shading FullyRoughAlbedo), so it carries no view-dependent lobe and the two sides of
// a wall never share an entry. A query needs only the hit's position and geometric normal, never its material. Keys
// quantize position at a voxel that grows with the distance to the anchor camera. Entries are absolute; queries
// return the view's exposed units.
// Written by radiance_cache_update / radiance_cache_resolve only. see arch/rendering-pipeline.md
import globals;

public static const uint CACHE_ON          = 1u;   // GI and reflection hits read the cache
public static const uint CACHE_ROUGH_SPEC  = 2u;   // the reflection pass serves rough specular from it
public static const uint CACHE_TRANSPARENT = 4u;   // transparent ambient from it
public static const uint CACHE_ENV_IS      = 8u;   // environment importance sampling at hits (env_sampling)

public static const uint CACHE_BUCKET  = 16u;
public static const uint CACHE_INVALID = 0xFFFFFFFFu;
// Fixed-point scale of the accumulation (exposed units); the update rounds stochastically, so it is unbiased.
public static const float CACHE_RADIANCE_SCALE = 256.0;

public bool CacheFlag(uint f) { return (ubo.cacheParams.y & f) != 0u; }

uint64_t* CacheKeys()     { return (uint64_t*)((uint64_t(ubo.cacheTable.y) << 32) | uint64_t(ubo.cacheTable.x)); }
uint4*    CacheResolved() { return (uint4*)((uint64_t(ubo.cacheTable.w) << 32) | uint64_t(ubo.cacheTable.z)); }

uint CacheLevel(float3 p)
{
    float d = max(length(p - ubo.cacheAnchor.xyz), 1.0e-4);
    return uint(clamp(log2(d) + float(asint(ubo.cacheParams.z)), 1.0, 511.0));
}

// Edge length of the voxel holding p.
public float CacheVoxelSize(float3 p)
{
    return exp2(float(CacheLevel(p)) - float(asint(ubo.cacheParams.z))) / ubo.cacheAnchor.w;
}

public uint64_t CacheKey(float3 p, float3 ng)
{
    uint  level = CacheLevel(p);
    float size  = exp2(float(level) - float(asint(ubo.cacheParams.z))) / ubo.cacheAnchor.w;
    int3  c     = int3(floor(p / size));
    // Dominant axis and its sign: robust for axis-aligned walls (per-component signs flip on rounding noise).
    float3 a    = abs(ng);
    uint  axis  = (a.x >= a.y && a.x >= a.z) ? 0u : ((a.y >= a.z) ? 1u : 2u);
    uint  nb    = axis * 2u + ((ng[axis] >= 0.0) ? 1u : 0u);
    return  uint64_t(uint(c.x) & 0x1FFFFu)
         | (uint64_t(uint(c.y) & 0x1FFFFu) << 17)
         | (uint64_t(uint(c.z) & 0x1FFFFu) << 34)
         | (uint64_t(level) << 51)
         | (uint64_t(nb) << 60);   // level >= 1: never the empty key 0
}

uint Jenkins32(uint a)
{
    a = (a + 0x7ed55d16u) + (a << 12);
    a = (a ^ 0xc761c23cu) ^ (a >> 19);
    a = (a + 0x165667b1u) + (a << 5);
    a = (a + 0xd3a2646cu) ^ (a << 9);
    a = (a + 0xfd7046c5u) + (a << 3);
    a = (a ^ 0xb55a4f09u) ^ (a >> 16);
    return a;
}

uint CacheBucket(uint64_t key)
{
    uint h = Jenkins32(uint(key)) ^ Jenkins32(uint(key >> 32));
    return (h % (ubo.cacheParams.x / CACHE_BUCKET)) * CACHE_BUCKET;
}

// invariant: a full scan of the bucket (eviction leaves holes, so the first empty slot proves nothing).
public uint CacheFind(uint64_t key)
{
    uint64_t* keys = CacheKeys();
    uint base = CacheBucket(key);
    for (uint i = 0u; i < CACHE_BUCKET; ++i)
        if (keys[base + i] == key) return base + i;
    return CACHE_INVALID;
}

// Finds or claims the entry; CACHE_INVALID when the bucket is full (the sample is dropped, never mis-filed).
public uint CacheInsert(uint64_t key)
{
    uint found = CacheFind(key);
    if (found != CACHE_INVALID) return found;
    uint64_t* keys = CacheKeys();
    uint base = CacheBucket(key);
    for (uint i = 0u; i < CACHE_BUCKET; ++i)
    {
        uint64_t prev;
        InterlockedCompareExchange(keys[base + i], 0ull, key, prev);
        if (prev == 0ull || prev == key) return base + i;
    }
    return CACHE_INVALID;
}

// Resolved entry: xyz = absolute radiance (f32 bits), w = samples (16) | frames accumulated (8) | stale frames (8).
public uint CacheSamples(uint4 e) { return e.w & 0xFFFFu; }

// Exposed radiance of entry i, if it holds enough samples to be trusted.
public bool CacheLoad(uint i, out float3 L)
{
    uint4 e = CacheResolved()[i];
    L = asfloat(e.xyz) * ubo.exposureParams.x;
    return CacheSamples(e) >= max(ubo.cacheParams.w, 1u);
}

// Radiance leaving the face (p, ng), exposed units; false when absent or untrusted.
public bool CacheQuery(float3 p, float3 ng, out float3 L)
{
    L = float3(0.0);
    if (ubo.cacheParams.x == 0u) return false;
    uint i = CacheFind(CacheKey(p, ng));
    return i != CACHE_INVALID && CacheLoad(i, L);
}
