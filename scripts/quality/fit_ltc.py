"""Fits linearly transformed cosines (Heitz et al. 2016) to the engine's GGX lobe and writes the table area lights use.

The target is the engine's own isotropic specular lobe, GGX D times the height-correlated Smith visibility times NdotL
(common/ggx.slang), with F = 1, normalised to unit integral. For each (roughness, sqrt(1 - cos theta_v)) cell of a
64 x 64 grid the LTC matrix M = [[a, 0, b], [0, c, 0], [d, 0, 1]] (view in the xz plane) is fitted by Nelder-Mead on
the cubed difference estimated with multiple importance sampling from both distributions, starting from the
neighbouring cell's fit. The magnitude is NOT tabulated: shading scales the normalised integral by the surface's own
directional specular albedo, so Fresnel, multiple scattering and coat stay the BSDF's business.

Output: luth/source/luth/renderer/lighting/LtcTable.inl, 64 x 64 float4 = M^-1 normalised (m00, m02, m11, m20) with
m22 = 1, row = roughness, column = sqrt(1 - cos theta_v).

Known limit: below roughness 0.2 the fit leaks energy off the mirror lobe; common/ltc.slang clamps its lookups to 0.2.

Run:  python scripts/quality/fit_ltc.py [--n 64] [--samples 32]
"""
import math
import os
import sys

import numpy as np

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = os.environ.get('LTC_OUT', os.path.join(REPO, 'luth', 'source', 'luth', 'renderer', 'lighting', 'LtcTable.inl'))
N = int(sys.argv[sys.argv.index('--n') + 1]) if '--n' in sys.argv else 64
S = int(sys.argv[sys.argv.index('--samples') + 1]) if '--samples' in sys.argv else 32
MIN_ALPHA = 1.0e-4


def ggx_fcos(V, L, r):
    """Engine GGX lobe (F = 1) times NdotL; V (3,), L (n, 3) in the shading frame, N = +z."""
    a = max(r * r, MIN_ALPHA)
    a2 = a * a
    NoL = L[:, 2]
    NoV = max(V[2], 1.0e-4)
    H = L + V
    H /= np.linalg.norm(H, axis=1, keepdims=True)
    NoH = np.clip(H[:, 2], 0.0, 1.0)
    d = NoH * NoH * (a2 - 1.0) + 1.0
    D = a2 / np.maximum(math.pi * d * d, 1.0e-7)
    nl = np.maximum(NoL, 1.0e-4)
    gv = nl * math.sqrt(NoV * NoV * (1.0 - a2) + a2)
    gl = NoV * np.sqrt(nl * nl * (1.0 - a2) + a2)
    vis = 0.5 / np.maximum(gv + gl, 1.0e-7)
    return np.where(NoL > 0.0, D * vis * NoL, 0.0)


def sample_ggx_vndf(V, r, u1, u2):
    """Heitz 2018 VNDF sample of the reflected direction; returns L (n, 3)."""
    a = max(r * r, MIN_ALPHA)
    Vh = np.array([a * V[0], a * V[1], V[2]]); Vh /= np.linalg.norm(Vh)
    lensq = Vh[0] ** 2 + Vh[1] ** 2
    T1 = np.array([-Vh[1], Vh[0], 0.0]) / math.sqrt(lensq) if lensq > 0 else np.array([1.0, 0.0, 0.0])
    T2 = np.cross(Vh, T1)
    rr = np.sqrt(u1); phi = 2.0 * math.pi * u2
    t1 = rr * np.cos(phi); t2 = rr * np.sin(phi)
    s = 0.5 * (1.0 + Vh[2])
    t2 = (1.0 - s) * np.sqrt(np.maximum(1.0 - t1 * t1, 0.0)) + s * t2
    Nh = t1[:, None] * T1 + t2[:, None] * T2 + np.sqrt(np.maximum(1.0 - t1 * t1 - t2 * t2, 0.0))[:, None] * Vh
    H = np.stack([a * Nh[:, 0], a * Nh[:, 1], np.maximum(Nh[:, 2], 0.0)], axis=1)
    H /= np.linalg.norm(H, axis=1, keepdims=True)
    return 2.0 * np.sum(H * V, axis=1, keepdims=True) * H - V


def ltc_eval(M, Minv, detMinv, L):
    Lo = L @ Minv.T
    l = np.linalg.norm(Lo, axis=1)
    Lo /= l[:, None]
    return np.maximum(Lo[:, 2], 0.0) / math.pi * abs(detMinv) / (l ** 3)


def ltc_sample(M, u1, u2):
    r = np.sqrt(u1); phi = 2.0 * math.pi * u2
    Lc = np.stack([r * np.cos(phi), r * np.sin(phi), np.sqrt(np.maximum(1.0 - u1, 0.0))], axis=1)
    L = Lc @ M.T
    return L / np.linalg.norm(L, axis=1, keepdims=True)


def make_M(p):
    a, b, c, d = p
    return np.array([[a, 0.0, b], [0.0, c, 0.0], [d, 0.0, 1.0]])


g = (np.arange(S) + 0.5) / S
U1, U2 = [x.ravel() for x in np.meshgrid(g, g)]


def fit_error(p, V, r, norm, Lt, ft):
    M = make_M(p)
    det = np.linalg.det(M)
    if det <= 1.0e-6 or p[0] <= 0.0 or p[2] <= 0.0: return 1.0e10
    Minv = np.linalg.inv(M); detMinv = 1.0 / det
    # Samples from the target (precomputed) and from the LTC; balance heuristic over both normalised densities.
    Lo = ltc_sample(M, U1, U2)
    do_t = ltc_eval(M, Minv, detMinv, Lt); dt_t = ft
    do_o = ltc_eval(M, Minv, detMinv, Lo); dt_o = ggx_fcos(V, Lo, r) / norm
    e1 = np.abs(do_t - dt_t) ** 3 / np.maximum(do_t + dt_t, 1.0e-10)
    e2 = np.abs(do_o - dt_o) ** 3 / np.maximum(do_o + dt_o, 1.0e-10)
    return float(np.mean(e1) + np.mean(e2))


def nelder_mead(f, x0, step=0.2, iters=800, tol=1.0e-10):
    n = len(x0)
    # Step relative to each parameter (a sharp lobe's matrix entries are ~alpha, far below any absolute step).
    scale = max(abs(x0[0]), abs(x0[2]), 1.0e-4)
    pts = [np.array(x0, float)] + [np.array(x0, float) + step * np.eye(n)[i] * max(abs(x0[i]), 0.5 * scale) for i in range(n)]
    vals = [f(p) for p in pts]
    for _ in range(iters):
        order = np.argsort(vals); pts = [pts[i] for i in order]; vals = [vals[i] for i in order]
        if abs(vals[-1] - vals[0]) < tol * (abs(vals[0]) + tol): break
        c = np.mean(pts[:-1], axis=0)
        xr = c + (c - pts[-1]); fr = f(xr)
        if fr < vals[0]:
            xe = c + 2.0 * (c - pts[-1]); fe = f(xe)
            pts[-1], vals[-1] = (xe, fe) if fe < fr else (xr, fr)
        elif fr < vals[-2]:
            pts[-1], vals[-1] = xr, fr
        else:
            xc = c + 0.5 * (pts[-1] - c); fc = f(xc)
            if fc < vals[-1]: pts[-1], vals[-1] = xc, fc
            else:
                pts = [pts[0] + 0.5 * (p - pts[0]) for p in pts]; vals = [f(p) for p in pts]
    i = int(np.argmin(vals)); return pts[i], vals[i]


def target(V, r):
    Lt = sample_ggx_vndf(V, r, U1, U2)
    f = ggx_fcos(V, Lt, r)
    # Normalisation by VNDF importance sampling: pdf_vndf = G1(V) D VoH / (NoV 4 VoH) -> f cos / pdf = G2/G1 weight.
    a = max(r * r, MIN_ALPHA); a2 = a * a; NoV = max(V[2], 1.0e-4)
    NoL = np.maximum(Lt[:, 2], 0.0)
    lam_v = (-1.0 + math.sqrt(1.0 + a2 * (1.0 - NoV * NoV) / (NoV * NoV))) * 0.5
    lam_l = (-1.0 + np.sqrt(1.0 + a2 * (1.0 - NoL * NoL) / np.maximum(NoL * NoL, 1e-12))) * 0.5
    w = np.where(NoL > 0.0, (1.0 + lam_v) / (1.0 + lam_v + lam_l), 0.0)
    norm = float(np.mean(w))
    return Lt, f / max(norm, 1.0e-10), norm


def main():
    table = np.zeros((N, N, 4))
    for ri in range(N - 1, -1, -1):               # rough to smooth: the rough end is nearly a cosine
        r = max(ri / (N - 1), 0.01)
        prev = np.array([1.0, 0.0, 1.0, 0.0])
        for ti in range(N):
            x = ti / (N - 1); ct = max(1.0 - x * x, 1.0e-3)   # column = sqrt(1 - cos theta)
            st = math.sqrt(max(1.0 - ct * ct, 0.0))
            V = np.array([st, 0.0, ct])
            Lt, ft, norm = target(V, r)
            if ti == 0 and ri < N - 1: prev = table[ri + 1, 0, :]
            x0 = prev if ti > 0 or ri < N - 1 else np.array([max(r * r, 0.05), 0.0, max(r * r, 0.05), 0.0])
            p, err = nelder_mead(lambda q: fit_error(q, V, r, norm, Lt, ft), x0)
            table[ri, ti, :] = p; prev = p
        print('roughness %.3f  err(last) %.3e' % (r, err), flush=True)
    # Store M^-1 normalised so its (2,2) element is 1: (m00, m02, m11, m20).
    out = []
    for ri in range(N):
        for ti in range(N):
            Mi = np.linalg.inv(make_M(table[ri, ti]))
            Mi = Mi / Mi[2, 2]
            out.append((Mi[0, 0], Mi[0, 2], Mi[1, 1], Mi[2, 0]))
    with open(OUT, 'w', newline='\n') as f:
        f.write('// Generated by scripts/quality/fit_ltc.py: LTC inverse matrices fitted to the engine GGX (F = 1).\n')
        f.write('// %d x %d float4 (m00, m02, m11, m20) of M^-1 with m22 = 1; row = roughness, column = sqrt(1 - cos theta_v).\n' % (N, N))
        f.write('static constexpr u32 k_LtcSize = %d;\n' % N)
        f.write('static constexpr f32 k_LtcTable[k_LtcSize * k_LtcSize * 4] = {\n')
        for i, v in enumerate(out):
            f.write('    %.8ef, %.8ef, %.8ef, %.8ef,\n' % v)
        f.write('};\n')
    print('wrote', OUT)


if __name__ == '__main__':
    main()
