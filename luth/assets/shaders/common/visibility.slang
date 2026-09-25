// The one visibility entry point: every shadow ray in the engine (sun mask, ReSTIR DI/GI, reflections, transparent,
// fog, path tracer) is built and traced here, so a light is occluded by the same geometry, alpha tests and origin
// offsets whichever path asks. The alpha confirm is a policy object because raster and RT bind the material
// tables at different sets. see arch/rendering-pipeline.md
import globals;    // ubo.rtShadowParams: y = origin epsilon along the ray, z = normal epsilon (from the sun component)
import material;   // GT_VIS_SOLID (TLAS instance masks; shadow rays never stop at transmissive instances)

// Set 0 b6: the TLAS. RtSubsystem keeps a persistent empty TLAS bound, so a static read is never null.
[[vk::binding(6, 0)]] public RaytracingAccelerationStructure topLevelAS;

public interface IAlphaConfirm
{
    // Drive the query to completion, committing only alpha-passing cutout candidates.
    void Confirm(inout RayQuery<RAY_FLAG_NONE> q);
}

// The RT geometry table (device address in the global uniforms), for passes without their own push constant.
public GtGeomEntry* GlobalGeomTable() { return (GtGeomEntry*)((uint64_t(ubo.geomTable.y) << 32) | uint64_t(ubo.geomTable.x)); }

// Origin of a ray leaving a point reconstructed from the G-buffer (depth + shading normal): the reconstruction
// error dominates (ReSTIR reconstructs at the de-jittered pixel centre from jittered depth), so a world-space epsilon
// along the normal, never below half of it and widened toward grazing, plus a margin along the ray.
public float3 SurfaceRayOrigin(float3 x, float3 n, float3 dir)
{
    float NdotL = abs(dot(n, dir));
    return x + n * (ubo.rtShadowParams.z * max(1.0 - NdotL, 0.5)) + dir * ubo.rtShadowParams.y;
}

// Origin of a ray leaving an exact ray-hit point: Wachter and Binder, RT Gems ch. 6 (offset_ray). Moves the point a
// few ulps along the geometric normal on the side the ray leaves, scaled with the coordinate magnitude, so no
// scene-scale epsilon is involved. ng must face the side the new ray travels into.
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

// True iff nothing SOLID blocks a ray from `origin` along dir up to tMax. Build origin with SurfaceRayOrigin (G-buffer
// points) or HitRayOrigin (ray hits).
public bool VisibleFrom<A : IAlphaConfirm>(A alpha, float3 origin, float3 dir, float tMax)
{
    RayDesc ray; ray.Origin = origin; ray.TMin = 0.0; ray.Direction = dir; ray.TMax = max(tMax, 0.0);
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(topLevelAS, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, GT_VIS_SOLID, ray);
    alpha.Confirm(q);
    return q.CommittedStatus() == COMMITTED_NOTHING;
}

// Visibility from a G-buffer point (n = the normal the point was reconstructed with).
public bool Visible<A : IAlphaConfirm>(A alpha, float3 x, float3 n, float3 dir, float tMax)
{
    return VisibleFrom(alpha, SurfaceRayOrigin(x, n, dir), dir, tMax);
}

// Visibility from an exact ray hit (ng = geometric normal, either orientation).
public bool VisibleFromHit<A : IAlphaConfirm>(A alpha, float3 x, float3 ng, float3 dir, float tMax)
{
    return VisibleFrom(alpha, HitRayOrigin(x, dot(ng, dir) >= 0.0 ? ng : -ng), dir, tMax);
}

// Far distance for a shadow ray from a G-buffer point toward a light sample `dist` away: stop short of an area
// light's own surface (the sample IS geometry, and the normal offset can push the origin past it) and of a delta
// light's position.
public float ShadowTMax(bool areaSample, float dist)
{
    float extra = areaSample ? ubo.rtShadowParams.z : 0.0;
    return max(dist - extra - 2.0 * ubo.rtShadowParams.y, ubo.rtShadowParams.y);
}

// The same from an exact ray hit, whose origin sits ulps off the surface: a relative back-off suffices.
public float ShadowTMaxFromHit(bool areaSample, float dist)
{
    return areaSample ? dist * 0.999 : dist;
}
