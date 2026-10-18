// Environment importance sampling: a Walker alias table over an equirect downsample of the baked (sun-extracted)
// sky, texel weight = luminance x solid angle (IBLPrecompute.cpp BuildEnvTable). Inside a texel a direction is
// uniform in (phi, y = sin(latitude)), so its solid-angle pdf is p_texel / (dphi dy) and EnvPdf inverts it exactly.
// Directions are world space; the table lives in sky space (SkyDir). see arch/rendering-pipeline.md
import globals;

// One texel: alias threshold, alias index, the texel's own probability.
struct EnvAliasEntry { float threshold; uint alias; float prob; uint pad; }

static const float ENV_PI = 3.14159265358979;

EnvAliasEntry* EnvTable() { return (EnvAliasEntry*)((uint64_t(ubo.envTable.y) << 32) | uint64_t(ubo.envTable.x)); }

public bool EnvTableReady() { return ubo.envTable.z != 0u && (ubo.envTable.x | ubo.envTable.y) != 0u; }

float3 SkyToWorld(float3 d)
{
    const float c = ubo.skyParams.x, s = ubo.skyParams.y;
    return float3(c * d.x - s * d.z, d.y, s * d.x + c * d.z);
}

float RowY(uint r, uint H) { return sin(ENV_PI * (float(r) / float(H) - 0.5)); }

// Draws a world direction and its solid-angle pdf (u3 decides the alias: reusing u0's fraction would quantize it).
public float3 SampleEnvDirection(float u0, float u1, float u2, float u3, out float pdf)
{
    const uint W = ubo.envTable.z, H = ubo.envTable.w, N = W * H;
    uint  i  = min(uint(u0 * float(N)), N - 1u);
    EnvAliasEntry e = EnvTable()[i];
    uint texel = (u3 < e.threshold) ? i : e.alias;
    float p = EnvTable()[texel].prob;
    uint c = texel % W, r = texel / W;
    float phi = ((float(c) + u1) / float(W) - 0.5) * 2.0 * ENV_PI;
    float y0 = RowY(r, H), y1 = RowY(r + 1u, H);
    float y  = lerp(y0, y1, u2);
    float cl = sqrt(max(1.0 - y * y, 0.0));
    pdf = p / ((2.0 * ENV_PI / float(W)) * max(y1 - y0, 1.0e-12));
    return SkyToWorld(float3(cl * cos(phi), y, cl * sin(phi)));
}

// Solid-angle pdf with which SampleEnvDirection draws world direction w.
public float EnvPdf(float3 w)
{
    const uint W = ubo.envTable.z, H = ubo.envTable.w;
    float3 d = SkyDir(w);
    float u = atan2(d.z, d.x) / (2.0 * ENV_PI) + 0.5;
    float v = asin(clamp(d.y, -1.0, 1.0)) / ENV_PI + 0.5;
    uint c = min(uint(u * float(W)), W - 1u), r = min(uint(v * float(H)), H - 1u);
    float p = EnvTable()[r * W + c].prob;
    return p / ((2.0 * ENV_PI / float(W)) * max(RowY(r + 1u, H) - RowY(r, H), 1.0e-12));
}
