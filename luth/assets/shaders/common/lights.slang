// The light model: one GPU record for every local light (point, spot; sphere-sized when radius > 0), the emissive-
// triangle record, the buffer layout, and the evaluate / sample functions every consumer calls (raster cluster loop,
// transparent, fog, ReSTIR DI/GI, RT reflections, path tracer). Records are read through the structs, so the C++
// mirrors in LightTypes.h are checked against these at load (MaterialLayoutGuard). see arch/rendering-pipeline.md

public struct DirectionalLightData
{
    public float3 direction;
    public float  intensity;
    public float3 color;
    public float  _pad;
}

public static const uint LOCAL_LIGHT_NONE  = 0u;   // freed slot: zero power, never selected, evaluates to 0
public static const uint LOCAL_LIGHT_POINT = 1u;
public static const uint LOCAL_LIGHT_SPOT  = 2u;
public static const uint LOCAL_LIGHT_TYPE_MASK     = 0x3u;
public static const uint LOCAL_LIGHT_CAST_SHADOWS  = 0x4u;

// 64 B. Slots are stable per light entity across frames (LightGatherer), so a reservoir's index keeps meaning the
// same light; a removed light leaves a NONE slot that is reused only after history has forgotten it.
public struct LocalLightData
{
    public float3 position;  public float range;
    public float3 intensity; public uint  flags;      // colour x luminous intensity (cd), pre-exposed; type + flags
    public float3 direction; public float cosOuter;   // spot beam axis; cone cosines
    public float  cosInner;  public float radius;     // radius > 0: sphere light (sampled by area, soft shadows)
    public uint   stableId;  public float _pad;
}

// Emissive triangle light (world space). area is the uniform-area source pdf's inverse; normal = cross(e1, e2).
public struct TriLightData
{
    public float3 v0;    public float area;
    public float3 e1;    public float _pad0;
    public float3 e2;    public float _pad1;
    public float3 avgLe; public float _pad2;
}

// Buffer header (48 B): the sun, then counts. Layout: header | locals[localCount] | tris[triCount] | alias[N].
public struct LightBufferHeader
{
    public DirectionalLightData dirLight;
    public uint  localCount;
    public uint  triCount;
    public float totalPower;   // alias-table power sum (see LightTotalPower)
    public uint  aliasCount;   // localCount + triCount when the table exists, else 0
}

// Unified light index: bit 31 = triangle, low 31 bits = slot in locals[] / tris[]. RESTIR_NO_LIGHT stays reserved.
public static const uint LIGHT_TYPE_TRI   = 0x80000000u;
public static const uint LIGHT_INDEX_MASK = 0x7FFFFFFFu;

static const uint k_HeaderBytes = 48u;
static const uint k_LocalBytes  = 64u;
static const uint k_TriBytes    = 64u;

public DirectionalLightData LoadDirLight(ByteAddressBuffer lb) { return lb.Load<DirectionalLightData>(0u); }
public uint  LightLocalCount(ByteAddressBuffer lb) { return lb.Load(32u); }
public uint  LightTriCount(ByteAddressBuffer lb)   { return lb.Load(36u); }
// Alias power sum. power_i = 2*pi*area_i*Lum(Le_i) for a triangle and pmf_i = power_i/total, so its area-measure
// pdf is 2*pi*Lum(Le)/total: the area cancels and a path tracer prices an emitter its BSDF ray hit without a
// hit -> light-index lookup.
public float LightTotalPower(ByteAddressBuffer lb) { return asfloat(lb.Load(40u)); }
public uint  LightAliasCount(ByteAddressBuffer lb) { return lb.Load(44u); }

uint TrisBase(ByteAddressBuffer lb)  { return k_HeaderBytes + LightLocalCount(lb) * k_LocalBytes; }
uint AliasBase(ByteAddressBuffer lb) { return TrisBase(lb) + LightTriCount(lb) * k_TriBytes; }

public LocalLightData LoadLocalLight(ByteAddressBuffer lb, uint j) { return lb.Load<LocalLightData>(k_HeaderBytes + j * k_LocalBytes); }
public TriLightData   LoadTriLight(ByteAddressBuffer lb, uint j)   { return lb.Load<TriLightData>(TrisBase(lb) + j * k_TriBytes); }

public uint LocalLightType(LocalLightData l) { return l.flags & LOCAL_LIGHT_TYPE_MASK; }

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

// Frostbite / UE distance window: ~1 until near the range, exactly 0 at it with a continuous derivative, so range
// bounds culling without acting as a brightness control (Lagarde 2014, "Moving Frostbite to PBR" 4.4).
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

// Incident sample toward a light: radiance (already x the solid-angle-to-area factor for area samples), unit
// direction and distance to the sampled point.
public struct LightSample { public float3 Li; public float3 L; public float dist; }

// Barycentric / spherical uv as 2x unorm16, quantised once at draw and re-instantiated identically at every reuse
// and shade site (the no-Jacobian contract). see arch/rendering-pipeline.md
public uint   PackUV(float2 uv) { return uint(saturate(uv.x) * 65535.0 + 0.5) | (uint(saturate(uv.y) * 65535.0 + 0.5) << 16u); }
public float2 UnpackUV(uint p)  { return float2(float(p & 0xFFFFu), float(p >> 16u)) * (1.0 / 65535.0); }

// A local light seen from x. radius 0: the punctual I / d^2. radius > 0: a point drawn uniformly on the sphere by
// uv, Li = L_surface * cos_light / d^2 * area with L_surface = I / (pi r^2), whose mean over the sphere is I / d^2
// for d >> r, so the same invSourcePdf (1 / pmf) serves both and the sphere converges to the point it replaces.
public LightSample EvalLocalLight(LocalLightData l, uint uvPacked, float3 x)
{
    LightSample s;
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

public float3 LocalLightPower(LocalLightData l) { return l.intensity * 12.5663706144; }   // 4 pi I

// Re-instantiate a light sample (local or triangle) at a receiver. Triangle: barycentric uv -> world point, two-sided
// radiance avgLe * |cos_light| / d^2 (area-measure incident radiance).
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

// Power-weighted alias draw over the unified [locals | tris] list: bucket i + uniform u -> unified index; returns
// the selected light's pmf (power_i / total).
public uint AliasSelect(ByteAddressBuffer lb, uint i, float u, out float pmf)
{
    uint  ab   = AliasBase(lb);
    float prob = asfloat(lb.Load(ab + i * 16u + 0u));
    uint  alt  = lb.Load(ab + i * 16u + 4u);
    uint  sel  = (u < prob) ? i : alt;
    pmf = asfloat(lb.Load(ab + sel * 16u + 8u));
    return sel;
}

// Draw ONE light from the power-weighted table over every local light and emissive triangle: the single source
// distribution of ReSTIR DI candidates, GI / reflection hit NEE and the path tracer. Returns the encoded index, the
// quantised sample uv and 1/pdf in the measure ReSampleLight's Li assumes (1/pmf for locals, area/pmf for
// triangles). invSourcePdf 0 = nothing to draw. Consumes 4 random numbers.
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

// Whether a light sample is an area sample (its point lies on scene geometry or a light's surface): the shadow
// ray must stop short of the surface itself.
public bool LightSampleIsArea(ByteAddressBuffer lb, uint lightIndex)
{
    if ((lightIndex & LIGHT_TYPE_TRI) != 0u) return true;
    return LoadLocalLight(lb, lightIndex & LIGHT_INDEX_MASK).radius > 0.0;
}
