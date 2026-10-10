// Linearly transformed cosines (Heitz et al. 2016) for polygonal area lights in the raster light loop. The table is
// fitted to the engine's own GGX lobe (scripts/quality/fit_ltc.py) without its magnitude: callers scale the
// normalised integral by the surface's directional albedo, so Fresnel, multiple scattering and layering stay the
// BSDF's (brdf.slang). ReSTIR DI and the path tracer sample the same lights exactly. see arch/rendering-pipeline.md

// Set 0 b9: 64 x 64 RGBA32F, (m00, m02, m11, m20) of M^-1 with m22 = 1; v = roughness, u = sqrt(1 - NoV).
[[vk::binding(9, 0)]] public Sampler2D u_LtcTable;

static const float k_LtcSize = 64.0;

// invariant: lookups clamp roughness to row 13 (0.206): below 0.2 the fit leaks energy off the mirror lobe, so sharper
// surfaces get that lobe (energy kept by the caller's albedo scale, highlight slightly broader).
public float3x3 LtcMinv(float roughness, float NoV)
{
    float2 uv = (float2(sqrt(saturate(1.0 - NoV)), clamp(roughness, 13.0 / 63.0, 1.0)) * (k_LtcSize - 1.0) + 0.5) / k_LtcSize;
    float4 t  = u_LtcTable.SampleLevel(uv, 0.0);
    return float3x3(float3(t.x, 0.0, t.y), float3(0.0, t.z, 0.0), float3(t.w, 0.0, 1.0));
}

// Edge integral of the clamped cosine; the rational fit (Heitz 2017) already carries the 1 / 2 pi.
float3 LtcEdge(float3 a, float3 b)
{
    float x = dot(a, b);
    float y = abs(x);
    float u = 0.8543985 + (0.4965155 + 0.0145206 * y) * y;
    float v = 3.4175940 + (4.1616724 + y) * y;
    float k = (x > 0.0) ? u / v : 0.5 * rsqrt(max(1.0 - x * x, 1.0e-7)) - u / v;
    return cross(a, b) * k;
}

public static const uint k_LtcMaxVerts = 8u;

// Integral of the normalised distribution behind Minv over a polygon given in the shading frame (z = normal), after
// clipping to the upper hemisphere. Polygons of up to 8 vertices; clipping adds at most one.
public float LtcPolygon(float3x3 Minv, float3 poly[k_LtcMaxVerts], uint n)
{
    float3 p[k_LtcMaxVerts + 1u];
    for (uint i = 0u; i < n; ++i) p[i] = mul(Minv, poly[i]);
    float3 c[k_LtcMaxVerts + 1u];
    uint m = 0u;
    for (uint i = 0u; i < n; ++i)
    {
        float3 a = p[i], b = p[(i + 1u) % n];
        if (a.z >= 0.0) c[m++] = a;
        if ((a.z >= 0.0) != (b.z >= 0.0)) c[m++] = lerp(a, b, a.z / (a.z - b.z));
    }
    if (m < 3u) return 0.0;
    float3 f = float3(0.0);
    for (uint i = 0u; i < m; ++i) f += LtcEdge(normalize(c[i]), normalize(c[(i + 1u) % m]));
    return abs(f.z);
}
