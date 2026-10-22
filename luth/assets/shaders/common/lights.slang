// The light model: one GPU record for every local light (point, spot; sphere-sized when radius > 0), the emissive-
// triangle record, the buffer layout, and the evaluate / sample functions every consumer calls (raster cluster loop,
// transparent, fog, ReSTIR DI/GI, RT reflections, path tracer). Records are read through the structs, so the C++
// mirrors in LightTypes.h are checked against these at load (MaterialLayoutGuard). see arch/rendering-pipeline.md

public struct DirectionalLightData
{
    public float3 direction;
    public float  intensity;
    public float3 color;
    public float  volumetricScale;   // art scale on fog in-scatter (1 = physical)
}

public static const uint LOCAL_LIGHT_NONE  = 0u;   // freed slot: zero power, never selected, evaluates to 0
public static const uint LOCAL_LIGHT_POINT = 1u;
public static const uint LOCAL_LIGHT_SPOT  = 2u;
public static const uint LOCAL_LIGHT_RECT  = 3u;   // one-sided planar emitters: radiance (nits) x colour in intensity
public static const uint LOCAL_LIGHT_DISK  = 4u;
public static const uint LOCAL_LIGHT_TYPE_MASK     = 0x7u;
public static const uint LOCAL_LIGHT_CAST_SHADOWS  = 0x8u;

// invariant: 64 B; slots are stable per light across frames (LightGatherer quarantine), see arch/rendering-pipeline.md.
// Planar (rect, disk) records reuse the cone fields: direction = the emitting normal, cosOuter = the tangent as
// oct snorm16x2 bits, cosInner = half extents as f16x2 bits (disk: radius twice), radius = the bounding radius.
public struct LocalLightData
{
    public float3 position;  public float range;
    public float3 intensity; public uint  flags;      // colour x cd (points, spots) or x nits (planar), pre-exposed
    public float3 direction; public float cosOuter;   // spot beam axis; cone cosines
    public float  cosInner;  public float radius;     // radius > 0: sampled by area (sphere, rect, disk)
    public uint   stableId;  public float volumetricScale;   // art scale on fog in-scatter
}

// Emissive triangle light (world space). area is the uniform-area source pdf's inverse; normal = cross(e1, e2).
public struct TriLightData
{
    public float3 v0;    public float area;
    public float3 e1;    public float _pad0;
    public float3 e2;    public float _pad1;
    public float3 avgLe; public float _pad2;
}

// Buffer header (80 B): the sun, then counts. Layout: header | locals[localCount]. The triangles and the alias table
// are separate allocations shared by every view (the CPU rewrites them only when they change): read them through
// LoadTriLight and AliasSelect, which apply the view's pre-exposure.
public struct LightBufferHeader
{
    public DirectionalLightData dirLight;
    public uint  localCount;
    public uint  triCount;
    public float totalPower;   // alias-table power sum (see LightTotalPower)
    public uint  aliasCount;   // localCount + triCount when the table exists, else 0
    public uint2 triAddress;
    public uint2 aliasAddress;
    public float preExposure;
    public float _pad0, _pad1, _pad2;
}

// Unified light index: bit 31 = triangle, low 31 bits = slot in locals[] / tris[]. RESTIR_NO_LIGHT stays reserved.
public static const uint LIGHT_TYPE_TRI   = 0x80000000u;
public static const uint LIGHT_INDEX_MASK = 0x7FFFFFFFu;

static const uint k_HeaderBytes = 80u;
static const uint k_LocalBytes  = 64u;

public DirectionalLightData LoadDirLight(ByteAddressBuffer lb) { return lb.Load<DirectionalLightData>(0u); }
public uint  LightLocalCount(ByteAddressBuffer lb) { return lb.Load(32u); }
public uint  LightTriCount(ByteAddressBuffer lb)   { return lb.Load(36u); }
// invariant: triangle power is 2 pi area Lum(Le), so its area pdf 2 pi Lum(Le) / total needs no index lookup.
public float LightTotalPower(ByteAddressBuffer lb) { return asfloat(lb.Load(40u)); }
public uint  LightAliasCount(ByteAddressBuffer lb) { return lb.Load(44u); }

struct LightAliasEntry { float prob; uint alias; float pmf; float _pad; }

uint64_t LightTableAddress(ByteAddressBuffer lb, uint at) { uint2 a = lb.Load2(at); return (uint64_t(a.y) << 32) | uint64_t(a.x); }

public LocalLightData LoadLocalLight(ByteAddressBuffer lb, uint j) { return lb.Load<LocalLightData>(k_HeaderBytes + j * k_LocalBytes); }
public TriLightData   LoadTriLight(ByteAddressBuffer lb, uint j)
{
    // A raw pointer has no bounds: an index no table entry backs must read as a dark triangle, not as whatever
    // memory follows.
    if (j >= LightTriCount(lb)) return {};
    TriLightData t = ((TriLightData*)LightTableAddress(lb, 48u))[j];
    t.avgLe *= asfloat(lb.Load(64u));
    return t;
}

public uint LocalLightType(LocalLightData l) { return l.flags & LOCAL_LIGHT_TYPE_MASK; }
public bool LocalLightIsPlanar(LocalLightData l)
{
    uint t = LocalLightType(l);
    return t == LOCAL_LIGHT_RECT || t == LOCAL_LIGHT_DISK;
}

// A planar emitter's frame and extent: N the emitting side, T and B spanning the plane, half extents, area.
public struct PlanarLight { public float3 N, T, B; public float hw, hh, area; public bool disk; }
public PlanarLight LoadPlanarLight(LocalLightData l)
{
    PlanarLight p;
    uint  te  = asuint(l.cosOuter);
    float2 e  = float2(float(int(te << 16u) >> 16), float(int(te) >> 16)) * (1.0 / 32767.0);
    float3 t  = float3(e.xy, 1.0 - abs(e.x) - abs(e.y));
    float  f  = max(-t.z, 0.0);
    t.x += (t.x >= 0.0) ? -f : f;
    t.y += (t.y >= 0.0) ? -f : f;
    p.N    = l.direction;
    p.T    = normalize(t - p.N * dot(t, p.N));
    p.B    = cross(p.N, p.T);
    float2 h = f16tof32(uint2(asuint(l.cosInner) & 0xFFFFu, asuint(l.cosInner) >> 16u));
    p.hw   = h.x; p.hh = h.y;
    p.disk = LocalLightType(l) == LOCAL_LIGHT_DISK;
    p.area = p.disk ? 3.14159265359 * p.hw * p.hw : 4.0 * p.hw * p.hh;
    return p;
}

// Shirley-Chiu concentric map: uniform area on the unit disk, continuous so stratified uv stays stratified.
float2 ConcentricDisk(float2 uv)
{
    float2 o = uv * 2.0 - 1.0;
    if (o.x == 0.0 && o.y == 0.0) return float2(0.0);
    float r, th;
    if (abs(o.x) > abs(o.y)) { r = o.x; th = 0.78539816339 * (o.y / o.x); }
    else                     { r = o.y; th = 1.57079632679 - 0.78539816339 * (o.x / o.y); }
    return r * float2(cos(th), sin(th));
}

// A reservoir's index is only meaningful against a buffer that still has that slot (robustness is off).
public bool LightIndexValid(ByteAddressBuffer lb, uint lightIndex)
{
    uint j = lightIndex & LIGHT_INDEX_MASK;
    return ((lightIndex & LIGHT_TYPE_TRI) != 0u) ? (j < LightTriCount(lb)) : (j < LightLocalCount(lb));
}

// Whether a sample of this light is shadow-tested. Triangles are geometry and always are.
public bool LightCastsShadow(ByteAddressBuffer lb, uint lightIndex)
{
    if ((lightIndex & LIGHT_TYPE_TRI) != 0u) return true;
    return (LoadLocalLight(lb, lightIndex & LIGHT_INDEX_MASK).flags & LOCAL_LIGHT_CAST_SHADOWS) != 0u;
}

// Frostbite distance window (Lagarde 2014, 4.4): range bounds culling, not brightness.
public float LightRangeWindow(float dist2, float range)
{
    float f = dist2 / max(range * range, 1.0e-8);
    float s = saturate(1.0 - f * f);
    return s * s;
}

// Spot cone: soft edge between the outer and inner cosines (no flux normalisation, UE's convention).
public float SpotCone(LocalLightData l, float3 Lfrom)
{
    return smoothstep(l.cosOuter, l.cosInner, dot(-Lfrom, l.direction));
}

// Incident radiance (area samples include the area-to-solid-angle factor), direction and distance.
public struct LightSample { public float3 Li; public float3 L; public float dist; }

// Barycentric / spherical uv as 2x unorm16, quantised once at draw and re-instantiated identically at every reuse
// and shade site (the no-Jacobian contract). see arch/rendering-pipeline.md
public uint   PackUV(float2 uv) { return uint(saturate(uv.x) * 65535.0 + 0.5) | (uint(saturate(uv.y) * 65535.0 + 0.5) << 16u); }
public float2 UnpackUV(uint p)  { return float2(float(p & 0xFFFFu), float(p >> 16u)) * (1.0 / 65535.0); }

// invariant: a sphere light's uniform-area sample has mean I / d^2 for d >> r, so one invSourcePdf serves both
// the punctual and the sphere case and a sphere converges to the point it replaces.
public LightSample EvalLocalLight(LocalLightData l, uint uvPacked, float3 x)
{
    LightSample s;
    if (LocalLightIsPlanar(l))
    {
        // One-sided planar emitter sampled uniformly by area (the uv the reservoirs carry, no Jacobian at reuse):
        // radiance x cos at the light x area / d^2 has the light's irradiance as its mean. Range windows the sample.
        PlanarLight pl = LoadPlanarLight(l);
        float2 uv = UnpackUV(uvPacked);
        float2 q  = pl.disk ? ConcentricDisk(uv) * pl.hw : (uv * 2.0 - 1.0) * float2(pl.hw, pl.hh);
        float3 d  = (l.position + q.x * pl.T + q.y * pl.B) - x;
        float  d2 = max(dot(d, d), 1.0e-8);
        s.dist    = sqrt(d2);
        s.L       = d / s.dist;
        float cosL = dot(pl.N, -s.L);
        float w    = LightRangeWindow(d2, l.range);
        s.Li = (cosL > 0.0 && w > 0.0) ? l.intensity * (cosL * pl.area * w / d2) : float3(0.0);
        return s;
    }
    float3 c   = l.position - x;
    float  dc2 = dot(c, c);
    float  w   = LightRangeWindow(dc2, l.range);
    if (LocalLightType(l) == LOCAL_LIGHT_NONE || w <= 0.0)
    {
        s.L = float3(0.0, 0.0, 1.0); s.dist = 1.0; s.Li = float3(0.0); return s;
    }
    float3 Lc   = c * rsqrt(max(dc2, 1.0e-12));
    float  cone = (LocalLightType(l) == LOCAL_LIGHT_SPOT) ? SpotCone(l, Lc) : 1.0;
    if (l.radius <= 0.0 || dc2 <= l.radius * l.radius)   // punctual, or a receiver inside the sphere
    {
        s.dist = sqrt(dc2);
        s.L    = Lc;
        s.Li   = l.intensity * (w * cone / max(dc2, 1.0e-4));
        return s;
    }
    float2 uv  = UnpackUV(uvPacked);
    float  z   = 1.0 - 2.0 * uv.x;
    float  rr  = sqrt(max(0.0, 1.0 - z * z));
    float  ph  = 6.28318530718 * uv.y;
    float3 n   = float3(rr * cos(ph), rr * sin(ph), z);   // outward normal of the sampled point
    float3 d   = (l.position + n * l.radius) - x;
    float  d2  = max(dot(d, d), 1.0e-8);
    s.dist     = sqrt(d2);
    s.L        = d / s.dist;
    float cosL = max(dot(n, -s.L), 0.0);
    // L_surface * area = I / (pi r^2) * 4 pi r^2 = 4 I.
    s.Li       = l.intensity * (4.0 * cosL * w * cone / d2);
    return s;
}

public float3 LocalLightPower(LocalLightData l)   // 4 pi I; a one-sided Lambertian emitter pi L A
{
    return LocalLightIsPlanar(l) ? l.intensity * (3.14159265359 * LoadPlanarLight(l).area) : l.intensity * 12.5663706144;
}

// Deterministic estimate from the light's centre (selection weights, the raster loop's shadow point): a point light
// at its centre, a planar one as its radiance x area x cos at the centre.
public LightSample EvalLocalLightCenter(LocalLightData l, float3 x)
{
    if (!LocalLightIsPlanar(l)) { l.radius = 0.0; return EvalLocalLight(l, 0u, x); }
    LightSample s;
    float3 c  = l.position - x;
    float  d2 = max(dot(c, c), 1.0e-8);
    s.dist    = sqrt(d2);
    s.L       = c / s.dist;
    float cosL = dot(l.direction, -s.L);
    float w    = LightRangeWindow(max(d2 - l.radius * l.radius, 0.0), l.range);
    s.Li = (cosL > 0.0 && w > 0.0) ? l.intensity * (cosL * LoadPlanarLight(l).area * w / d2) : float3(0.0);
    return s;
}

// Re-instantiate a light sample at a receiver; triangles are two-sided, area measure.
public LightSample ReSampleLight(ByteAddressBuffer lb, uint lightIndex, uint uvPacked, float3 receiverPos)
{
    LightSample s;
    if (!LightIndexValid(lb, lightIndex))
    {
        s.L = float3(0.0, 0.0, 1.0); s.dist = 1.0; s.Li = float3(0.0);
        return s;
    }
    if ((lightIndex & LIGHT_TYPE_TRI) != 0u)
    {
        TriLightData t = LoadTriLight(lb, lightIndex & LIGHT_INDEX_MASK);
        float2 uv  = UnpackUV(uvPacked);
        float3 xL  = t.v0 + uv.x * t.e1 + uv.y * t.e2;
        float3 d   = xL - receiverPos;
        float  d2  = max(dot(d, d), 1.0e-4);
        s.dist     = sqrt(d2);
        s.L        = d / s.dist;
        float3 nL  = normalize(cross(t.e1, t.e2));
        s.Li       = t.avgLe * (abs(dot(nL, s.L)) / d2);
        return s;
    }
    return EvalLocalLight(LoadLocalLight(lb, lightIndex), uvPacked, receiverPos);
}

// Alias draw over [locals | tris]: unified index plus its pmf (power_i / total).
public uint AliasSelect(ByteAddressBuffer lb, uint i, float u, out float pmf)
{
    LightAliasEntry* table = (LightAliasEntry*)LightTableAddress(lb, 56u);
    uint sel = (u < table[i].prob) ? i : table[i].alias;
    pmf = table[sel].pmf;
    return sel;
}

// invariant: the one light distribution (DI, GI and reflection NEE, PT); consumes exactly 4 random numbers.
// invSourcePdf is in ReSampleLight's measure (1/pmf locals, area/pmf triangles); 0 = nothing to draw.
public void DrawLight(ByteAddressBuffer lb, float4 u, out uint lightIndex, out uint uvPacked, out float invSourcePdf)
{
    lightIndex = 0u; uvPacked = 0u; invSourcePdf = 0.0;
    uint n = LightAliasCount(lb);
    if (n == 0u) return;
    uint  bucket = min(uint(u.x * float(n)), n - 1u);
    float pmf; uint sel = AliasSelect(lb, bucket, u.y, pmf);
    if (pmf <= 0.0) return;
    uint locals = LightLocalCount(lb);
    if (sel < locals)
    {
        lightIndex   = sel;
        uvPacked     = PackUV(u.zw);
        invSourcePdf = 1.0 / pmf;
    }
    else
    {
        uint  triLocal = sel - locals;
        float su = sqrt(u.z);   // uniform-area barycentric warp
        uvPacked     = PackUV(float2(u.w * su, su * (1.0 - u.w)));
        lightIndex   = triLocal | LIGHT_TYPE_TRI;
        invSourcePdf = LoadTriLight(lb, triLocal).area / pmf;
    }
}

// Area samples lie on a surface, so their shadow ray stops short of it.
public bool LightSampleIsArea(ByteAddressBuffer lb, uint lightIndex)
{
    if ((lightIndex & LIGHT_TYPE_TRI) != 0u) return true;
    return LoadLocalLight(lb, lightIndex & LIGHT_INDEX_MASK).radius > 0.0;
}
