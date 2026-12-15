// Shared transparent-surface shading (sorted-blend + PPLL-store paths). Bounded material decode
// (RasterFetch) + sun (rayQuery) + cluster lights + IBL + per-fragment froxel fog. Twin of
// pbr_transparent_shading.glsl. Transparent fragments sit at depths the opaque prepass doesn't know, so
// the opaque-coupled screen-space inputs are deliberately NOT consumed here. see arch/rendering-pipeline.md
import globals;
import material;
import material_bindings_raster;  // GetMaterial + RasterFetch + RtConfirmAlphaCandidates (Set 1/2)
import mat_graph_registry;        // EvalGraphVariant: stock decode (variant 0) or the project's graph override
import pbr_lighting;              // EvalClusteredLights / EvalIblAmbient / LoadDirLight + GI_PI
import brdf;                      // SurfaceBRDF + EvalSurfBRDFTimesNdotL
import restir_common;            // DirectionalLightData
import froxel;
import visibility;
import radiance_cache;
import restir_common;             // PcgHash / RandFromSeed
import restir_gi_common;          // SampleCosHemisphere
import sky;

// Set 0 b6: TLAS via visibility (RtSubsystem keeps a persistent empty TLAS bound; a static read is never null).
// Set 6 b0: resolved volumetric in-scatter atlas (b1/b2 are the OIT heads/nodes; pbr_oit_store only).
[[vk::binding(0, 6)]] Sampler3D volInScatter;
// b3: pre-transparent scene copy (opaque + fog) for screen-space refraction; partially-bound (glass only).
[[vk::binding(3, 6)]] Sampler2D refractionBackdrop;

public struct TransparentPC
{
    public GtGeomEntry* geomTable;    // cutout alpha-test on the shadow ray; 0 until the first real TLAS build
    public uint         flags;        // bit0 = fog atlas valid (volumetric enabled this frame)
    public uint         nodeCapacity; // pbr_oit_store only
};
[[vk::push_constant]] public TransparentPC pc;

public static const uint TRANSPARENT_FLAG_FOG = 1u;

static const float TRANSPARENT_PI = 3.14159265358979;

// Radiance a ray from a transparent fragment brings back from the solid surface it hits: the cache's entry plus the
// emission that entry leaves out (emitters NEE samples; the transparent pass samples no emitter triangles itself).
// t is the hit distance (1e30 on a miss). Returns RAY_MISS, RAY_CACHED or RAY_UNKNOWN: the entry is absent or untrusted,
// so L holds the emission alone, whoever samples it, and the caller supplies the reflected part.
static const uint RAY_MISS = 0u, RAY_CACHED = 1u, RAY_UNKNOWN = 2u;
uint RadianceAlongRay(float3 x, float3 n, float3 dir, out float3 L, out float t)
{
    L = float3(0.0); t = 1.0e30;
    RayDesc ray; ray.Origin = SurfaceRayOrigin(x, n, dir); ray.TMin = 0.0; ray.Direction = dir; ray.TMax = 1.0e30;
    RayQuery<RAY_FLAG_NONE> rq;
    rq.TraceRayInline(topLevelAS, RAY_FLAG_NONE, GT_VIS_SOLID, ray);
    RasterAlphaConfirm alpha; alpha.geomTable = pc.geomTable;
    alpha.Confirm(rq);
    if (rq.CommittedStatus() == COMMITTED_NOTHING) return RAY_MISS;
    t = rq.CommittedRayT();
    HitGeometry g = GatherHitGeometry(pc.geomTable, rq.CommittedInstanceID(), rq.CommittedPrimitiveIndex(),
                                      rq.CommittedTriangleBarycentrics(), rq.CommittedObjectToWorld3x4(), dir);
    const bool known = CacheQuery(g.pos, g.ng, L);
    if (!known) L = float3(0.0);
    if (!known || GtIsEmissiveLight(pc.geomTable[rq.CommittedInstanceID()]))
    {
        GPUMaterialData m = GetMaterial(g.materialSlot);   // stock decode: an emissive graph is not evaluated here
        float3 Le = m.emissive.rgb * (m.emissive.a * ubo.exposureParams.x);
        if ((m.flags & FLAG_HAS_EMISSIVE) != 0u) Le *= alpha.TexelLod0(m.emissiveIndex, SelectUV(m.flags, UV_SHIFT_EMISSIVE, g.uv0, g.uv1)).rgb;
        L += Le;
    }
    return known ? RAY_CACHED : RAY_UNKNOWN;
}

// The face a ray inside closed glass leaves through: distance and outward normal. False when none follows.
bool GlassExit(float3 p, float3 dir, out float t, out float3 n)
{
    t = 0.0; n = dir;
    RayDesc ray; ray.Origin = p; ray.TMin = 1.0e-4; ray.Direction = dir; ray.TMax = 1.0e3;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(topLevelAS, RAY_FLAG_FORCE_NON_OPAQUE, GT_VIS_NONSHADOWING, ray);
    while (q.Proceed())
    {
        float3 nc;
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE
            && GlassFaceLeaves(pc.geomTable, q.CandidateInstanceID(), q.CandidatePrimitiveIndex(),
                               q.CandidateTriangleBarycentrics(), q.CandidateWorldToObject3x4(), dir, nc))
        {
            q.CommitNonOpaqueTriangleHit();   // later candidates are nearer, so the last commit is the exit
            n = nc;
        }
    }
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
    t = q.CommittedRayT();
    return true;
}

// Light a face reflects back into the glass (its share of the path is `weight`), followed until it leaves again. These
// paths seldom end on the screen: each exit reads the cache, the sky on a miss, or `unknown` at a surface without a
// trusted entry (never sky indoors). Cache and sky know no fog, so the exit leg and viewT, the fog between the camera
// and the glass, apply here; `unknown` comes from the fogged backdrop.
// invariant: the last leg leaves whole, so the bounded walk returns no black remainder.
float3 GlassInternalRadiance(float3 p, float3 dir, float ior, float3 sigma, float roughness, float weight, float viewT,
                             float3 unknown)
{
    float3 L = float3(0.0), T = float3(weight);
    const uint kLegs = 4u;
    for (uint leg = 0u; leg < kLegs; ++leg)
    {
        float t; float3 n;
        const bool closed = GlassExit(p, dir, t, n);
        p += dir * t;
        T *= exp(-sigma * t);
        const float F = closed ? F_Dielectric(saturate(dot(dir, n)), ior) : 0.0;
        const bool  last = !closed || leg + 1u == kLegs || F * max(T.r, max(T.g, T.b)) < 0.02;
        if (last || F < 1.0)
        {
            const float3 d = (closed && F < 1.0) ? refract(dir, -n, ior) : dir;
            float3 Lo; float tHit;
            const uint r = RadianceAlongRay(p, n, d, Lo, tHit);
            // An emitter without a trusted entry still gives its own light.
            if (r != RAY_MISS && ((r == RAY_UNKNOWN && all(Lo == 0.0)) || !CacheFlag(CACHE_ON) || !CacheFlag(CACHE_TRANSPARENT)))
                Lo = unknown;
            else
            {
                if (r == RAY_MISS) Lo = (roughness < 0.1) ? SkyRadiance(d) : PrefilteredSky(d, roughness) * ubo.iblIntensity;
                const float4 fog = ((pc.flags & TRANSPARENT_FLAG_FOG) != 0u) ? FogSegment(p, d, tHit) : float4(0.0, 0.0, 0.0, 1.0);
                Lo = (Lo * fog.a + fog.rgb) * viewT;
            }
            L += T * Lo * (last ? 1.0 : 1.0 - F);
        }
        if (last) break;
        T  *= F;
        dir = reflect(dir, -n);
    }
    return L;
}

// The 2x2 quad's mean of v. Fragments of a quad belong to one triangle, and helper lanes trace like the others, so every
// lane holds a sample of the same surface.
float4 QuadMean(float4 v, uint2 px)
{
    v += ddx_fine(v) * ((px.x & 1u) != 0u ? -0.5 : 0.5);
    return v + ddy_fine(v) * ((px.y & 1u) != 0u ? -0.5 : 0.5);
}

// Sample k of the quad's R2 sequence (Roberts 2018), shifted by a hash of the quad: the four lanes and the frames after
// each other fill the square evenly, which is what lets TAA average the ray out.
float2 QuadSequence(uint2 px, uint frame)
{
    const uint2 q = px >> 1u;
    const uint  h = PcgHash(q.x ^ PcgHash(q.y));
    const uint  k = frame * 4u + (px.x & 1u) + 2u * (px.y & 1u);
    return float2(h + k * 3242174889u, PcgHash(h) + k * 2447445414u) * exp2(-32.0);
}

// Own sun-shadow ray: the screen-space mask is coupled to opaque depth, wrong for glass.
float3 TraceSunShadow(float3 worldPos, float3 N)
{
    if (ubo.rtShadowParams.x < 0.5) return float3(1.0);   // the sun casts no shadows
    float3 L = normalize(-LoadDirLight().direction);
    if (dot(N, L) <= 0.0) return float3(0.0);
    RasterAlphaConfirm alpha; alpha.geomTable = pc.geomTable;
    return Transmittance(alpha, worldPos, N, L, 1.0e30);
}

// Full transparent radiance: sun + clustered point lights + IBL + emission, fogged at the fragment's
// depth. Discards below alphaCutoff (inside the decode). Returns straight alpha; `through` is the share of everything
// behind the fragment that still shows, per channel: pixel = color.rgb * color.a + behind * through.
// invariant: a thin sheet passes what lies behind it, so `behind` may be more glass; only closed glass, which bends the
// view, paints the opaque backdrop into its own colour and hides the transparent layers behind it.
// A zero-alpha fragment is discarded before lighting: no colour contribution, and not pickable (no EntityID write).
// alpha8: the caller stores alpha as 8 bits (PPLL node), so zero means rounds to 0; otherwise exactly 0. The two
// paths therefore differ for alpha in (0, 0.5/255): the sorted path still shades, blends and picks it.
public float4 EvalTransparentSurfaceColor(uint materialIndex, uint shadeMode, float2 uv0, float2 uv1,
                                          float3 T, float3 B, float3 N, bool frontFacing,
                                          float3 worldPos, float4 fragCoord, float4 vertexColor, bool alpha8,
                                          out float3 through, out float reactive)
{
    through  = float3(0.0);   // the debug views below are opaque
    reactive = 1.0;
    // Decode through the shared variant registry so a node-graph material renders its routing here
    // exactly as the RT hit does (material_bindings_rt twin); variant 0 = stock channel decode.
    GPUMaterialData m = GetMaterial(materialIndex);
    RasterFetch rf;
    rf.mipBias   = RasterMipBias(m);
    rf.paramBase = materialIndex * MAT_GRAPH_STRIDE;
    rf.texBase   = materialIndex * MAT_TEX_STRIDE;
    rf.worldPos  = worldPos;
    rf.viewDir   = normalize(ubo.cameraPos - worldPos);
    rf.time      = ubo.time;
    rf.ndotv     = saturate(dot(normalize(N), rf.viewDir));
    rf.worldNormal = normalize(N);
    rf.tangentViewDir = float3(dot(rf.viewDir, T), dot(rf.viewDir, B), dot(rf.viewDir, N));
    MaterialInputs mi = EvalGraphVariant<RasterFetch>(GraphVariant(m.flags), m, uv0, uv1, rf);
    mi.baseColor *= vertexColor;   // per-vertex color modulates albedo (matches the opaque path); white = no-op
    // Zero-coverage early out, the same alpha the end of this function returns (glass covers by its transmission).
    // Sponza's dirt decal spans half the screen and ~7% of its fragments land here.
    const uint2 px    = uint2(fragCoord.xy);
    const float cov   = ((m.flags & FLAG_ALPHA_BLEND) != 0u) ? mi.baseColor.a : 1.0;
    const bool  cut   = mi.baseColor.a < m.alphaCutoff;
    const bool  empty = !(mi.transmission > 0.0 && mi.metallic < 1.0)
                     && (alpha8 ? (saturate(cov) * 255.0 + 0.5 < 1.0) : (cov <= 0.0));
    // invariant: read before the discards. discard ends its lane, and a quad with an ended lane has no derivatives.
    // Closed glass shades from its entering face only: the volume and the far face are folded into that fragment.
    const bool  farFace   = mi.transmission > 0.0 && (m.flags & FLAG_THIN_WALLED) == 0u && !frontFacing;
    const bool  wholeQuad = QuadMean(float4((cut || empty || farFace) ? 1.0 : 0.0), px).x == 0.0;
    if (cut || farFace) discard;

    float3 nrm = FinishShadingNormal<RasterFetch>(mi, m, uv0, uv1, T, B, N, true, rf);
    if (!frontFacing) nrm = -nrm;
    mi.roughness = SpecularAA(mi.roughness, nrm, ubo.specAaParams.xy);
    if (mi.clearcoat > 0.0) mi.clearcoatRoughness = SpecularAA(mi.clearcoatRoughness, nrm, ubo.specAaParams.xy);

    // ShadeMode debug overrides for the material-channel modes (alpha 1.0). Screen-space / opaque-coupled
    // modes (AO, sun mask, raw GI/DI/reflection, entityID) do not apply to transparent fragments: the
    // opaque-coupled inputs are not bound here (see the file header).
    if (shadeMode == 1u)  return float4(mi.baseColor.rgb, 1.0);    // Unlit
    if (shadeMode == 2u)  return float4(0.45, 0.85, 1.0, 1.0);     // Wireframe (flat)
    if (shadeMode == 3u)  return float4(nrm * 0.5 + 0.5, 1.0);     // Normals
    const float3 emission = mi.emissive * ubo.exposureParams.x;   // nits -> pre-exposed
    if (shadeMode == 13u) return float4(emission, 1.0);            // Emission
    if (shadeMode == 14u) return float4(mi.metallic.xxx, 1.0);     // Metallic
    if (shadeMode == 15u) return float4(mi.occlusion.xxx, 1.0);    // Occlusion

    if (empty) discard;

    float3 V  = normalize(ubo.cameraPos - worldPos);
    float3 Lo = float3(0.0);

    // Shared BRDF surface (base + clear-coat + anisotropy).
    SurfaceBRDF surf = MakeSurfaceBRDF(nrm, T, B, true, V, mi.baseColor.rgb, mi.metallic, mi.roughness, mi.specular,
                                       mi.clearcoat, mi.clearcoatRoughness, mi.anisotropy, mi.anisotropyRotation,
                                       mi.transmission, mi.ior, frontFacing, mi.sheenColor, mi.sheenRoughness,
                                       mi.subsurfaceColor, mi.subsurfaceRadius, mi.subsurfaceThickness);
    if (mi.transmission > 0.0)
        SetGlass(surf, V, (m.flags & FLAG_THIN_WALLED) != 0u, mi.ior,
                 AttenuationSigma(mi.attenuationColor, mi.attenuationDistance), mi.thickness);

    float3 sunVis = TraceSunShadow(worldPos, nrm);
    DirectionalLightData dl = LoadDirLight();
    float3 dirRadiance = dl.color * dl.intensity;
    Lo += EvalSurfBRDFTimesNdotL(normalize(-dl.direction), dirRadiance, V, surf) * sunVis;

    RasterAlphaConfirm alpha; alpha.geomTable = pc.geomTable;
    Lo += EvalClusteredLights(alpha, fragCoord, worldPos, V, surf);

    IblResult ibl = EvalIblAmbient(surf, V, mi.occlusion, ubo.iblIntensity, 1.0);
    float3 color = ibl.ambient + Lo + emission;

    // The cache replaces the unoccluded sky: diffuse irradiance from one cosine ray, specular from one ray along R
    // (prefiltered sky on a miss). A ray that finds no trusted entry keeps that term's IBL rather than going black.
    // Only an emitter's own light is certain there. The diffuse ray is shared by its 2x2 quad, then TAA filters both.
    if (CacheFlag(CACHE_TRANSPARENT) && CacheFlag(CACHE_ON))
    {
        // A lobe with zero weight (the diffuse of a metal) has a zero IBL term too, so either ray outcome adds
        // exactly nothing: skip its ray.
        const float3 face = frontFacing ? normalize(N) : -normalize(N);
        float tHit;
        const float3 diffW = surf.albedo * (surf.diffuseW * surf.baseScale * mi.occlusion);
        // invariant: the lanes of a whole quad take this branch together, or a derivative reads a lane without a sample.
        const bool lit = any(diffW != 0.0);
        if (wholeQuad ? QuadMean(float4(lit ? 1.0 : 0.0), px).x > 0.0 : lit)
        {
            float pdf; float3 L;
            const float3 d = SampleCosHemisphere(face, QuadSequence(px, ubo.geomTable.z), pdf);
            const uint dr = RadianceAlongRay(worldPos, face, d, L, tHit);
            float4 E = float4(dr == RAY_MISS ? SkyRadiance(d) : L, dr != RAY_UNKNOWN ? 1.0 : 0.0);
            if (wholeQuad) E = max(QuadMean(E, px), 0.0);   // rounding next to a bright lane
            color += diffW * E.rgb - ibl.diffuseIBL * E.a;   // a = the share of the quad's rays that replaces the IBL
        }
        if (any(ibl.envBRDF != 0.0))
        {
            float3 R = reflect(-V, nrm);
            float3 Ls;
            const uint sr = RadianceAlongRay(worldPos, face, R, Ls, tHit);
            color += (sr == RAY_MISS ? PrefilteredSky(R, mi.roughness) * ubo.iblIntensity : Ls) * ibl.envBRDF;
            if (sr != RAY_UNKNOWN) color -= ibl.specularIBL * (ubo.iblIntensity * mi.occlusion);
        }
    }

    // Per-fragment froxel fog at the fragment's depth (the fullscreen composite already fogged opaque). The backdrop
    // holds this segment's in-scatter too, so glass takes it out again (max: the fog varies between the two pixels).
    float4 fog = float4(0.0, 0.0, 0.0, 1.0);
    if ((pc.flags & TRANSPARENT_FLAG_FOG) != 0u)
    {
        const float  viewZ = FroxelDepthToViewZ(fragCoord.z, ubo.nearZ, ubo.farZ);
        const float3 toFrag = worldPos - ubo.cameraPos;
        fog = FogAlongRay(volInScatter, fragCoord.xy / ubo.viewportSize, normalize(toFrag),
                          length(toFrag) / max(viewZ, 1.0e-4), viewZ, 0.0);
        color = color * fog.a + fog.rgb;
    }

    // Screen-space refraction (documented deviation, Option-A shape): sample the pre-transparent scene copy
    // along the refracted view ray, tint by Beer-Lambert over the glass chord, weight by (1-Fresnel)*transmission.
    // The refracted background replaces the straight-through view (alpha -> 1); the true refracted/absorbed
    // reference is the PathTrace oracle. see arch/rendering-pipeline.md
    // Base-colour alpha is coverage only in a blended render mode (the ray side's rule); glass routed here from an
    // opaque mode covers fully.
    float  alphaOut = cov;
    float3 sheet    = float3(0.0);
    reactive = cov;   // share of the pixel that the motion vectors behind it do not describe
    if (surf.thinSheet)
    {
        // Thin sheet: whatever lies behind is seen straight through (no bend), filtered by the sheet's transmittance
        // and tinted by the base colour, the same sheet the PT and the shadow rays use.
        const float tw = mi.transmission * (1.0 - mi.metallic);
        sheet    = surf.sheetT * (tw * surf.baseScale);
        color   -= fog.rgb * sheet;
        alphaOut = lerp(cov, 1.0, tw);
        // The view through it moves as the motion vectors say; the light the sheet itself gives off does not. Its share
        // is of the whole pixel, so the opaque scene behind counts, though other layers may cover it.
        reactive = cov * (1.0 - tw);
        if (any(emission > 0.0))
        {
            const float3 w     = float3(0.2126, 0.7152, 0.0722);
            const float3 whole = color + refractionBackdrop.SampleLevel(fragCoord.xy / ubo.viewportSize, 0.0).rgb * sheet;
            reactive = cov * saturate(max(1.0 - tw, dot(emission, w) * fog.a / max(dot(whole, w), 1.0e-6)));
        }
    }
    else if (mi.transmission > 0.0)
    {
        float  tw     = mi.transmission * (1.0 - mi.metallic);
        float  relEta = frontFacing ? (1.0 / mi.ior) : mi.ior;
        float3 rRefr  = refract(-V, nrm, relEta);
        if (dot(rRefr, rRefr) > 1.0e-6)   // 0 under total internal reflection -> keep the straight-through view
        {
            // Chord = distance to the nearest face the refracted ray leaves through (see arch/rendering-pipeline.md);
            // an open mesh with none keeps the authored thickness.
            float chord = mi.thickness;
            float tExit = 1.0;   // the far face's transmittance (1 - F), 0 under total internal reflection
            float3 nExit = float3(0.0); float tFace;
            if (frontFacing && GlassExit(worldPos, rRefr, tFace, nExit))
            {
                chord = tFace;
                tExit = 1.0 - F_Dielectric(saturate(dot(rRefr, nExit)), mi.ior);
            }
            float3 exitP  = worldPos + rRefr * chord;
            float4 clip   = WorldToClip(exitP);
            float2 refrUV = (clip.w > 1.0e-4) ? (clip.xy / clip.w * float2(0.5, 0.5) + 0.5)
                                              : (fragCoord.xy / ubo.viewportSize);
            const float3 sigma = AttenuationSigma(mi.attenuationColor, mi.attenuationDistance);
            float3 beer   = exp(-sigma * chord);
            // Roughness-driven frost: a rough interface scatters the transmitted view, so blur the backdrop by
            // roughness (Vogel disk, per-fragment rotated to dither) -- makes the raster path respond to roughness
            // like the PT BTDF. Screen-space can't model internal scatter, so PT stays the oracle for frosted glass.
            float  blurR = mi.roughness * mi.roughness * 0.12;   // GGX-alpha scaled screen-space radius
            float  rot   = frac(sin(dot(fragCoord.xy, float2(12.9898, 78.233))) * 43758.5453) * 6.2831853;
            float3 back  = float3(0.0);
            [unroll] for (int i = 0; i < 16; ++i)
            {
                float  rr = sqrt((float(i) + 0.5) / 16.0) * blurR;
                float  th = float(i) * 2.399963 + rot;   // golden angle
                float2 uv = clamp(refrUV + float2(cos(th), sin(th)) * rr, float2(0.0), float2(1.0));
                back += refractionBackdrop.SampleLevel(uv, 0.0).rgb;
            }
            back = max(back * (1.0 / 16.0) - fog.rgb, float3(0.0));
            if (tExit < 1.0)
                back = back * tExit + GlassInternalRadiance(exitP, reflect(rRefr, -nExit), mi.ior, sigma, mi.roughness,
                                                            1.0 - tExit, fog.a, back);
            back *= beer * saturate(mi.baseColor.rgb);   // tinted once per passage
            color        += back * (1.0 - surf.glassR) * (tw * surf.baseScale);
            alphaOut      = lerp(cov, 1.0, tw);   // glass provides its own (refracted) background
            reactive      = alphaOut;
        }
    }

    through = float3(1.0 - alphaOut) + sheet * alphaOut;
    return float4(color, alphaOut);
}

// The same result for one fixed-function blend (src ONE, dst SRC_ALPHA), which passes a single share of what lies behind:
// the smallest channel. The tint above that share reads the opaque backdrop, exact for a single sheet. Behind a tinted
// sheet a second layer is too dark itself and filters that backdrop part too little. The node list (pbr_oit_store)
// carries the colour and has no such limit.
public float4 SingleShareBlend(float4 c, float3 through, float2 uv)
{
    const float share = min(through.r, min(through.g, through.b));
    float3 C = c.rgb * c.a;
    if (any(through != share.xxx)) C += refractionBackdrop.SampleLevel(uv, 0.0).rgb * (through - share);
    return float4(C, share);
}
