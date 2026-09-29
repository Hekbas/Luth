// The scene's participating medium (SceneEnvironment.fog): an exponential height medium with grey extinction
// sigma_t(y) = extinction * exp(-falloff * (y - baseHeight)) below a top height (falloff 0 = a homogeneous slab),
// scattering = albedo * sigma_t per channel, Henyey-Greenstein phase. Everything here is closed form, so the froxel
// fog, the fog tail and the path tracer's free-flight sampling integrate exactly the same medium.
// invariant: optical depth is referenced to the denser end of a segment and the inversion runs in log density, so a
// downward ray from far above the base neither underflows nor overflows. see arch/rendering-pipeline.md
import globals;

public static const float MEDIA_PI = 3.14159265359;

public struct Medium
{
    public float  extinction;   // sigma_t at baseHeight, 1/m
    public float  baseHeight;
    public float  falloff;      // 1/m; 0 = homogeneous
    public float  top;          // no medium above this height
    public float3 albedo;
    public float  g;
}

// ubo.fogMedium.w is 1 only while the view renders fog and the scene's medium is on, so the fog and the path tracer
// agree on whether light crosses a medium.
public bool MediumActive() { return ubo.fogMedium.w > 0.5 && ubo.fogMedium.x > 0.0; }

public Medium LoadMedium()
{
    Medium m;
    m.extinction = ubo.fogMedium.x;
    m.baseHeight = ubo.fogMedium.y;
    m.falloff    = ubo.fogMedium.z;
    m.top        = ubo.fogBounds.x;
    m.albedo     = ubo.fogAlbedoG.rgb;
    m.g          = (abs(ubo.fogAlbedoG.w) < 1.0e-3) ? 0.0 : ubo.fogAlbedoG.w;   // SamplePhaseHG's isotropic branch
    return m;
}

float ExtinctionExponent(Medium m, float y) { return clamp(-m.falloff * (y - m.baseHeight), -87.0, 80.0); }

public float MediumExtinction(Medium m, float y)
{
    return (y > m.top) ? 0.0 : m.extinction * exp(ExtinctionExponent(m, y));
}

// (1 - exp(-x)) / x for x >= 0, stable at 0.
float ExpIntegralFactor(float x)
{
    return (x < 1.0e-4) ? 1.0 - 0.5 * x + x * x * (1.0 / 6.0) : (1.0 - exp(-x)) / x;
}

float Log1p(float x) { return (abs(x) < 1.0e-4) ? x - 0.5 * x * x : log(1.0 + x); }

// Clip [t0, t1] along the ray to the slab below m.top. False when nothing is left.
bool ClipToMedium(Medium m, float3 o, float3 dir, inout float t0, inout float t1)
{
    if (dir.y > 1.0e-7)       t1 = min(t1, (m.top - o.y) / dir.y);
    else if (dir.y < -1.0e-7) t0 = max(t0, (m.top - o.y) / dir.y);
    else if (o.y > m.top)     return false;
    return t1 > t0;
}

// Optical depth of [t0, t1] inside the slab, referenced to its lower (denser) end.
float SlabDepth(Medium m, float3 o, float3 dir, float t0, float t1)
{
    const float len  = t1 - t0;
    const float yLow = o.y + dir.y * ((dir.y > 0.0) ? t0 : t1);
    return m.extinction * exp(ExtinctionExponent(m, yLow)) * len * ExpIntegralFactor(m.falloff * abs(dir.y) * len);
}

// Optical depth from o along unit dir over [0, t].
public float OpticalDepth(Medium m, float3 o, float3 dir, float t)
{
    float t0 = 0.0, t1 = t;
    return ClipToMedium(m, o, dir, t0, t1) ? SlabDepth(m, o, dir, t0, t1) : 0.0;
}

// Optical depth from o to infinity; 1e30 stands in for an unbounded one (a ray that never leaves the slab).
public float OpticalDepthToInfinity(Medium m, float3 o, float3 dir)
{
    float t0 = 0.0, t1 = 1.0e30;
    if (!ClipToMedium(m, o, dir, t0, t1)) return 0.0;
    return (t1 >= 1.0e29) ? 1.0e30 : SlabDepth(m, o, dir, t0, t1);
}

public float MediumTransmittance(Medium m, float3 o, float3 dir, float t) { return exp(-OpticalDepth(m, o, dir, t)); }

// The distance along dir at which the optical depth from o reaches tau, or -1 if the ray leaves the medium first.
// Exact inverse of OpticalDepth: the analytic free-flight sample when tau = -ln(1 - u).
public float DistanceAtOpticalDepth(Medium m, float3 o, float3 dir, float tau)
{
    float t0 = 0.0, t1 = 1.0e30;
    if (!ClipToMedium(m, o, dir, t0, t1)) return -1.0;
    const float yEntry = min(o.y + dir.y * t0, m.top);   // an entry through the top can round an ulp above it
    const float a = m.falloff * dir.y;
    float s;
    if (abs(a) < 1.0e-7)
    {
        const float c = m.extinction * exp(ExtinctionExponent(m, yEntry));
        if (c <= 0.0) return -1.0;
        s = tau / c;
    }
    else if (a > 0.0)
    {
        // Rising into thinner medium: tau(s) = c (1 - exp(-a s)) / a, bounded by c / a.
        const float q = tau * a / max(m.extinction * exp(ExtinctionExponent(m, yEntry)), 1.0e-30);
        if (q >= 1.0) return -1.0;
        s = -Log1p(-q) / a;
    }
    else
    {
        // Descending into denser medium: exp(b s) = 1 + tau b / c, solved in log space (c may underflow).
        const float b    = -a;
        const float logc = log(m.extinction) + ExtinctionExponent(m, yEntry);
        const float logt = log(max(tau * b, 1.0e-30));
        const float hi = max(logc, logt), lo = min(logc, logt);
        s = (hi + Log1p(exp(lo - hi)) - logc) / b;
    }
    const float t = t0 + s;
    return (t < t1) ? t : -1.0;
}

// Henyey-Greenstein over cosTheta = dot(L, v): L toward the light, v the direction the eye path travels into the
// scattering point (camera to point). Light continuing straight on toward the eye has L = v; positive g favours it.
public float PhaseHG(float cosTheta, float g)
{
    const float g2 = g * g;
    const float denom = max(1.0 + g2 - 2.0 * g * cosTheta, 1.0e-6);
    return (1.0 - g2) / (4.0 * MEDIA_PI * denom * sqrt(denom));
}

// Direction L distributed as PhaseHG(dot(L, v), g); its pdf is the phase value itself.
public float3 SamplePhaseHG(float3 v, float g, float2 u)
{
    float cosTheta;
    if (abs(g) < 1.0e-3) cosTheta = 1.0 - 2.0 * u.x;
    else
    {
        const float s = (1.0 - g * g) / (1.0 - g + 2.0 * g * u.x);
        cosTheta = clamp((1.0 + g * g - s * s) / (2.0 * g), -1.0, 1.0);
    }
    const float sinTheta = sqrt(max(0.0, 1.0 - cosTheta * cosTheta));
    const float phi = 2.0 * MEDIA_PI * u.y;
    const float sgn = (v.z >= 0.0) ? 1.0 : -1.0;   // Duff et al. 2017 branchless ONB
    const float a = -1.0 / (sgn + v.z);
    const float b = v.x * v.y * a;
    const float3 t1 = float3(1.0 + sgn * v.x * v.x * a, sgn * b, -sgn * v.x);
    const float3 t2 = float3(b, sgn + v.y * v.y * a, -v.y);
    return normalize(t1 * (sinTheta * cos(phi)) + t2 * (sinTheta * sin(phi)) + v * cosTheta);
}

// Transmittance of sunlight reaching x through the medium (1 with no active medium).
public float SunTransmittance(float3 x)
{
    if (!MediumActive()) return 1.0;
    return exp(-OpticalDepthToInfinity(LoadMedium(), x, ubo.sunToward.xyz));
}

// Transmittance between two points (1 with no active medium).
public float SegmentTransmittance(float3 a, float3 b)
{
    if (!MediumActive()) return 1.0;
    const float3 v = b - a;
    const float  t = length(v);
    return (t > 0.0) ? MediumTransmittance(LoadMedium(), a, v / t, t) : 1.0;
}
