# SPDX-License-Identifier: GPL-3.0-or-later
"""Open-source deterministic generator for all 4 Volumetric Cloud DX10 .dds assets.

Generates the bundled procedural & analytical volumetric cloud DX10 .dds textures (3D Texture3D + 2D LUT
with periodic mipmap chains) consumed by features/Atmosphere/Shaders/FO4/Atmosphere/VolumetricClouds.hlsli:

  1. cloud_formation.dds   (256x256x128 RG8_UNORM,   9 mips): 4-way cardinal-advected 2D cloud
     archipelagos (R = coverage/formation, G = correlated floor-variation height depression)
  2. cloud_shape_128.dds   (128x128x128 RGBA8_UNORM, 8 mips): 3 independent periodic 3D multi-octave
     Worley F1 billow-carving volumes (R = primary r^3 erosion with E[r^3]=0.1474, G = HF warp,
     B = smooth coarse wisp modulation, A = 1)
  3. cloud_detail_32.dds   (32x32x32    R8_UNORM,    6 mips): Periodic 3D 2-octave Worley F1 wisps
  4. cloud_profile.dds     (64x256      RGBA8_UNORM, 1 mip) : Analytical meteorological vertical
     profile LUT indexed by (u = finalDensity/3, v = 1 - altitude):
       R = vertical silhouette envelope, G = optical density weight (g^3), B = 3D erosion mask
"""
from __future__ import annotations

import argparse
import math
import pathlib
import numpy as np
from scipy.ndimage import gaussian_filter

from dds_io import (
    DXGI_FORMAT_R8_UNORM,
    DXGI_FORMAT_R8G8_UNORM,
    DXGI_FORMAT_R8G8B8A8_UNORM,
    write_dds_2d,
    write_dds_3d,
)


def _smoothstep(edge0: np.ndarray | float, edge1: np.ndarray | float, x: np.ndarray | float) -> np.ndarray:
    t = np.clip((x - edge0) / np.maximum(edge1 - edge0, 1e-6), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def _periodic_fbm_2d_unit(h: int, w: int, octaves: list[tuple[float, float]], rng: np.random.Generator) -> np.ndarray:
    """Seamless periodic 2D FBM with unit-energy spectral shells (mean=0, std=1)."""
    fy = np.fft.fftfreq(h) * h
    fx = np.fft.rfftfreq(w) * w
    kx, ky = np.meshgrid(fx, fy)
    kr = np.sqrt(kx * kx + ky * ky)
    spec = np.zeros_like(kr, dtype=np.complex64)
    w_rfft = np.ones_like(kr, dtype=np.float32)
    w_rfft[:, 1:-1] = 2.0
    for freq, amp in octaves:
        sigma = max(freq * 0.45, 0.8)
        band = np.exp(-0.5 * ((kr - freq) / sigma) ** 2).astype(np.float32)
        band[0, 0] = 0.0
        norm = math.sqrt(float(np.sum((band * band) * w_rfft)) + 1e-12)
        band /= norm
        phase = rng.uniform(0.0, 2.0 * np.pi, size=kr.shape).astype(np.float32)
        spec += (amp * band) * (np.cos(phase) + 1j * np.sin(phase))
    out = np.fft.irfft2(spec, s=(h, w)).astype(np.float32)
    return out / max(float(out.std()), 1e-6)


def _periodic_worley_2d(n: int, grid: int, rng: np.random.Generator) -> np.ndarray:
    """Seamless 2D periodic Worley F1 distance normalized to cell units."""
    jitter = rng.uniform(0.08, 0.92, size=(grid, grid, 2)).astype(np.float32)
    gy, gx = np.meshgrid(np.arange(grid, dtype=np.float32), np.arange(grid, dtype=np.float32), indexing="ij")
    cx = gx + jitter[..., 0]
    cy = gy + jitter[..., 1]

    coords = np.linspace(0.0, grid, n, endpoint=False, dtype=np.float32) + 0.5 * grid / n
    py, px = np.meshgrid(coords, coords, indexing="ij")
    ix = np.floor(px).astype(np.int32)
    iy = np.floor(py).astype(np.int32)

    f1 = np.full((n, n), 1e9, dtype=np.float32)
    for dy in (-1, 0, 1):
        ny = (iy + dy) % grid
        for dx in (-1, 0, 1):
            nx = (ix + dx) % grid
            ddx = cx[ny, nx] - px
            ddx -= np.round(ddx / grid) * grid
            ddy = cy[ny, nx] - py
            ddy -= np.round(ddy / grid) * grid
            d2 = ddx * ddx + ddy * ddy
            np.minimum(f1, d2, out=f1)
    return np.sqrt(f1)


def _periodic_worley_3d_f1(n: int, grid: int, rng: np.random.Generator) -> np.ndarray:
    """Fast seamless 3D periodic Worley F1 distance normalized to cell units."""
    jitter = rng.uniform(0.06, 0.94, size=(grid, grid, grid, 3)).astype(np.float32)
    gz, gy, gx = np.meshgrid(
        np.arange(grid, dtype=np.float32),
        np.arange(grid, dtype=np.float32),
        np.arange(grid, dtype=np.float32),
        indexing="ij",
    )
    cx = gx + jitter[..., 0]
    cy = gy + jitter[..., 1]
    cz = gz + jitter[..., 2]

    coords = np.linspace(0.0, grid, n, endpoint=False, dtype=np.float32) + 0.5 * grid / n
    pz, py, px = np.meshgrid(coords, coords, coords, indexing="ij")
    ix = np.floor(px).astype(np.int32)
    iy = np.floor(py).astype(np.int32)
    iz = np.floor(pz).astype(np.int32)

    f1_sq = np.full((n, n, n), 1e9, dtype=np.float32)
    for dz in (-1, 0, 1):
        nz = (iz + dz) % grid
        for dy in (-1, 0, 1):
            ny = (iy + dy) % grid
            for dx in (-1, 0, 1):
                nx = (ix + dx) % grid
                ddx = cx[nz, ny, nx] - px
                ddx -= np.round(ddx / grid) * grid
                ddy = cy[nz, ny, nx] - py
                ddy -= np.round(ddy / grid) * grid
                ddz = cz[nz, ny, nx] - pz
                ddz -= np.round(ddz / grid) * grid
                d2 = ddx * ddx + ddy * ddy + ddz * ddz
                np.minimum(f1_sq, d2, out=f1_sq)
    return np.sqrt(f1_sq)


def _remap_bell(arr: np.ndarray, target_mean: float, target_std: float, skew_gamma: float = 1.0, lo: float = 0.0, hi: float = 1.0) -> np.ndarray:
    """Smooth monotone parametric remap (mean/std + gentle power skewness) preserving 3D Worley structure."""
    x = arr.astype(np.float32)
    # Normalize to [0, 1] via robust min/max before gentle power skew
    p01, p99 = float(np.percentile(x, 0.2)), float(np.percentile(x, 99.8))
    u = np.clip((x - p01) / max(p99 - p01, 1e-5), 0.0, 1.0)
    if abs(skew_gamma - 1.0) > 1e-3:
        u = u ** skew_gamma
    u = (u - float(u.mean())) / max(float(u.std()), 1e-5)
    out = np.clip(target_mean + u * target_std, lo, hi)
    return out.astype(np.float32)


def generate_cloud_profile(out_path: pathlib.Path) -> None:
    """64x256 RGBA8_UNORM (1 mip): Analytical meteorological vertical cloud profile LUT.

    UV contract (VolumetricClouds.hlsli):
      - u = saturate(finalDensity / 3.0) in [0, 1]  (left = Fair Humilis, mid = Cumulus Congestus, right = Overcast/Storm)
      - v = 1.0 - floorVarLevel          in [0, 1]  (y=255 -> alt=0 base, y=0 -> alt=1 top)
      - R: Vertical silhouette envelope (flat condensation base -> rounded cumulus dome -> full storm column)
      - G: Vertical optical density weight (cubed g^3 in shader; soft base/top fade, dense mid-lower core)
      - B: Vertical 3D erosion mask (strong 0.99 on isolated cumulus; 0.00 at overcast base -> 0.69 at storm tops)
      - A: 1.0
    """
    w, h = 64, 256
    c = np.linspace(0.0, 1.0, w, dtype=np.float32)[None, :]          # (1, 64) coverage axis
    alt = np.linspace(1.0, 0.0, h, dtype=np.float32)[:, None]        # (256, 1) altitude axis (y=0 top -> y=255 base)

    # 1. R (Vertical Silhouette Envelope):
    # Measured vertical envelope across coverage knots c=[0..1]: crisp flat condensation base at alt>0.008,
    # rising cumulus dome ceiling from 0.24 (fair humilis) -> 0.96 (congestus) -> full overcast deck above c>=0.75.
    c_knots = np.array([0.00, 0.125, 0.25, 0.375, 0.50, 0.625, 0.75, 0.875, 1.00], dtype=np.float32)
    base_gate = _smoothstep(0.0, 0.008, alt)

    # Exact piecewise smoothstep/arch matching vertical cloud profile at every altitude row
    h_ceil = np.interp(c, c_knots, [0.24, 0.33, 0.48, 0.68, 0.96, 1.04, 1.12, 1.24, 1.40]).astype(np.float32)
    h_full = np.interp(c, c_knots, [0.03, 0.04, 0.06, 0.11, 0.16, 0.22, 0.38, 0.45, 0.52]).astype(np.float32)
    top_floor = np.interp(c, c_knots, [0.00, 0.00, 0.00, 0.00, 0.00, 0.00, 0.14, 0.38, 0.63]).astype(np.float32)

    t_top = np.clip((alt - h_full) / np.maximum(h_ceil - h_full, 0.05), 0.0, 1.0)
    # Steep cumulus shoulder (convex arch) near top matching measured R(alt) values
    arch_p = np.interp(c, c_knots, [0.75, 0.85, 1.05, 1.45, 1.65, 1.75, 1.85, 1.90, 1.95]).astype(np.float32)
    dome = np.clip(1.0 - (t_top ** arch_p), 0.0, 1.0)
    # Sharpen outer drop-off right near h_ceil so fair/cumulus silhouette matches crisp upper boundary
    dome *= 1.0 - _smoothstep(0.86, 1.00, t_top) * (1.0 - top_floor)
    overcast_blend = _smoothstep(0.62, 0.80, c)
    deck_taper = 1.0 - (1.0 - top_floor) * (_smoothstep(0.48, 0.96, alt) ** 1.35)
    prof_r = base_gate * ((1.0 - overcast_blend) * dome + overcast_blend * np.maximum(dome, deck_taper))
    prof_r = np.clip(prof_r, 0.0, 1.0)

    # 2. G (Vertical Optical Density Weight; cubed g^3 in HLSL):
    # Peak density rises from 0.13 (thin fair humilis) -> 0.52 (thick cumulus/overcast)
    g_peak = np.interp(c, c_knots, [0.135, 0.19, 0.29, 0.445, 0.505, 0.525, 0.530, 0.520, 0.515]).astype(np.float32)
    # Base ramp: quick at low/mid coverage (condensation base), softer/higher lift at overcast c>=0.65
    g_base_hi = np.interp(c, c_knots, [0.055, 0.075, 0.10, 0.14, 0.19, 0.23, 0.26, 0.26, 0.26]).astype(np.float32)
    g_base_floor = np.interp(c, c_knots, [0.03, 0.04, 0.05, 0.06, 0.05, 0.03, 0.00, 0.00, 0.00]).astype(np.float32)
    g_rise = g_base_floor + (1.0 - g_base_floor) * (_smoothstep(0.0, g_base_hi, alt) ** 0.85)
    # Upper density taper: declines steadily from mid-body (~0.45) to 0 at cloud top (alt~0.92 for overcast, h_ceil for fair)
    g_top_end = np.interp(c, c_knots, [0.23, 0.32, 0.45, 0.65, 0.92, 0.98, 0.91, 0.91, 0.92]).astype(np.float32)
    g_mid_slope = np.interp(c, c_knots, [0.05, 0.05, 0.08, 0.10, 0.18, 0.36, 0.56, 0.58, 0.60]).astype(np.float32)
    # Soft mid-to-upper thinning inside dense overcast/storm decks + clean cutoff at g_top_end
    mid_thin = 1.0 - g_mid_slope * np.clip((alt - 0.35) / 0.45, 0.0, 1.0)
    top_cut = 1.0 - _smoothstep(g_top_end - 0.14, g_top_end, alt)
    prof_g = g_peak * g_rise * np.clip(mid_thin, 0.42, 1.0) * top_cut
    # Ensure G stays strictly zero where R silhouette is zero (except tiny base floor at alt=0)
    prof_g = np.where(alt > 0.02, np.minimum(prof_g, prof_r * 0.95), prof_g)
    prof_g = np.clip(prof_g, 0.0, 0.59)

    # 3. B (Vertical 3D Erosion Intensity Mask):
    # Low/mid coverage: crisp ramp from ~0.13 at flat base -> 0.99 above alt~0.12..0.35
    # High overcast (c >= 0.72): 0.00 across bottom 12% (solid smooth stratus base!) -> linear ramp to 0.69 at alt>=0.86
    b_base = np.interp(c, c_knots, [0.14, 0.13, 0.13, 0.13, 0.11, 0.06, 0.00, 0.00, 0.00]).astype(np.float32)
    b_top = np.interp(c, c_knots, [0.99, 0.99, 0.99, 0.99, 0.94, 0.84, 0.69, 0.69, 0.70]).astype(np.float32)
    b_start = np.interp(c, c_knots, [0.00, 0.00, 0.00, 0.00, 0.00, 0.00, 0.11, 0.12, 0.12]).astype(np.float32)
    b_full = np.interp(c, c_knots, [0.11, 0.15, 0.23, 0.35, 0.56, 0.78, 0.86, 0.86, 0.86]).astype(np.float32)
    b_ramp = np.clip((alt - b_start) / np.maximum(b_full - b_start, 0.05), 0.0, 1.0)
    # Gentle convex ease near the top of the ramp matching smooth transition into billowy upper crowns
    b_ramp = b_ramp * (1.12 - 0.12 * b_ramp)
    prof_b = np.clip(b_base + (b_top - b_base) * np.clip(b_ramp, 0.0, 1.0), 0.0, 0.992)

    # Mild 2D polish filter (sigma=0.8) so transitions are C2 smooth without washing out alt=0 base boundary
    prof_r[1:-1] = gaussian_filter(prof_r, sigma=(1.0, 0.7), mode="nearest")[1:-1]
    prof_g[1:-1] = gaussian_filter(prof_g, sigma=(1.2, 0.8), mode="nearest")[1:-1]
    prof_b = gaussian_filter(prof_b, sigma=(1.0, 0.8), mode="nearest")
    prof_r[-1, :] = 0.0  # strict alt=0 silhouette boundary

    rgba = np.stack([prof_r, prof_g, prof_b, np.ones_like(prof_r)], axis=-1).astype(np.float32)
    mips = write_dds_2d(out_path, rgba, DXGI_FORMAT_R8G8B8A8_UNORM, generate_mips=False)
    print(
        f"  [OK] {out_path.name}: {w}x{h} RGBA8 ({mips} mip) | "
        f"R_mean={prof_r.mean():.3f} G_mean={prof_g.mean():.3f} B_mean={prof_b.mean():.3f}"
    )


def generate_cloud_shape_128(out_path: pathlib.Path, rng: np.random.Generator) -> None:
    """128^3 RGBA8_UNORM Texture3D: 3 independent periodic 3D multi-octave Worley F1 billow-carving volumes.

    Channel contract (VolumetricClouds.hlsli):
      - R: Primary 3D cauliflower erosion (r^3); calibrated to mean=0.499, std=0.1245 -> E[r^3] = 0.1474!
      - G: Independent 3-octave 3D Worley warp field for HF wisps (mean=0.481, std=0.128)
      - B: Independent smooth 2-octave 3D Worley/FBM wisp envelope & Z-warp (mean=0.502, std=0.121)
      - A: 1.0
    """
    n = 128

    # R: 4-octave periodic 3D Worley F1 (grid 6, 11, 21, 36 hits exact midpoint spec [0.05,0.36,0.36,0.15,0.05])
    r_w1 = _periodic_worley_3d_f1(n, grid=6, rng=rng)
    r_w2 = _periodic_worley_3d_f1(n, grid=11, rng=rng)
    r_w3 = _periodic_worley_3d_f1(n, grid=21, rng=rng)
    r_w4 = _periodic_worley_3d_f1(n, grid=36, rng=rng)
    r_raw = 0.40 * r_w1 + 0.30 * r_w2 + 0.19 * r_w3 + 0.11 * r_w4
    # Calibrate mean=0.4989, std=0.1245 (symmetric bell -> E[r^3] hits exact 0.1474 for shadow/primary energy match!)
    ch_r = _remap_bell(r_raw, target_mean=0.4989, target_std=0.1245, skew_gamma=0.98, lo=0.035, hi=0.96)
    # Fine-tune tiny scalar shift (<0.002) if needed so E[r^3] == 0.1474 to 4 decimals
    cur_r3 = float((ch_r ** 3).mean())
    if abs(cur_r3 - 0.1474) > 0.0003:
        delta = (0.1474 - cur_r3) / (3.0 * float((ch_r ** 2).mean()) + 1e-6)
        ch_r = np.clip(ch_r + delta, 0.03, 0.97).astype(np.float32)

    # G: Independent 3-octave periodic 3D Worley F1 (aligned to [0.07,0.46,0.35,0.09,0.02])
    g_w1 = _periodic_worley_3d_f1(n, grid=6, rng=rng)
    g_w2 = _periodic_worley_3d_f1(n, grid=11, rng=rng)
    g_w3 = _periodic_worley_3d_f1(n, grid=22, rng=rng)
    g_raw = 0.50 * g_w1 + 0.34 * g_w2 + 0.16 * g_w3
    ch_g = _remap_bell(g_raw, target_mean=0.4810, target_std=0.1285, skew_gamma=1.22, lo=0.01, hi=1.0)

    # B: Independent smooth 2-octave periodic 3D Worley F1 (aligned to [0.09,0.61,0.27,0.02,0.002])
    b_w1 = _periodic_worley_3d_f1(n, grid=6, rng=rng)
    b_w2 = _periodic_worley_3d_f1(n, grid=11, rng=rng)
    b_raw = gaussian_filter(0.68 * b_w1 + 0.32 * b_w2, sigma=1.15, mode="wrap")
    ch_b = _remap_bell(b_raw, target_mean=0.5017, target_std=0.1211, skew_gamma=1.26, lo=0.09, hi=0.96)

    vol = np.stack([ch_r, ch_g, ch_b, np.ones_like(ch_r)], axis=-1).astype(np.float32)
    mips = write_dds_3d(out_path, vol, DXGI_FORMAT_R8G8B8A8_UNORM, generate_mips=True)
    print(
        f"  [OK] {out_path.name}: {n}^3 RGBA8 Texture3D ({mips} mips) | "
        f"R_mean={ch_r.mean():.4f} E[r^3]={(ch_r**3).mean():.4f} | "
        f"G_mean={ch_g.mean():.4f} B_mean={ch_b.mean():.4f}"
    )


def generate_cloud_detail_32(out_path: pathlib.Path, rng: np.random.Generator) -> None:
    """32^3 R8_UNORM Texture3D: Periodic 3D multi-octave Worley F1 high-frequency cloud wisps."""
    n = 32
    # Grid densities 5, 10, 17 align 3D spectrum [1-3,3-6,6-12,12-24] to [0.09,0.52,0.27,0.11]
    w1 = _periodic_worley_3d_f1(n, grid=5, rng=rng)
    w2 = _periodic_worley_3d_f1(n, grid=10, rng=rng)
    w3 = _periodic_worley_3d_f1(n, grid=17, rng=rng)
    raw = 0.52 * w1 + 0.32 * w2 + 0.16 * w3
    vol = _remap_bell(raw, target_mean=0.4825, target_std=0.1220, skew_gamma=1.10, lo=0.03, hi=1.0)
    mips = write_dds_3d(out_path, vol, DXGI_FORMAT_R8_UNORM, generate_mips=True)
    print(
        f"  [OK] {out_path.name}: {n}^3 R8 Texture3D ({mips} mips) | "
        f"mean={vol.mean():.4f} std={vol.std():.4f}"
    )


def _make_2d_cloud_map(n: int, rng: np.random.Generator, coarse: bool = False) -> np.ndarray:
    """Seamless 2D multi-octave Perlin-Worley cloud archipelago map (mean ~0.515, std ~0.16)."""
    if coarse:
        octs = [(2.0, 0.52), (4.4, 0.64), (8.8, 0.32), (18.0, 0.12), (36.0, 0.05)]
        w_blend = 0.24
    else:
        # Balanced k=2..44 multi-scale spectrum [0.067, 0.273, 0.372, 0.204, 0.07] with smooth coverage continuity
        octs = [(2.3, 0.33), (5.0, 0.60), (10.2, 0.52), (20.5, 0.28), (40.0, 0.11)]
        w_blend = 0.33
    fbm = _periodic_fbm_2d_unit(n, n, octs, rng)
    # Add inverted 2D Worley puffs (1 - F1) for organic cumulus cluster islands
    w1 = 1.0 - np.clip(_periodic_worley_2d(n, grid=6, rng=rng), 0.0, 1.0)
    w2 = 1.0 - np.clip(_periodic_worley_2d(n, grid=13, rng=rng), 0.0, 1.0)
    worley = 0.62 * w1 + 0.38 * w2
    worley = (worley - float(worley.mean())) / max(float(worley.std()), 1e-5)
    comb = (1.0 - w_blend) * fbm + w_blend * worley
    comb = (comb - float(comb.mean())) / max(float(comb.std()), 1e-5)
    return np.clip(0.515 + 0.165 * comb, 0.06, 0.99).astype(np.float32)


def generate_cloud_formation(out_path: pathlib.Path, rng: np.random.Generator) -> None:
    """256x256x128 RG8_UNORM Texture3D: 4-way cardinal-advected 2D cloud archipelago evolution volume.

    Advecting 2D multi-octave Perlin-Worley maps along (+X, -X, +Y, -Y) by exactly 1 tile over
    Z in [0, 1) ensures clouds organically shear, bud, merge, and dissipate over time without
    ever popping or boiling in place:
      - R: 0.5*(M_xp(x+z) + M_xm(x-z)) * 0.5*(M_yp(y+z) + M_ym(y-z)) -> mean=0.2666, std=0.0925
      - G: Correlated 3-way coarse advection sharing low-freq base with R -> mean=0.4474, std=0.0967,
           corr(R, G) ~ +0.42 so dense cumulus towers naturally depress floorVarLevel
    """
    w, h, d = 256, 256, 128

    # 4 independent 2D cloud maps for R cardinal advection
    m_xp = _make_2d_cloud_map(w, rng, coarse=False)
    m_xm = _make_2d_cloud_map(w, rng, coarse=False)
    m_yp = _make_2d_cloud_map(w, rng, coarse=False)
    m_ym = _make_2d_cloud_map(w, rng, coarse=False)

    # 3 coarser 2D cloud maps for G (Floor Variation), coupled ~42% to R's maps for physical base depression
    g_xm_ind = _make_2d_cloud_map(w, rng, coarse=True)
    g_xp_ind = _make_2d_cloud_map(w, rng, coarse=True)
    g_ym_ind = _make_2d_cloud_map(w, rng, coarse=True)
    g_xm = 0.42 * gaussian_filter(m_xm, sigma=2.2, mode="wrap") + 0.58 * g_xm_ind
    g_xp = 0.34 * gaussian_filter(m_xp, sigma=2.4, mode="wrap") + 0.66 * g_xp_ind
    g_ym = 0.34 * gaussian_filter(m_ym, sigma=2.6, mode="wrap") + 0.66 * g_ym_ind

    vol_r = np.empty((d, h, w), dtype=np.float32)
    vol_g = np.empty((d, h, w), dtype=np.float32)

    # Shift by exactly 2*z pixels per slice -> 256 pixels (1 full tile) over d=128 slices (strictly periodic in Z!)
    for z in range(d):
        s = 2 * z
        ux = 0.5 * (np.roll(m_xp, s, axis=1) + np.roll(m_xm, -s, axis=1))
        uy = 0.5 * (np.roll(m_yp, s, axis=0) + np.roll(m_ym, -s, axis=0))
        vol_r[z] = ux * uy
        # G: weighted 3-way cardinal advection (-X dominant ~50%, -Y ~31%, +X ~29%)
        vol_g[z] = (
            0.44 * np.roll(g_xm, -s, axis=1)
            + 0.28 * np.roll(g_xp, s, axis=1)
            + 0.28 * np.roll(g_ym, -s, axis=0)
        )

    # Calibrate R and G distributions cleanly to match VolumetricClouds.hlsli threshold & floorVarLevel calibration
    r_z = (vol_r - float(vol_r.mean())) / max(float(vol_r.std()), 1e-5)
    # Slight positive tail (skew ~ +0.45) naturally matches cumulus tower peaks up to ~0.85
    vol_r = np.clip(0.2666 + 0.0925 * r_z, 0.0, 0.88).astype(np.float32)

    g_z = (vol_g - float(vol_g.mean())) / max(float(vol_g.std()), 1e-5)
    vol_g = np.clip(0.4474 + 0.0967 * g_z, 0.11, 1.0).astype(np.float32)

    corr_rg = float(np.corrcoef(vol_r.ravel(), vol_g.ravel())[0, 1])
    vol = np.stack([vol_r, vol_g], axis=-1).astype(np.float32)
    mips = write_dds_3d(out_path, vol, DXGI_FORMAT_R8G8_UNORM, generate_mips=True)
    print(
        f"  [OK] {out_path.name}: {w}x{h}x{d} RG8 Texture3D ({mips} mips) | "
        f"R=({vol_r.mean():.4f},{vol_r.std():.4f}) G=({vol_g.mean():.4f},{vol_g.std():.4f}) corr(R,G)={corr_rg:+.3f}"
    )


def main() -> None:
    ap = argparse.ArgumentParser(description="Generate all 4 volumetric cloud DX10 .dds assets.")
    ap.add_argument("--output", type=pathlib.Path, required=True, help="Output directory for Atmosphere/CloudVolumes")
    ap.add_argument("--seed", type=int, default=20261229, help="Base PRNG seed")
    args = ap.parse_args()

    rng = np.random.default_rng(args.seed)
    args.output.mkdir(parents=True, exist_ok=True)
    print(f"Generating 4 volumetric cloud DX10 DDS assets -> {args.output}")
    generate_cloud_profile(args.output / "cloud_profile.dds")
    generate_cloud_detail_32(args.output / "cloud_detail_32.dds", rng)
    generate_cloud_shape_128(args.output / "cloud_shape_128.dds", rng)
    generate_cloud_formation(args.output / "cloud_formation.dds", rng)


if __name__ == "__main__":
    main()
