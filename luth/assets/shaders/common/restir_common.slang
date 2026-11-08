// ReSTIR DI shared types + helpers (Bitterli 2020). Reservoir layout mirrors the C++ GPUReservoir
// (RtRestirSubsystem). Re-exports the light model, so every ReSTIR / RT consumer sees one light API.
// see arch/rendering-pipeline.md
__exported import lights;

// 32 B, std430. lightIndex is the unified light index (lights.slang: bit 31 = triangle, else a stable local
// slot); RESTIR_NO_LIGHT (all-ones) stays reserved. histDepth/histOctN self-carry the origin
// pixel's geometry (written by the spatial pass, read by temporal validation). uvPacked = the sampled
// sample uv (unorm16x2: triangle barycentric or sphere-light point), re-instantiated at every reuse/shade site.
public struct Reservoir
{
    public uint  lightIndex;   // unified light index (lights.slang); RESTIR_NO_LIGHT = empty
    public float W;            // unbiased contribution weight (Bitterli 2020)
    public float wSum;         // running sum of resampling weights
    public uint  M;            // sample count / confidence
    public float targetPdf;    // p-hat of the selected sample
    public float histDepth;    // origin-pixel raw depth (temporal-validation self-carry)
    public uint  histOctN;     // origin-pixel oct normal, f16x2 (packed; float round-trip loses denormals)
    public uint  uvPacked;     // sampled light-surface uv, unorm16x2 (unused by punctual lights)
    // Glass transmittance of the final sample (RGB10 unorm), written by the spatial pass with the final visibility
    // and multiplied in only at shade: W stays binary, so a fractional colour never compounds through history.
    public uint  transmit;
}

public uint PackTransmit(float3 T)
{
    uint3 q = uint3(saturate(T) * 1023.0 + 0.5);
    return q.x | (q.y << 10u) | (q.z << 20u);
}

public float3 UnpackTransmit(uint p)
{
    return float3(float(p & 0x3FFu), float((p >> 10u) & 0x3FFu), float((p >> 20u) & 0x3FFu)) * (1.0 / 1023.0);
}

public static const uint RESTIR_NO_LIGHT = 0xFFFFFFFFu;

public void ReservoirReset(out Reservoir r)
{
    r.lightIndex = RESTIR_NO_LIGHT;
    r.W = 0.0; r.wSum = 0.0; r.M = 0u; r.targetPdf = 0.0;
    r.histDepth = 0.0; r.histOctN = 0u; r.uvPacked = 0u; r.transmit = 0x3FFFFFFFu;
}

// Stream one candidate into the reservoir (weighted reservoir sampling, Chao 1982). uvPacked travels with
// the winning candidate (the triangle barycentric; 0 for points).
public void ReservoirUpdate(inout Reservoir r, uint lightIndex, uint uvPacked, float targetPdf, float w, float rnd)
{
    r.wSum += w;
    r.M    += 1u;
    if (r.wSum > 0.0 && rnd * r.wSum <= w) { r.lightIndex = lightIndex; r.uvPacked = uvPacked; r.targetPdf = targetPdf; }
}

public void ReservoirFinalize(inout Reservoir r)
{
    r.W = (r.targetPdf > 0.0 && r.M > 0u) ? FiniteW((r.wSum / r.targetPdf) / float(r.M)) : 0.0;
}

// Confidence-weighted spatiotemporal combine (Bitterli 2020); targetPdfAtCurr re-evaluated per pixel.
public void ReservoirMerge(inout Reservoir c, uint lightIndex, uint uvPacked, float targetPdfAtCurr, float Wsrc, uint Msrc, float rnd)
{
    float w = targetPdfAtCurr * Wsrc * float(Msrc);
    c.wSum += w;
    c.M    += Msrc;
    if (c.wSum > 0.0 && rnd * c.wSum <= w) { c.lightIndex = lightIndex; c.uvPacked = uvPacked; c.targetPdf = targetPdfAtCurr; }
}

// Selection-reporting merge for BASIC bias correction: returns true when this candidate is chosen, so the
// caller can record which domain won (needed for the pi / piSum generalized-balance normalization).
public bool ReservoirMergeSel(inout Reservoir c, uint lightIndex, uint uvPacked, float targetPdfAtCurr, float Wsrc, uint Msrc, float rnd)
{
    float w = targetPdfAtCurr * Wsrc * float(Msrc);
    c.wSum += w;
    c.M    += Msrc;
    if (c.wSum > 0.0 && rnd * c.wSum <= w) { c.lightIndex = lightIndex; c.uvPacked = uvPacked; c.targetPdf = targetPdfAtCurr; return true; }
    return false;
}

// invariant: a reservoir's W is finite. A non-finite W is absorbing under reuse (0 x inf = NaN spreads through every
// temporal and spatial merge, and the shade pass zeroes NaN pixels), so it is clamped to zero where it is made.
public float FiniteW(float w) { return (isnan(w) || isinf(w)) ? 0.0 : w; }

// RTXDI BASIC finalize W = wSum selPi / (selTgt piSum), divided in two steps: selTgt and piSum are each > 0 but their
// product underflows for faint grazing samples, which turned W into inf/NaN.
public float BasicW(float wSum, float selPi, float selTgt, float piSum)
{
    return FiniteW((wSum / selTgt) * (selPi / piSum));
}

public float Luminance(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// PCG hash -> uint; RandFromSeed advances the stream and returns [0,1).
public uint PcgHash(uint v)
{
    uint state = v * 747796405u + 2891336453u;
    uint word  = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}
public float RandFromSeed(inout uint seed) { seed = PcgHash(seed); return float(seed) * (1.0 / 4294967296.0); }

// Per-pass stream: the same pixel + frame hashed with a pass salt, so GI, reflections and DI do not draw
// correlated random numbers at one pixel (they used to share PcgHash(pixel ^ frame * k) verbatim).
public uint PassSeed(uint flatIdx, uint frameSeed, uint passSalt)
{
    return PcgHash(flatIdx ^ (frameSeed * 2654435761u) ^ PcgHash(passSalt + 0x9E3779B9u));
}

// Octahedral decode: inverse of slim_gbuffer.frag OctEncode.
public float3 OctDecode(float2 enc)
{
    enc = enc * 2.0 - 1.0;
    float3 n = float3(enc.xy, 1.0 - abs(enc.x) - abs(enc.y));
    float t = max(-n.z, 0.0);
    n.x += (n.x >= 0.0) ? -t : t;
    n.y += (n.y >= 0.0) ? -t : t;
    return normalize(n);
}

// Pack/unpack an octahedral normal (RG16F-sourced, so f16 is lossless) into one uint for the reservoir
// self-carry. Mirrors the GI visNormalPacked convention; the packed field MUST be a uint (a float
// round-trip canonicalizes denormals). see arch/rendering-pipeline.md
public uint   PackOctN(float2 o)  { return f32tof16(o.x) | (f32tof16(o.y) << 16u); }
public float2 UnpackOctN(uint p)  { return float2(f16tof32(p), f16tof32(p >> 16u)); }

// One DrawLight candidate; advances seed by exactly four draws, keeping consumers' RNG streams aligned.
public void DrawLightCandidate(ByteAddressBuffer lb, inout uint seed, out uint lightIndex, out uint uvPacked, out float invSourcePdf)
{
    float4 u;
    u.x = RandFromSeed(seed); u.y = RandFromSeed(seed); u.z = RandFromSeed(seed); u.w = RandFromSeed(seed);
    DrawLight(lb, u, lightIndex, uvPacked, invSourcePdf);
}
