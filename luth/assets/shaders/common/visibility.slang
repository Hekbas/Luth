// The one visibility entry point: every shadow ray in the engine (sun mask, ReSTIR DI, hit lighting, transparent,
// fog, path tracer) is built and traced here, so a light is occluded by the same geometry, alpha tests and origin
// offsets whichever path asks. The alpha confirm is a policy object because raster and RT bind the material
// tables at different sets. see arch/rendering-pipeline.md
import globals;    // ubo.rtShadowParams: y = origin epsilon along the ray, z = normal epsilon (from the sun component)
import material;   // GT_VIS_* (TLAS instance masks), GtGeomEntry, the material record and its flags
import ggx;        // F_Dielectric (glass crossings)

// Set 0 b6: the TLAS. RtSubsystem keeps a persistent empty TLAS bound, so a static read is never null.
[[vk::binding(6, 0)]] public RaytracingAccelerationStructure topLevelAS;

public interface IAlphaConfirm
{
    // Drive the query to completion, committing only alpha-passing cutout candidates.
    void Confirm(inout RayQuery<RAY_FLAG_NONE> q);
    // The tier's geometry table, material record and LOD-0 texel: what a glass crossing reads (stock decode).
    GtGeomEntry* GeomTable();
    GPUMaterialData MaterialAt(uint slot);
    float4 TexelLod0(uint texIndex, float2 uv);
}

// The RT geometry table (device address in the global uniforms), for passes without their own push constant.
public GtGeomEntry* GlobalGeomTable() { return (GtGeomEntry*)((uint64_t(ubo.geomTable.y) << 32) | uint64_t(ubo.geomTable.x)); }

// The surface point a G-buffer texel rasterized: its own centre under the jittered matrix its depth was written with.
public float3 TexelSurfacePoint(int2 texel, float depth)
{
    const float2 uv = (float2(texel) + 0.5) / ubo.viewportSize;
    return ClipToWorld(float3(uv * 2.0 - 1.0, depth));
}

// Normal offset for a ray that leaves a TexelSurfacePoint or an interpolated fragment position: only the depth step
// (z^2 / near x 2^-23) and the float32 step of a world position (it grows with the distance to the world origin) are
// left to clear.
// invariant: never for a de-jittered or half-resolution point, which sits up to a texel footprint off the surface. A
// fixed 5 cm covers that, but starts the ray beyond nearby occluders, and light leaks through every crevice.
public float TexelRayOffset(float3 x)
{
    const float4 axis = ubo.view[2];   // view depth = dot(axis, (x, 1))
    const float  z    = dot(axis.xyz, x) + axis.w;
    const float  far  = max(abs(x.x), max(abs(x.y), abs(x.z)));
    return min(ubo.rtShadowParams.z, z * z / max(ubo.nearZ, 1e-4) * 1.2e-7 + far * 5.0e-7 + ubo.rtShadowParams.y);
}

// Origin of every ray that leaves a rasterized point (x as TexelRayOffset wants it, n on the side the ray leaves into).
public float3 SurfaceRayOrigin(float3 x, float3 n, float3 dir)
{
    return x + n * TexelRayOffset(x) + dir * ubo.rtShadowParams.y;
}

// Geometric normal of the rasterized surface at texel t (p = its point) from the nearer neighbour on each axis, facing the
// camera; 0 if degenerate.
public float3 TexelFaceNormal(Sampler2D depthTex, int2 t, float3 p)
{
    float3 q[4];
    const int2 o[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    for (uint i = 0u; i < 4u; ++i)
    {
        const int2 c = clamp(t + o[i], int2(0), int2(ubo.viewportSize) - int2(1));
        q[i] = TexelSurfacePoint(c, depthTex.Load(int3(c, 0)).r);
    }
    const float3 xl = p - q[0], xr = q[1] - p, yu = p - q[2], yd = q[3] - p;
    const float3 dx = (dot(xl, xl) < dot(xr, xr)) ? xl : xr;
    const float3 dy = (dot(yu, yu) < dot(yd, yd)) ? yu : yd;
    const float3 n  = cross(dx, dy);
    const float  l  = length(n);
    return (l > 1.0e-12) ? n * ((dot(n, ubo.cameraPos - p) >= 0.0 ? 1.0 : -1.0) / l) : float3(0.0);
}

// The previous frame's ray point on a surface that advanced now lies inside the mesh, where it sees nothing: lift it onto
// the current face plane (through surfPos, normal ng).
// invariant: the geometric normal (along the normal-mapped one the lift pushes resting points into their own surface),
// and a bounded distance: where jitter flips a silhouette texel between two surfaces, lifting one point onto the other
// surface claims samples it never saw, which darkens the edge.
public float3 LiftToSurface(float3 p, float3 surfPos, float3 ng)
{
    const float lift = dot(surfPos - p, ng);
    return (lift > 0.0 && lift < ubo.rtShadowParams.z) ? p + ng * lift : p;
}

// Exact-hit origin, RT Gems ch. 6 offset_ray (no scene-scale epsilon); ng must face the side the ray leaves into.
public float3 HitRayOrigin(float3 p, float3 ng)
{
    const float origin = 1.0 / 32.0, floatScale = 1.0 / 65536.0, intScale = 256.0;
    int3   ofi = int3(intScale * ng);
    float3 pi  = float3(asfloat(asint(p.x) + ((p.x < 0.0) ? -ofi.x : ofi.x)),
                        asfloat(asint(p.y) + ((p.y < 0.0) ? -ofi.y : ofi.y)),
                        asfloat(asint(p.z) + ((p.z < 0.0) ? -ofi.z : ofi.z)));
    return float3(abs(p.x) < origin ? p.x + floatScale * ng.x : pi.x,
                  abs(p.y) < origin ? p.y + floatScale * ng.y : pi.y,
                  abs(p.z) < origin ? p.z + floatScale * ng.z : pi.z);
}

// True iff nothing SOLID blocks origin + t dir for t < tMax (origin from SurfaceRayOrigin or HitRayOrigin).
public bool VisibleFrom<A : IAlphaConfirm>(A alpha, float3 origin, float3 dir, float tMax)
{
    RayDesc ray; ray.Origin = origin; ray.TMin = 0.0; ray.Direction = dir; ray.TMax = max(tMax, 0.0);
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(topLevelAS, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, GT_VIS_SOLID, ray);
    alpha.Confirm(q);
    return q.CommittedStatus() == COMMITTED_NOTHING;
}

// Ray from a rasterized point (x, n) to a light sample at `target`.
// invariant: aimed from the offset origin. A ray parallel to the segment from x meets the sample's own surface early and
// calls it occluded. Every ray backs off from its target, delta lights too: one that lies on a surface ties with it.
struct LightRay { float3 origin; float3 dir; float tMax; }
LightRay RayToLight(float3 x, float3 n, float3 target)
{
    LightRay r;
    r.origin = SurfaceRayOrigin(x, n, normalize(target - x));
    const float3 d    = target - r.origin;
    const float  dist = max(length(d), 1.0e-5);
    r.dir  = d / dist;
    r.tMax = ShadowTMax(true, dist);
    return r;
}

public bool SeesLight<A : IAlphaConfirm>(A alpha, float3 x, float3 n, float3 target)
{
    const LightRay r = RayToLight(x, n, target);
    return VisibleFrom(alpha, r.origin, r.dir, r.tMax);
}

// Visibility from an exact ray hit (ng = geometric normal, either orientation).
public bool VisibleFromHit<A : IAlphaConfirm>(A alpha, float3 x, float3 ng, float3 dir, float tMax)
{
    return VisibleFrom(alpha, HitRayOrigin(x, dot(ng, dir) >= 0.0 ? ng : -ng), dir, tMax);
}

// ---- Coloured transmittance through glass ----
// A shadow ray crosses transmissive (transmission > 0) surfaces instead of ignoring them. Per crossing, with coverage
// a (blend alpha, 1 otherwise), transmissive weight tw = transmission (1 - metallic) and the dielectric Fresnel F of
// the straight-line ray at the geometric normal (the outside angle on both faces, so no false total reflection):
//   thin-walled sheet: T = (1 - a) + a tw c (1-F)^2 e / (1 - F^2 e^2), e = exp(-sigma thickness / cos_t),
//                      c = base colour (glTF thin-walled tint), internal reflections summed;
//   closed volume:     T = (1 - a) + a tw sqrt(c) (1 - F) per interface, plus Beer over the chord between its faces.
// sigma = -ln(attenuationColor) / attenuationDistance. Blended surfaces that do not transmit (decals) stay invisible
// to shadows, and a cutout's failed alpha test passes fully. see arch/rendering-pipeline.md

struct GlassCrossing
{
    float3 T;        // surface transmittance of this crossing
    float3 sigma;     // volume absorption (closed glass only)
    float  pathRatio; // cos_i / cos_t at this face: refracted over straight in-glass path length
    bool   volume;
    bool   entering; // the ray enters the volume here (outward shading normal faces against it)
}

GlassCrossing CrossGlass<A : IAlphaConfirm>(A alpha, uint customIndex, uint primIndex, float2 bary, float3x4 o2w,
                                            float3x4 w2o, float3 dir)
{
    GlassCrossing c; c.T = float3(1.0); c.sigma = float3(0.0); c.pathRatio = 1.0; c.volume = false; c.entering = false;
    GtGeomEntry ge = alpha.GeomTable()[customIndex];
    GPUMaterialData m = alpha.MaterialAt(ge.materialSlot);
    if (m.transmission <= 0.0) return c;
    // Metallic as the surface decode reads it: the factor times the metal-rough texel (B) when a map is bound.
    float metal = m.metalness;
    if ((m.flags & FLAG_HAS_METALROUGH) != 0u)
        metal *= alpha.TexelLod0(m.metalRoughIndex, AlphaTestUV(alpha.GeomTable(), customIndex, primIndex, bary,
                                                                (m.flags >> UV_SHIFT_METALROUGH) & 3u)).b;
    float tw = saturate(m.transmission) * (1.0 - saturate(metal));

    uint sF = GtGeomStride(ge);
    uint i0 = ge.ibuf[primIndex * 3u + 0u], i1 = ge.ibuf[primIndex * 3u + 1u], i2 = ge.ibuf[primIndex * 3u + 2u];
    float3 w = float3(1.0 - bary.x - bary.y, bary.x, bary.y);
    float3 p0 = float3(ge.vbuf[i0*sF + 0u], ge.vbuf[i0*sF + 1u], ge.vbuf[i0*sF + 2u]);
    float3 p1 = float3(ge.vbuf[i1*sF + 0u], ge.vbuf[i1*sF + 1u], ge.vbuf[i1*sF + 2u]);
    float3 p2 = float3(ge.vbuf[i2*sF + 0u], ge.vbuf[i2*sF + 1u], ge.vbuf[i2*sF + 2u]);
    float3 ng = normalize(cross(mul(o2w, float4(p1 - p0, 0.0)), mul(o2w, float4(p2 - p0, 0.0))));
    float3 nObj = w.x * float3(ge.vbuf[i0*sF + 3u], ge.vbuf[i0*sF + 4u], ge.vbuf[i0*sF + 5u])
                + w.y * float3(ge.vbuf[i1*sF + 3u], ge.vbuf[i1*sF + 4u], ge.vbuf[i1*sF + 5u])
                + w.z * float3(ge.vbuf[i2*sF + 3u], ge.vbuf[i2*sF + 4u], ge.vbuf[i2*sF + 5u]);
    // Facing from the authored (outward) vertex normals, tested in object space so non-uniform scale cannot flip it:
    // winding is not trusted to point out.
    c.entering = dot(nObj, mul(w2o, float4(dir, 0.0))) < 0.0;

    float a = 1.0;
    float4 texel = float4(1.0);
    if ((m.flags & FLAG_HAS_DIFFUSE) != 0u)
        texel = alpha.TexelLod0(m.diffuseIndex, AlphaTestUV(alpha.GeomTable(), customIndex, primIndex, bary,
                                                             (m.flags >> UV_SHIFT_DIFFUSE) & 3u));
    float vAlpha = w.x * ge.vbuf[i0*sF + 17u] + w.y * ge.vbuf[i1*sF + 17u] + w.z * ge.vbuf[i2*sF + 17u];
    float covAlpha = m.color.a * texel.a * vAlpha;
    if (m.alphaCutoff > 0.0 && covAlpha < m.alphaCutoff) return c;    // cutout hole: passes untouched
    if ((m.flags & FLAG_ALPHA_BLEND) != 0u) a = saturate(covAlpha);

    float  cosI  = abs(dot(ng, dir));
    float3 sigma = AttenuationSigma(m.attenuation.rgb, m.attenuation.w);
    float3 tint  = saturate(m.color.rgb * texel.rgb
                          * (w.x * float3(ge.vbuf[i0*sF + 14u], ge.vbuf[i0*sF + 15u], ge.vbuf[i0*sF + 16u])
                           + w.y * float3(ge.vbuf[i1*sF + 14u], ge.vbuf[i1*sF + 15u], ge.vbuf[i1*sF + 16u])
                           + w.z * float3(ge.vbuf[i2*sF + 14u], ge.vbuf[i2*sF + 15u], ge.vbuf[i2*sF + 16u])));
    if ((m.flags & FLAG_THIN_WALLED) != 0u)
    {
        float3 R, Ts; ThinSlab(cosI, m.ior, sigma, m.thickness, R, Ts);
        c.T = (1.0 - a) + a * tw * tint * Ts;
    }
    else
    {
        float ior  = max(m.ior, 1.0);
        float F    = F_Dielectric(cosI, 1.0 / ior);
        float cosT = sqrt(max(1.0 - (1.0 - cosI * cosI) / (ior * ior), 1.0e-4));
        c.T      = (1.0 - a) + a * tw * GlassInterfaceTint(tint) * (1.0 - F);
        // The straight shadow ray's chord is d / cos_i, the refracted path inside d / cos_t. The ratio is applied to
        // the summed depth, not per face: per-face sigmas leave a residue that grows with the distance to the glass.
        c.sigma     = sigma;
        c.pathRatio = max(cosI, 1.0e-4) / cosT;
        c.volume    = any(sigma > 0.0);
    }
    return c;
}

// A glass candidate the ray leaves through (outward vertex normal along dir, object space), with its world normal.
public bool GlassFaceLeaves(GtGeomEntry* geomTable, uint customIndex, uint primIndex, float2 bary, float3x4 w2o,
                            float3 dir, out float3 nWorld)
{
    GtGeomEntry ge = geomTable[customIndex];
    uint sF = GtGeomStride(ge);
    uint i0 = ge.ibuf[primIndex * 3u + 0u], i1 = ge.ibuf[primIndex * 3u + 1u], i2 = ge.ibuf[primIndex * 3u + 2u];
    float3 w = float3(1.0 - bary.x - bary.y, bary.x, bary.y);
    float3 nObj = w.x * float3(ge.vbuf[i0*sF + 3u], ge.vbuf[i0*sF + 4u], ge.vbuf[i0*sF + 5u])
                + w.y * float3(ge.vbuf[i1*sF + 3u], ge.vbuf[i1*sF + 4u], ge.vbuf[i1*sF + 5u])
                + w.z * float3(ge.vbuf[i2*sF + 3u], ge.vbuf[i2*sF + 4u], ge.vbuf[i2*sF + 5u]);
    nWorld = normalize(mul(nObj, (float3x3)w2o));   // inverse transpose of object-to-world
    return dot(nObj, mul(w2o, float4(dir, 0.0))) > 0.0;
}

// Fold every transmissive surface between origin and origin + tMax dir into a colour. Candidates arrive in any order,
// so the volume chord is summed order-free: an entering face subtracts sigma t, a leaving face adds it (exact for any
// pairing of one medium's faces); a ray that ends inside glass (light in a bulb) closes the open span at tMax, one
// that starts inside needs no correction. The refraction length ratio is the mean over the crossed faces: exact for
// a slab and a sphere (equal angles), bounded by the ratio spread times the chord otherwise.
public float3 GlassTransmittance<A : IAlphaConfirm>(A alpha, float3 origin, float3 dir, float tMax)
{
    RayDesc ray; ray.Origin = origin; ray.TMin = 0.0; ray.Direction = dir; ray.TMax = max(tMax, 0.0);
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(topLevelAS, RAY_FLAG_FORCE_NON_OPAQUE, GT_VIS_NONSHADOWING, ray);
    float3 T = float3(1.0), tau = float3(0.0), sigmaOpen = float3(0.0);
    int    open = 0;
    float  ratioSum = 0.0;
    uint   ratioN = 0u;
    // A ray query may report a triangle more than once; the first 8 crossings are deduplicated here (cheaper than
    // NO_DUPLICATE_ANY_HIT on every BLAS, which taxes all rays). A ninth is folded unchecked.
    uint2 seen[8]; uint nSeen = 0u;
    while (q.Proceed())
    {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        const uint2 key = uint2(q.CandidateInstanceID(), q.CandidatePrimitiveIndex());
        bool dup = false;
        for (uint k = 0u; k < nSeen; ++k) dup = dup || all(seen[k] == key);
        if (dup) continue;
        if (nSeen < 8u) seen[nSeen++] = key;
        GlassCrossing c = CrossGlass(alpha, q.CandidateInstanceID(), q.CandidatePrimitiveIndex(),
                                     q.CandidateTriangleBarycentrics(), q.CandidateObjectToWorld3x4(),
                                     q.CandidateWorldToObject3x4(), dir);
        T *= c.T;
        if (c.volume)
        {
            float t = q.CandidateTriangleRayT();
            tau       += c.entering ? -c.sigma * t : c.sigma * t;
            sigmaOpen += c.entering ?  c.sigma     : -c.sigma;
            open      += c.entering ? 1 : -1;
            ratioSum  += c.pathRatio;
            ++ratioN;
        }
        if (max(T.r, max(T.g, T.b)) <= 1.0e-4) { q.Abort(); return float3(0.0); }
    }
    if (open > 0) tau += max(sigmaOpen, float3(0.0)) * min(ray.TMax, 1.0e4);
    const float ratio = (ratioN > 0u) ? ratioSum / float(ratioN) : 1.0;
    return T * exp(-max(tau, float3(0.0)) * ratio);
}

// Coloured visibility: 0 behind anything solid, else the glass transmittance (1 with no glass in the TLAS).
public float3 TransmittanceFrom<A : IAlphaConfirm>(A alpha, float3 origin, float3 dir, float tMax)
{
    if (!VisibleFrom(alpha, origin, dir, tMax)) return float3(0.0);
    if (ubo.rtShadowParams.w < 0.5) return float3(1.0);
    return GlassTransmittance(alpha, origin, dir, tMax);
}

public float3 Transmittance<A : IAlphaConfirm>(A alpha, float3 x, float3 n, float3 dir, float tMax)
{
    return TransmittanceFrom(alpha, SurfaceRayOrigin(x, n, dir), dir, tMax);
}

public float3 TransmittanceToLight<A : IAlphaConfirm>(A alpha, float3 x, float3 n, float3 target)
{
    const LightRay r = RayToLight(x, n, target);
    return TransmittanceFrom(alpha, r.origin, r.dir, r.tMax);
}

public float3 TransmittanceFromHit<A : IAlphaConfirm>(A alpha, float3 x, float3 ng, float3 dir, float tMax)
{
    return TransmittanceFrom(alpha, HitRayOrigin(x, dot(ng, dir) >= 0.0 ? ng : -ng), dir, tMax);
}

// Shadow-ray tMax, dist measured from the ray's origin: stop short of an area sample's own surface.
public float ShadowTMax(bool areaSample, float dist)
{
    return areaSample ? dist * 0.999 : dist;
}

// invariant: a shadow ray from a hit to a light sample at x + dir dist is aimed from the OFFSET origin. HitRayOrigin
// moves by 256 float steps (0.5 mm at 25 m from the world origin, 4 mm at 200 m); keeping dir and dist, the ray would
// pass the back-off of a near emitter and report the emitter as its own occluder.
public void HitShadowSegment(float3 x, float3 ng, float3 dir, float dist, out float3 origin, out float3 toLight, out float len)
{
    origin = HitRayOrigin(x, dot(ng, dir) >= 0.0 ? ng : -ng);
    const float3 d = x + dir * dist - origin;
    len     = max(length(d), 1.0e-9);
    toLight = d / len;
}

// Transmittance from an exact ray hit to a light sample at distance dist (area samples stop short of their surface).
public float3 TransmittanceToLightFromHit<A : IAlphaConfirm>(A alpha, float3 x, float3 ng, float3 dir, float dist, bool areaSample)
{
    float3 origin, toLight; float len;
    HitShadowSegment(x, ng, dir, dist, origin, toLight, len);
    return TransmittanceFrom(alpha, origin, toLight, ShadowTMax(areaSample, len));
}
