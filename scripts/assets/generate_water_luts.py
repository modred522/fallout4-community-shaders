# SPDX-License-Identifier: GPL-3.0-or-later
"""Deterministic procedural generator for Commonwealth Shaders water math LUTs & droplet sprite.

Generates three DX10 .dds assets strictly from textbook mathematics and independent random seeds:
  1. WaterCnoidalLut.dds  (512x64x2 R16_UNORM, 1 mip):
       Exact Korteweg-de Vries (1895) Jacobi elliptic Cnoidal shoreline wave profile (slice 0: cn^2)
       and phase-quadrature horizontal orbital curling displacement (slice 1: normalized -d(cn^2)/du)
       parameterized by elliptic modulus m = 1 - v across v in [0, 1] (v=0 sharp breaker, v=1 sine swell).
  2. WaterVoronoiLut.dds  (1024x1024 RGBA8_UNORM, 1 mip):
       Seamless periodic 32x32 jittered Voronoi cell-bombing table with organic FBM edge warp:
       RG = per-cell UV offset, B = per-cell scale seed, A = smooth interior/edge blend mask.
  3. WaterSplashDrop.dds  (64x256 RGBA8_UNORM, 9 mips):
       Analytical velocity-aligned liquid teardrop DirectX tangent normal (RGB) + thickness opacity (A).
"""
from __future__ import annotations

import argparse
import pathlib
import numpy as np
from scipy.ndimage import gaussian_filter
from scipy.special import ellipj, ellipk

from dds_io import (
    DXGI_FORMAT_R8G8B8A8_UNORM,
    DXGI_FORMAT_R16_UNORM,
    write_dds_2d,
)


def _periodic_fbm_2d(h: int, w: int, octaves: list[tuple[int, float]], rng: np.random.Generator) -> np.ndarray:
    """Seamless periodic 2D FBM via FFT band-weighted random phase synthesis."""
    fy = np.fft.fftfreq(h) * h
    fx = np.fft.rfftfreq(w) * w
    kx, ky = np.meshgrid(fx, fy)
    kr = np.sqrt(kx * kx + ky * ky)
    spec = np.zeros_like(kr, dtype=np.complex64)
    for freq, amp in octaves:
        # Smooth isotropic Gaussian shell around spatial frequency `freq`
        sigma = max(freq * 0.45, 1.0)
        band = np.exp(-0.5 * ((kr - freq) / sigma) ** 2)
        band[0, 0] = 0.0
        phase = rng.uniform(0.0, 2.0 * np.pi, size=kr.shape)
        spec += (amp * band) * np.exp(1j * phase)
    field = np.fft.irfft2(spec, s=(h, w)).astype(np.float32)
    std = float(field.std())
    return field / max(std, 1e-6)


def generate_cnoidal_lut(out_path: pathlib.Path) -> None:
    """512x64x2 R16_UNORM Texture2DArray: Korteweg-de Vries Cnoidal vertical + horizontal wave profiles."""
    w, h = 512, 64
    u = np.linspace(0.0, 1.0, w, endpoint=False, dtype=np.float64)
    out = np.zeros((2, h, w, 1), dtype=np.float32)

    for row in range(h):
        # Monotonic offshore parameter v in [0, 1]; elliptic modulus m = 1 - v (capped at 0.99915 at v=0).
        v = row / float(h - 1)
        m = min(1.0 - v, 0.99915)
        if m <= 1e-7:
            prof = 0.5 + 0.5 * np.cos(2.0 * np.pi * u)
            horiz = 0.5 - 0.5 * np.sin(2.0 * np.pi * u)
        else:
            K = float(ellipk(m))
            sn, cn, dn, _ = ellipj(2.0 * K * u, m)
            prof = cn * cn  # Exact [0, 1] with crest=1 at u=0, trough=0 at u=0.5
            # Exact orbital horizontal derivative: d(cn^2)/du = -4 K sn cn dn
            dprof = 2.0 * sn * cn * dn
            peak = float(np.max(np.abs(dprof)))
            horiz = 0.5 - 0.5 * (dprof / max(peak, 1e-12))

        out[0, row, :, 0] = np.clip(prof, 0.0, 1.0).astype(np.float32)
        out[1, row, :, 0] = np.clip(horiz, 0.0, 1.0).astype(np.float32)

    write_dds_2d(out_path, out, DXGI_FORMAT_R16_UNORM, generate_mips=False)
    print(f"  [OK] {out_path.name}: 512x64x2 R16_UNORM | s0_mean={out[0].mean():.4f} s1_mean={out[1].mean():.4f}")


def generate_voronoi_lut(out_path: pathlib.Path, seed: int = 20260101) -> None:
    """1024x1024 RGBA8_UNORM (1 mip): Seamless periodic perturbed 32x32 Voronoi cell-bombing LUT."""
    rng = np.random.default_rng(seed)
    n = 1024
    grid = 32  # 32x32 = 1024 periodic Voronoi cells

    # Jittered periodic cell centers in [0, grid)^2
    jitter = rng.uniform(0.12, 0.88, size=(grid, grid, 2)).astype(np.float32)
    gy, gx = np.meshgrid(np.arange(grid, dtype=np.float32), np.arange(grid, dtype=np.float32), indexing="ij")
    centers_x = gx + jitter[..., 0]
    centers_y = gy + jitter[..., 1]

    # Per-cell uniform random (R=offsetU, G=offsetV, B=scaleSeed)
    cell_rgb = rng.uniform(0.02, 0.99, size=(grid, grid, 3)).astype(np.float32)

    # Pixel coordinates warped by seamless smooth FBM so cell edges have organic curvature (zero polygonal lines)
    py, px = np.meshgrid(
        np.linspace(0.0, grid, n, endpoint=False, dtype=np.float32),
        np.linspace(0.0, grid, n, endpoint=False, dtype=np.float32),
        indexing="ij",
    )
    warp_x = _periodic_fbm_2d(n, n, [(12, 0.65), (24, 0.35)], rng) * 0.068
    warp_y = _periodic_fbm_2d(n, n, [(12, 0.65), (24, 0.35)], rng) * 0.068
    wx = np.mod(px + warp_x, float(grid))
    wy = np.mod(py + warp_y, float(grid))

    ix = np.floor(wx).astype(np.int32)
    iy = np.floor(wy).astype(np.int32)

    best_d1 = np.full((n, n), 1e9, dtype=np.float32)
    best_d2 = np.full((n, n), 1e9, dtype=np.float32)
    best_cx = np.zeros((n, n), dtype=np.int32)
    best_cy = np.zeros((n, n), dtype=np.int32)

    # 3x3 periodic neighbor search
    for dy in (-1, 0, 1):
        ny = (iy + dy) % grid
        for dx in (-1, 0, 1):
            nx = (ix + dx) % grid
            cx = centers_x[ny, nx]
            cy = centers_y[ny, nx]
            # Shortest toroidal delta
            ddx = cx - wx
            ddx -= np.round(ddx / grid) * grid
            ddy = cy - wy
            ddy -= np.round(ddy / grid) * grid
            d = np.sqrt(ddx * ddx + ddy * ddy)

            closer1 = d < best_d1
            closer2 = (~closer1) & (d < best_d2)
            best_d2 = np.where(closer1, best_d1, np.where(closer2, d, best_d2))
            best_d1 = np.where(closer1, d, best_d1)
            best_cx = np.where(closer1, nx, best_cx)
            best_cy = np.where(closer1, ny, best_cy)

    rgb = cell_rgb[best_cy, best_cx]
    # Border distance F2 - F1 -> smoothstepped blend mask A (0 at boundary, 1 inside ~63% cell core)
    edge_dist = np.maximum(best_d2 - best_d1, 0.0)
    border_w = 0.175
    t = np.clip(edge_dist / border_w, 0.0, 1.0)
    alpha = t * t * (3.0 - 2.0 * t)
    # Crisp full-1 interior above 0.99 so pure cell cores avoid unnecessary double-sampling blend
    alpha = np.where(edge_dist >= border_w, 1.0, alpha)

    rgba = np.concatenate([rgb, alpha[..., None]], axis=-1).astype(np.float32)
    write_dds_2d(out_path, rgba, DXGI_FORMAT_R8G8B8A8_UNORM, generate_mips=False)
    print(
        f"  [OK] {out_path.name}: 1024x1024 RGBA8 (1 mip) | A_mean={alpha.mean():.3f} "
        f"A==1={(alpha >= 0.999).mean()*100:.1f}%"
    )


def generate_splash_drop(out_path: pathlib.Path) -> None:
    """64x256 RGBA8_UNORM (9 mips): Analytical velocity-aligned liquid teardrop normal (RGB) + opacity (A)."""
    w, h = 64, 256
    u = np.linspace(0.0, 1.0, w, endpoint=False, dtype=np.float32) + 0.5 / w
    v = np.linspace(0.0, 1.0, h, endpoint=False, dtype=np.float32) + 0.5 / h
    uu, vv = np.meshgrid(u, v)

    # Smooth C1 rounded-nose liquid capsule/teardrop (zero radius step between cap and body):
    cx = 0.5
    head_v = 0.145
    # Cap radius matches body width smoothly at vv == head_v
    t_body = np.clip((vv - head_v) / (1.0 - head_v), 0.0, 1.0)
    base_rx = 0.36 * (1.0 - 0.10 * (t_body ** 1.3))
    dx = (uu - cx) / np.maximum(base_rx, 1e-4)
    dy_cap = np.minimum((vv - head_v) / (head_v - 0.015), 0.0)

    r2 = dx * dx + dy_cap * dy_cap
    inside = r2 < 1.0
    dome_z = np.sqrt(np.maximum(1.0 - r2, 0.0))

    # Longitudinal tail fade: full dome thickness near leading head, smooth cosine taper down tail
    tail_t = np.clip((vv - head_v) / (0.98 - head_v), 0.0, 1.0)
    tail_fade = np.maximum(np.cos(tail_t * (np.pi * 0.5)), 0.0) ** 1.25
    nose_fade = np.clip((vv - 0.012) / 0.025, 0.0, 1.0)

    # Analytical height field -> crisp DirectX tangent normal (+X right, +Y down, +Z out)
    nx = np.where(inside, dx * 0.72 * tail_fade, 0.0)
    ny = np.where(inside, dy_cap * 0.72 * nose_fade, 0.0)
    nx = gaussian_filter(nx, sigma=(0.8, 0.8), mode="nearest")
    ny = gaussian_filter(ny, sigma=(0.8, 0.8), mode="nearest")
    nz = np.sqrt(np.maximum(1.0 - np.clip(nx * nx + ny * ny, 0.0, 0.96), 0.04))
    inv_l = 1.0 / np.sqrt(nx * nx + ny * ny + nz * nz)
    nx *= inv_l
    ny *= inv_l
    nz *= inv_l

    # Opacity A: crisp dome silhouette peaking ~0.66 at nose, tapering smoothly down tail
    edge_soft = np.clip(dome_z, 0.0, 1.0) ** 0.55
    alpha = np.clip(0.67 * edge_soft * tail_fade * nose_fade, 0.0, 1.0)
    alpha = gaussian_filter(alpha, sigma=(0.45, 0.45), mode="nearest")

    rgba = np.stack([nx * 0.5 + 0.5, ny * 0.5 + 0.5, nz * 0.5 + 0.5, alpha], axis=-1).astype(np.float32)
    mips = write_dds_2d(out_path, rgba, DXGI_FORMAT_R8G8B8A8_UNORM, generate_mips=True, normalize_rgb=True)
    print(
        f"  [OK] {out_path.name}: {w}x{h} RGBA8 ({mips} mips) | "
        f"R=[{rgba[...,0].min():.3f},{rgba[...,0].max():.3f}] A_mean={alpha.mean():.3f} A_max={alpha.max():.3f}"
    )


def main() -> None:
    ap = argparse.ArgumentParser(description="Generate procedural water math LUTs & droplet sprite.")
    ap.add_argument("--output", type=pathlib.Path, required=True, help="Output directory for WaterEffects/Assets")
    ap.add_argument("--seed", type=int, default=20260101, help="Base PRNG seed")
    args = ap.parse_args()

    args.output.mkdir(parents=True, exist_ok=True)
    print(f"Generating 3 water LUT/droplet DDS assets -> {args.output}")
    generate_cnoidal_lut(args.output / "WaterCnoidalLut.dds")
    generate_voronoi_lut(args.output / "WaterVoronoiLut.dds", seed=args.seed)
    generate_splash_drop(args.output / "WaterSplashDrop.dds")


if __name__ == "__main__":
    main()
