// Rays of the ReSTIR GI passes: the bounce that makes a sample, and the rays that test whether a reuse domain could
// have made it. Both leave from GiRayOrigin.
// invariant: p is the domain's TexelSurfacePoint, not the de-jittered point the targets use: that one is stable from
// frame to frame but off the surface. see arch/rendering-pipeline.md
import globals;
import restir_common;          // OctDecode
import restir_gi_common;       // GIReservoir, target, shift
import material;
import material_bindings_rt;   // CandidatePasses (Set 3 material, Set 4 bindless)
import visibility;             // TLAS (Set 0 b6), TexelRayOffset

public float3 GiRayOrigin(float3 p, float3 n, float3 dir)
{
    return p + n * TexelRayOffset(p) + dir * ubo.rtShadowParams.y;
}

// True when the domain at p reaches the sample point (a surface, or the virtual point of a sky sample).
// invariant: aimed from the offset origin. The direction from p itself runs parallel to the real segment, so on a surface
// facing the receiver the ray ends on the sample's own surface, short of the sample, and calls it occluded.
// invariant: unblended glass stops this ray because it stops the bounce ray. Blended surfaces do not, glass included:
// their coverage already decided which samples exist, and drawing it again every frame fades the history behind them.
public bool GiDomainSees(GtGeomEntry* geomTable, float3 p, float3 n, float3 samplePos)
{
    const float3 origin = GiRayOrigin(p, n, normalize(samplePos - p));
    const float3 toS    = samplePos - origin;
    const float  dist   = max(length(toS), 1e-5);
    RayDesc ray; ray.Origin = origin; ray.TMin = 0.0; ray.Direction = toS / dist; ray.TMax = ShadowTMaxFromHit(true, dist);
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(topLevelAS, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, GT_VIS_ALL, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        const uint id = q.CandidateInstanceID();
        if (CandidateIsBlended(geomTable, id)) continue;
        if (CandidatePasses(geomTable, id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(),
                            q.CandidateObjectToWorld3x4(), q.WorldRayOrigin(), q.WorldRayDirection(),
                            q.CandidateTriangleRayT()))
            q.CommitNonOpaqueTriangleHit();
    }
    return q.CommittedStatus() == COMMITTED_NOTHING;
}

// Target density the domain (pos, n) gives a sample held by the receiver at recv: zero where its own sample could not
// have been shifted here, or where the sample is out of its sight. rayPos/rayN: the point its rays leave from.
public float GiDomainTarget(GtGeomEntry* geomTable, GIReservoir r, float3 recv, float3 pos, float3 rayPos, float3 n,
                            float3 rayN)
{
    const float p = GiTargetFunction(r.samplePos, r.sampleRadiance, pos, n);
    if (p <= 0.0 || !GiShiftValid(GiReconnectionJacobian(recv, pos, r.samplePos, OctDecode(r.sampleNormalOct)))) return 0.0;
    return GiDomainSees(geomTable, rayPos, rayN, r.samplePos) ? p : 0.0;
}

// MIS weight of a candidate from the domain with density a against one with density b, both times their confidence.
public float GiPairMis(float a, float b) { return (a + b > 0.0) ? a / (a + b) : 0.0; }
