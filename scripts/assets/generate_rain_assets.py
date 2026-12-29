# SPDX-License-Identifier: GPL-3.0-or-later
"""Open-source deterministic generator for all 11 WetnessEffects (Rain & Puddles) DX10 .dds assets.

Generates the bundled procedural / physics-simulated precipitation & puddle DX10 .dds textures
(both 2D and 3D Texture3D), calibrated to the channel contracts and energy spectra consumed by
distributions consumed by RainStreaks.hlsl, RainSplashes.hlsl, RainCurtains.hlsl, and SurfaceWetness.hlsl:

  1. rain_focus.dds          (256x512  R8_UNORM,   full mips) : 10-column crisp falling raindrop streaks
  2. rain_outfocus.dds       (512x512  R8_UNORM,   full mips) : 10-column defocused bokeh raindrop streaks
  3. splash_dot.dds          (256x256  R8_UNORM,   full mips) : Soft radial square/circular micro-droplet mask
  4. splash_scale.dds        (256x256  R8_UNORM,   full mips) : Seamless periodic low-freq splash patch scale
  5. splash_droplets.dds     (512x256  RGBA8_UNORM,full mips) : 4x2 SubUV 3-archetype ballistic splash animation
  6. curtain_mask.dds        (512x512  R8_UNORM,   full mips) : Soft organic cloud vignette (0 at all borders)
  7. curtain_noise_128.dds   (128^3    RGBA8_UNORM,full mips) : 3D Texture3D shafts(R) / cellular streaks(G) / mist(B)
  8. glimmer_32.dds          (32^3     R8_UNORM,   full mips) : 3D Texture3D sparse crystalline sparkle & gust volume
  9. puddle_mask.dds         (1024^2   R8_UNORM,   full mips) : Seamless multi-octave micro-topography puddle noise
 10. puddle_rain_ripple.dds  (512x512  RGBA8_UNORM, 1 mip!)   : Periodic Poisson disks: RG=radial N, B=cone, A=phase ID
 11. puddle_wind.dds         (512x512  RGBA8_UNORM,full mips) : RG=capillary wind normal, B=gust distortion mask
"""
from __future__ import annotations

import argparse
import math
import pathlib
import numpy as np
from scipy.ndimage import gaussian_filter, map_coordinates

from dds_io import (
    DXGI_FORMAT_R8_UNORM,
    DXGI_FORMAT_R8G8B8A8_UNORM,
    write_dds_2d,
    write_dds_3d,
)


def _periodic_fbm_2d(h: int, w: int, octaves: list[tuple[float, float]], rng: np.random.Generator) -> np.ndarray:
    """Seamless periodic 2D FBM using isotropic FFT spectral shells (mean=0, std=1)."""
    fy = np.fft.fftfreq(h) * h
    fx = np.fft.rfftfreq(w) * w
    kx, ky = np.meshgrid(fx, fy)
    kr = np.sqrt(kx * kx + ky * ky)
    spec = np.zeros_like(kr, dtype=np.complex64)
    for freq, amp in octaves:
        sigma = max(freq * 0.48, 0.85)
        band = np.exp(-0.5 * ((kr - freq) / sigma) ** 2)
        band[0, 0] = 0.0
        phase = rng.uniform(0.0, 2.0 * np.pi, size=kr.shape)
        spec += (amp * band) * np.exp(1j * phase)
    out = np.fft.irfft2(spec, s=(h, w)).astype(np.float32)
    return out / max(float(out.std()), 1e-6)


def _periodic_fbm_3d(n: int, octaves: list[tuple[float, float]], rng: np.random.Generator) -> np.ndarray:
    """Seamless periodic 3D FBM using FFT spectral shells (mean=0, std=1)."""
    f = np.fft.fftfreq(n) * n
    fr = np.fft.rfftfreq(n) * n
    kz, ky, kx = np.meshgrid(f, f, fr, indexing="ij")
    kr = np.sqrt(kx * kx + ky * ky + kz * kz)
    spec = np.zeros_like(kr, dtype=np.complex64)
    for freq, amp in octaves:
        sigma = max(freq * 0.45, 0.8)
        band = np.exp(-0.5 * ((kr - freq) / sigma) ** 2)
        band[0, 0, 0] = 0.0
        phase = rng.uniform(0.0, 2.0 * np.pi, size=kr.shape).astype(np.float32)
        spec += (amp * band) * (np.cos(phase) + 1j * np.sin(phase))
    out = np.fft.irfftn(spec, s=(n, n, n)).astype(np.float32)
    return out / max(float(out.std()), 1e-6)


def _periodic_worley_3d(n: int, grid: int, rng: np.random.Generator) -> tuple[np.ndarray, np.ndarray]:
    """Seamless 3D periodic Worley F1 and F2 distances normalized to cell units."""
    jitter = rng.uniform(0.08, 0.92, size=(grid, grid, grid, 3)).astype(np.float32)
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

    f1 = np.full((n, n, n), 1e9, dtype=np.float32)
    f2 = np.full((n, n, n), 1e9, dtype=np.float32)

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
                d = np.sqrt(ddx * ddx + ddy * ddy + ddz * ddz)
                c1 = d < f1
                c2 = (~c1) & (d < f2)
                f2 = np.where(c1, f1, np.where(c2, d, f2))
                f1 = np.where(c1, d, f1)
    return f1, f2


def generate_rain_focus(out_path: pathlib.Path, rng: np.random.Generator) -> None:
    """256x512 R8_UNORM: 10 distinct vertical crisp raindrop streaks (V=0 leading drop head -> V=1 thin tail)."""
    w, h = 256, 512
    img = np.zeros((h, w), dtype=np.float32)
    v = np.linspace(0.0, 1.0, h, dtype=np.float32)
    col_w = w / 10.0

    for col in range(10):
        x0 = col * col_w
        cx_base = x0 + 0.5 * col_w
        # Gentle subtle drift along streak (straight falling trajectory with slight aerodynamic sway)
        p1, p2, p3 = rng.uniform(0.0, 2.0 * np.pi, size=3)
        f1 = rng.uniform(0.45, 0.95)
        f2 = rng.uniform(1.4, 2.6)
        wobble = (
            rng.uniform(0.45, 1.15) * np.sin(2.0 * np.pi * f1 * v + p1)
            + rng.uniform(0.12, 0.32) * np.sin(2.0 * np.pi * f2 * v + p2)
        )
        # Razor-crisp slender drop width (~1.3..1.9 px half-width, target mean ~0.104)
        head_start = rng.uniform(0.012, 0.055)
        tail_end = rng.uniform(0.90, 0.985)
        env_v = np.clip((v - head_start) / 0.035, 0.0, 1.0) * np.clip((tail_end - v) / 0.14, 0.0, 1.0)
        taper = 1.05 - 0.42 * (v ** 0.9)
        bead = 1.0 + 0.18 * np.sin(2.0 * np.pi * rng.uniform(3.0, 7.0) * v + p3)
        half_w = rng.uniform(1.30, 1.85) * taper * bead

        # Organic longitudinal specular oscillation + occasional micro-pinch along thread
        luma_mod = 0.62 + 0.38 * np.clip(0.55 + 0.60 * np.sin(2.0 * np.pi * rng.uniform(2.5, 6.0) * v + p2), 0.0, 1.0)

        xs = np.arange(max(0, int(math.floor(x0))), min(w, int(math.ceil(x0 + col_w))), dtype=np.float32)
        dx = np.abs(xs[None, :] - (cx_base + wobble[:, None]))
        profile = np.exp(-0.5 * (dx / np.maximum(half_w[:, None], 0.45)) ** 2.8)
        col_margin = np.clip((np.minimum(xs - x0, (x0 + col_w) - xs) - 2.0) / 3.0, 0.0, 1.0)[None, :]
        streak = np.clip(profile * env_v[:, None] * luma_mod[:, None] * 1.12, 0.0, 1.0) * col_margin
        img[:, xs.astype(np.int32)] = np.maximum(img[:, xs.astype(np.int32)], streak)

    mips = write_dds_2d(out_path, img, DXGI_FORMAT_R8_UNORM, generate_mips=True)
    print(f"  [OK] {out_path.name}: {w}x{h} R8 ({mips} mips) | mean={img.mean():.3f} std={img.std():.3f} max={img.max():.3f}")


def generate_rain_outfocus(out_path: pathlib.Path, rng: np.random.Generator) -> None:
    """512x512 R8_UNORM: 10-column defocused bokeh raindrop streaks with authentic lens-blur discs."""
    w, h = 512, 512
    img = np.zeros((h, w), dtype=np.float32)
    v = np.linspace(0.0, 1.0, h, dtype=np.float32)
    col_w = w / 10.0

    for col in range(10):
        x0 = col * col_w
        cx_base = x0 + 0.5 * col_w
        p1 = rng.uniform(0.0, 2.0 * np.pi)
        wobble = rng.uniform(0.5, 1.4) * np.sin(2.0 * np.pi * rng.uniform(0.6, 1.3) * v + p1)

        v0 = rng.uniform(0.02, 0.06)
        v1 = rng.uniform(0.93, 0.98)
        env_v = np.clip((v - v0) / 0.08, 0.0, 1.0) * np.clip((v1 - v) / 0.11, 0.0, 1.0)
        env_v = env_v * env_v * (3.0 - 2.0 * env_v)

        # Authentic defocused lens bokeh: soft base ribbon + distinct bright bokeh circles/ovals along column
        xs = np.arange(max(0, int(math.floor(x0))), min(w, int(math.ceil(x0 + col_w))), dtype=np.float32)
        col_margin = np.clip((np.minimum(xs - x0, (x0 + col_w) - xs) - 2.0) / 4.0, 0.0, 1.0)[None, :]
        # Soft broken baseline bokeh ribbon (varies from 0.08 to 0.42 across column)
        ribbon_mod = rng.uniform(0.10, 0.34) * (0.55 + 0.45 * np.sin(2.0 * np.pi * rng.uniform(1.2, 2.8) * v + rng.uniform(0, 6.28)))
        half_w = rng.uniform(11.0, 14.5)
        dx = np.abs(xs[None, :] - (cx_base + wobble[:, None])) / half_w
        ribbon = np.exp(-0.5 * (dx ** 3.2) * 1.35) * ribbon_mod[:, None] * env_v[:, None]

        # Add 2-5 bright out-of-focus circular/elliptical bokeh highlights (drop oscillation glints)
        bokeh = np.zeros_like(ribbon)
        for _ in range(rng.integers(2, 6)):
            vc = rng.uniform(0.12, 0.88)
            xc = cx_base + rng.uniform(-3.0, 3.0)
            rx = rng.uniform(11.0, 16.0)
            ry = rng.uniform(0.032, 0.095)
            amp = rng.uniform(0.28, 0.62)
            r2 = ((xs[None, :] - xc) / rx) ** 2 + ((v[:, None] - vc) / ry) ** 2
            disc = np.exp(-0.5 * (r2 ** 1.6) * 1.4) * amp
            bokeh = np.maximum(bokeh, disc)

        streak = np.clip((ribbon + bokeh * env_v[:, None]), 0.0, 0.84) * col_margin
        img[:, xs.astype(np.int32)] = np.maximum(img[:, xs.astype(np.int32)], streak)

    img = gaussian_filter(img, sigma=(3.0, 2.2), mode="nearest")
    mips = write_dds_2d(out_path, img, DXGI_FORMAT_R8_UNORM, generate_mips=True)
    print(f"  [OK] {out_path.name}: {w}x{h} R8 ({mips} mips) | mean={img.mean():.3f} std={img.std():.3f} max={img.max():.3f}")


def generate_splash_dot(out_path: pathlib.Path) -> None:
    """256x256 R8_UNORM: Smooth Lp super-ellipse pillow bead mask (zero diagonal crease, mean ~0.258)."""
    n = 256
    c = np.linspace(-1.0, 1.0, n, dtype=np.float32)
    xx, yy = np.meshgrid(c, c)
    # True C-infinity Lp super-ellipse (p=2.6): smooth rounded square with broad bright center
    p = 2.6
    r = (np.abs(xx) ** p + np.abs(yy) ** p) ** (1.0 / p)
    t = np.clip((0.96 - r) / 0.72, 0.0, 1.0)
    img = (t * t * (3.0 - 2.0 * t)) ** 1.35
    mips = write_dds_2d(out_path, img, DXGI_FORMAT_R8_UNORM, generate_mips=True)
    print(f"  [OK] {out_path.name}: {n}x{n} R8 ({mips} mips) | mean={img.mean():.3f} std={img.std():.3f}")


def generate_splash_scale(out_path: pathlib.Path, rng: np.random.Generator) -> None:
    """256x256 R8_UNORM: Seamless low-frequency organic splash patch scale field."""
    n = 256
    f = _periodic_fbm_2d(n, n, [(2.0, 0.70), (4.0, 0.30)], rng)
    # Remap to [0.25..1.0] with smooth bright plateaus (mean ~0.85, std ~0.15)
    img = np.clip(0.86 + 0.18 * f, 0.25, 1.0)
    mips = write_dds_2d(out_path, img, DXGI_FORMAT_R8_UNORM, generate_mips=True)
    print(f"  [OK] {out_path.name}: {n}x{n} R8 ({mips} mips) | mean={img.mean():.3f} std={img.std():.3f}")


def generate_splash_droplets(out_path: pathlib.Path, rng: np.random.Generator) -> None:
    """512x256 RGBA8_UNORM: 4x2 SubUV 3-channel ballistic rain impact splash animation.

    Frames 0..6 active (frame 7 near-empty/residual), packed into RGB (A=1):
      - R: Sharp upward vertical impact jets breaking into rising droplets
      - G: Energetic fan-shaped liquid burst & dispersing spray droplets
      - B: Concave circular water crown expanding outward & shattering into rim beads
    """
    w, h = 512, 256
    cw, ch = 128, 128
    out = np.zeros((h, w, 4), dtype=np.float32)
    out[..., 3] = 1.0

    yy, xx = np.meshgrid(np.arange(ch, dtype=np.float32), np.arange(cw, dtype=np.float32), indexing="ij")

    def splat_streak(canvas, x0, y0, vx, vy, radius, intensity, stretch=0.05):
        # Analytical capsule distance from (x0,y0) back along velocity tail
        tx = x0 - vx * stretch
        ty = y0 - vy * stretch
        abx, aby = x0 - tx, y0 - ty
        ab2 = abx * abx + aby * aby + 1e-6
        t_proj = np.clip(((xx - tx) * abx + (yy - ty) * aby) / ab2, 0.0, 1.0)
        px = tx + t_proj * abx
        py = ty + t_proj * aby
        d2 = (xx - px) ** 2 + (yy - py) ** 2
        blob = intensity * np.exp(-0.5 * d2 / max(radius * radius, 0.25))
        np.maximum(canvas, blob, out=canvas)

    # Pre-sample 3 clearly distinct ballistic splash archetypes (independent trajectories, timing & scales)
    # R: 18 slender high-velocity vertical impact jets & beads (distinctly offset horizontally from G/B)
    r_n = 18
    r_x0 = rng.normal(cw * 0.5, 16.0, size=r_n)
    r_vx = (r_x0 - cw * 0.5) * rng.uniform(1.0, 2.2, size=r_n) + rng.normal(0.0, 10.0, size=r_n)
    r_vy = -rng.uniform(220.0, 420.0, size=r_n)
    r_rad = rng.uniform(1.6, 3.2, size=r_n)
    r_life = rng.uniform(0.55, 1.02, size=r_n)

    # G: 16 bold luminous liquid globules & upward spray droplets (bursting early frames 0..3)
    g_n = 16
    g_ang = rng.uniform(-0.62, 0.62, size=g_n)
    g_spd = rng.uniform(210.0, 400.0, size=g_n)
    g_x0 = cw * 0.5 + np.sin(g_ang) * rng.uniform(8.0, 26.0, size=g_n)
    g_vx = np.sin(g_ang) * g_spd * 0.36
    g_vy = -np.cos(g_ang) * g_spd
    g_rad = rng.uniform(3.2, 6.2, size=g_n)
    g_life = rng.uniform(0.45, 0.82, size=g_n)

    # B: 26 slender concave water crown arches & persistent late-frame falling droplets (frames 0..6)
    b_n = 26
    b_phi = np.linspace(0.0, 2.0 * np.pi, b_n, endpoint=False) + rng.uniform(-0.14, 0.14, size=b_n)
    b_cos = np.cos(b_phi)
    b_x0 = cw * 0.5 + b_cos * rng.uniform(14.0, 32.0, size=b_n)
    b_vx = b_cos * rng.uniform(28.0, 62.0, size=b_n)
    b_vy = -rng.uniform(150.0, 310.0, size=b_n)
    b_rad = rng.uniform(1.5, 3.4, size=b_n)
    b_life = rng.uniform(0.75, 1.25, size=b_n)

    gravity = 490.0
    base_y = ch * 0.94

    for frame in range(8):
        col = frame % 4
        row = frame // 4
        # Start frame 0 mid-eruption (t=0.20) matching real high-speed raindrop impact photography!
        t = 0.20 + frame * 0.125
        tile = np.zeros((ch, cw, 3), dtype=np.float32)

        if frame < 7:
            # R channel: slender vertical impact jets & separated rising beads
            for i in range(r_n):
                tr = t * (0.85 + 0.30 * (i % 3) / 2.0)
                if tr > r_life[i]:
                    continue
                age = tr / r_life[i]
                drag = 1.0 - np.exp(-tr * 1.2)
                x = r_x0[i] + r_vx[i] * drag * 0.72
                y = base_y + r_vy[i] * tr + 0.5 * gravity * tr * tr
                vx_c = r_vx[i] * np.exp(-tr * 1.2)
                vy_c = r_vy[i] + gravity * tr
                fade = (1.0 - age ** 1.8) * 0.92
                stretch = 0.090 * (1.0 - 0.60 * age)
                splat_streak(tile[..., 0], x, y, vx_c, vy_c, r_rad[i] * (1.0 - 0.30 * age), fade, stretch)

            # G channel: bold droplet burst peaking in frames 0..3
            for i in range(g_n):
                tg = t * (0.90 + 0.25 * (i % 4) / 3.0)
                if tg > g_life[i]:
                    continue
                age = tg / g_life[i]
                drag = 1.0 - np.exp(-tg * 1.35)
                x = g_x0[i] + g_vx[i] * drag * 0.78
                y = base_y + g_vy[i] * tg + 0.5 * gravity * tg * tg
                vx_c = g_vx[i] * np.exp(-tg * 1.35)
                vy_c = g_vy[i] + gravity * tg
                fade = (1.0 - age ** 1.5) * 0.98
                stretch = 0.065 * (1.0 - 0.55 * age)
                splat_streak(tile[..., 1], x, y, vx_c, vy_c, g_rad[i] * (1.0 - 0.20 * age), fade, stretch)

            # B channel: thin delicate water crown strands (frames 0..5) + fine rim droplets persisting to frame 6
            for i in range(b_n):
                tb = t * (0.78 + 0.35 * (i % 5) / 4.0)
                if tb > b_life[i]:
                    continue
                age = tb / b_life[i]
                drag = 1.0 - np.exp(-tb * 1.1)
                x = b_x0[i] + b_vx[i] * drag * 0.85
                y = base_y + b_vy[i] * tb + 0.5 * gravity * tb * tb
                vx_c = b_vx[i] * np.exp(-tb * 1.1)
                vy_c = b_vy[i] + gravity * tb
                fade = (1.0 - age ** 1.9) * 0.95
                stretch = 0.085 * (1.0 - 0.50 * age)
                splat_streak(tile[..., 2], x, y, vx_c, vy_c, b_rad[i] * (1.0 - 0.25 * age), fade, stretch)

        # Clean border margin inside each 128x128 SubUV cell so MipBias=-2 never bleeds across cells
        mx = np.clip(np.minimum(xx, cw - 1.0 - xx) / 4.0, 0.0, 1.0)
        my = np.clip(np.minimum(yy, ch - 1.0 - yy) / 4.0, 0.0, 1.0)
        tile *= (mx * my)[..., None]
        out[row * ch : (row + 1) * ch, col * cw : (col + 1) * cw, :3] = np.clip(tile, 0.0, 1.0)

    mips = write_dds_2d(out_path, out, DXGI_FORMAT_R8G8B8A8_UNORM, generate_mips=True)
    print(
        f"  [OK] {out_path.name}: {w}x{h} RGBA8 ({mips} mips) | "
        f"mean=({out[...,0].mean():.3f},{out[...,1].mean():.3f},{out[...,2].mean():.3f})"
    )


def generate_curtain_mask(out_path: pathlib.Path, rng: np.random.Generator) -> None:
    """512x512 R8_UNORM: Soft organic cloud vignette guaranteed 0.0 at all 4 borders/corners."""
    n = 512
    c = np.linspace(-1.0, 1.0, n, dtype=np.float32)
    xx, yy = np.meshgrid(c, c)
    # Slightly horizontally elongated soft cloud mask (matching curtain sheet aspect)
    r = np.sqrt((xx * 1.05) ** 2 + (yy * 1.22) ** 2)
    base = np.clip(1.0 - r, 0.0, 1.0)
    base = (base * base * (3.0 - 2.0 * base)) ** 2.6

    # Gentle organic FBM breakup inside center
    fbm = _periodic_fbm_2d(n, n, [(3.0, 0.55), (6.0, 0.30), (12.0, 0.15)], rng)
    mod = np.clip(0.82 + 0.24 * fbm, 0.35, 1.15)
    # Strict border clamp to zero so CLAMP sampler never leaks quad edges
    border = np.clip((1.0 - np.maximum(np.abs(xx), np.abs(yy))) / 0.12, 0.0, 1.0)
    img = np.clip(base * mod * border * 0.64, 0.0, 0.62)
    img = gaussian_filter(img, sigma=10.0, mode="constant", cval=0.0)
    mips = write_dds_2d(out_path, img, DXGI_FORMAT_R8_UNORM, generate_mips=True)
    print(f"  [OK] {out_path.name}: {n}x{n} R8 ({mips} mips) | mean={img.mean():.3f} max={img.max():.3f}")


def _warp_periodic_3d(field: np.ndarray, wx: np.ndarray, wy: np.ndarray, wz: np.ndarray, amp_vox: float) -> np.ndarray:
    """Periodic 3D domain warp of a (N,N,N) volume using trilinear grid-wrap interpolation."""
    n = field.shape[0]
    g = np.arange(n, dtype=np.float32)
    zz, yy, xx = np.meshgrid(g, g, g, indexing="ij")
    coords = np.array(
        [
            (zz + wz * amp_vox) % n,
            (yy + wy * amp_vox) % n,
            (xx + wx * amp_vox) % n,
        ],
        dtype=np.float32,
    )
    return map_coordinates(field, coords, order=1, mode="grid-wrap").astype(np.float32)


def _periodic_fbm_3d_unit(n: int, octaves: list[tuple[float, float]], rng: np.random.Generator) -> np.ndarray:
    """Seamless periodic 3D FBM where each (freq, amp) shell is energy-normalized in 3D k-space (mean=0, std=1)."""
    f = np.fft.fftfreq(n) * n
    fr = np.fft.rfftfreq(n) * n
    kz, ky, kx = np.meshgrid(f, f, fr, indexing="ij")
    kr = np.sqrt(kx * kx + ky * ky + kz * kz)
    spec = np.zeros_like(kr, dtype=np.complex64)
    for freq, amp in octaves:
        sigma = max(freq * 0.42, 0.75)
        band = np.exp(-0.5 * ((kr - freq) / sigma) ** 2).astype(np.float32)
        band[0, 0, 0] = 0.0
        # Weight rfft interior planes by sqrt(2) so shell energy is strictly isotropic in 3D k-space
        w_rfft = np.ones_like(band)
        w_rfft[:, :, 1:-1] = 2.0
        norm = math.sqrt(float(np.sum((band * band) * w_rfft)) + 1e-12)
        band /= norm
        phase = rng.uniform(0.0, 2.0 * np.pi, size=kr.shape).astype(np.float32)
        spec += (amp * band) * (np.cos(phase) + 1j * np.sin(phase))
    out = np.fft.irfftn(spec, s=(n, n, n)).astype(np.float32)
    return out / max(float(out.std()), 1e-6)


def generate_curtain_noise_128(out_path: pathlib.Path, rng: np.random.Generator) -> None:
    """128x128x128 RGBA8_UNORM Texture3D: RainCurtains 3-layer 3D shafts (R), organic turbulent folds (G), fractal mist (B)."""
    n = 128

    # R (Vol01): Coarse 3D Worley cavity ridges (bright cusps around circular dark cavities) carved by macro voids
    # Target: mean ~0.094, std ~0.151, q50=0.0, q90~0.33, spec ~[0.42, 0.40, 0.15, 0.02, 0.003]
    f1_a, _ = _periodic_worley_3d(n, grid=4, rng=rng)
    f1_b, _ = _periodic_worley_3d(n, grid=6, rng=rng)
    # Bright spiky Worley cell-junction webs where F1 is large, crisp round black pockets near cell centers
    web = np.clip((f1_a * 0.76 + f1_b * 0.24 - 0.36) / 0.56, 0.0, 1.0) ** 1.15
    # Broad smooth macro void carving via subtraction (keeps surviving webs bright ~0.85 instead of dimming them)
    macro_r = _periodic_fbm_3d_unit(n, [(1.6, 0.80), (3.2, 0.35)], rng)
    carve = np.clip(0.32 - 0.34 * macro_r, 0.0, 0.95)
    ch_r = np.clip((web - carve) * 1.48, 0.0, 1.0)
    ch_r = gaussian_filter(ch_r, sigma=0.85, mode="wrap")

    # G (Vol02): Smooth, gently domain-warped organic 3D billowing folds (zero regular honeycomb grid!)
    # Target: mean ~0.383, std ~0.364, q10=0.0, q50~0.28, q90~0.95, spec ~[0.34, 0.43, 0.21, 0.02, 0.0]
    wx = _periodic_fbm_3d_unit(n, [(1.8, 0.78), (3.5, 0.35)], rng)
    wy = _periodic_fbm_3d_unit(n, [(1.8, 0.78), (3.5, 0.35)], rng)
    wz = _periodic_fbm_3d_unit(n, [(1.8, 0.78), (3.5, 0.35)], rng)
    base_g = _periodic_fbm_3d_unit(n, [(2.0, 0.65), (4.0, 0.60), (7.2, 0.26)], rng)
    # Mild 4.5-voxel warp creates sinuous organic cloud tongues without high-frequency folding
    warped_g = _warp_periodic_3d(base_g, wx, wy, wz, amp_vox=4.5)
    g_norm = (warped_g - float(warped_g.mean())) / max(float(warped_g.std()), 1e-5)
    # High-contrast billowing remap: broad 0.0 valleys and luminous ~0.95 cloud ridges
    ch_g = np.clip(0.35 + 0.62 * g_norm, 0.0, 1.0)
    ch_g = ch_g * ch_g * (3.0 - 2.0 * ch_g)
    ch_g = gaussian_filter(ch_g, sigma=1.4, mode="wrap")

    # B (Vol03): Drifting coarse mist bands with soft multi-octave feathery fractal wisps (zero salt-and-pepper static)
    # Target: mean ~0.100, std ~0.148, q50=0.0, q90~0.33, spec ~[0.49, 0.30, 0.14, 0.05, 0.022]
    fbm_b = _periodic_fbm_3d_unit(
        n,
        [(1.5, 0.88), (3.4, 0.50), (7.5, 0.30), (15.0, 0.17), (30.0, 0.095)],
        rng,
    )
    fbm_b = _warp_periodic_3d(fbm_b, wz, wx, wy, amp_vox=4.0)
    b_norm = (fbm_b - float(fbm_b.mean())) / max(float(fbm_b.std()), 1e-5)
    ch_b = np.clip((b_norm - 0.30) / 2.60, 0.0, 1.0) ** 1.15

    vol = np.stack([ch_r, ch_g, ch_b, np.ones_like(ch_r)], axis=-1).astype(np.float32)
    mips = write_dds_3d(out_path, vol, DXGI_FORMAT_R8G8B8A8_UNORM, generate_mips=True)
    print(
        f"  [OK] {out_path.name}: {n}^3 RGBA8 Texture3D ({mips} mips) | "
        f"mean=({ch_r.mean():.3f},{ch_g.mean():.3f},{ch_b.mean():.3f}) "
        f"std=({ch_r.std():.3f},{ch_g.std():.3f},{ch_b.std():.3f})"
    )


def generate_glimmer_32(out_path: pathlib.Path, rng: np.random.Generator) -> None:
    """32x32x32 R8_UNORM Texture3D: Cloudy soft-thresholded 3D gust wave & crystalline glimmer volume."""
    n = 32
    # Smooth billowy 3D FBM (~1-2 broad cloud clusters per 32^3 tile) matching exact gust wave + glimmer sparkle
    fbm = _periodic_fbm_3d(n, [(1.3, 0.68), (2.6, 0.38), (5.2, 0.20)], rng)
    vol = np.clip((fbm - 0.25) / 2.15, 0.0, 1.0) ** 1.18
    # Scale gently so mean ~0.194 and p95 ~0.68 (target crystalline sparkle rate)
    vol = np.clip(vol * (0.194 / max(float(vol.mean()), 1e-4)), 0.0, 1.0)
    mips = write_dds_3d(out_path, vol, DXGI_FORMAT_R8_UNORM, generate_mips=True)
    print(
        f"  [OK] {out_path.name}: {n}^3 R8 Texture3D ({mips} mips) | "
        f"mean={vol.mean():.3f} std={vol.std():.3f} p95={np.percentile(vol, 95):.3f}"
    )


def generate_puddle_mask(out_path: pathlib.Path, rng: np.random.Generator) -> None:
    """1024x1024 R8_UNORM: Seamless multi-octave puddle micro-topography patch noise."""
    n = 1024
    # Clumpier micro-puddle speckle matching road/soil grain scale (mean ~0.132, std ~0.119, p50 ~0.10, p95 ~0.38)
    octaves = [(6.0, 0.25), (14.0, 0.45), (28.0, 0.56), (56.0, 0.42), (96.0, 0.18)]
    fbm = _periodic_fbm_2d(n, n, octaves, rng)
    u = np.clip(fbm * 0.21 + 0.31, 0.0, 1.0)
    img = np.clip((u ** 2.10) * 1.10, 0.0, 1.0)
    mips = write_dds_2d(out_path, img, DXGI_FORMAT_R8_UNORM, generate_mips=True)
    print(
        f"  [OK] {out_path.name}: {n}x{n} R8 ({mips} mips) | "
        f"mean={img.mean():.3f} std={img.std():.3f} p50={np.percentile(img,50):.3f} p95={np.percentile(img,95):.3f}"
    )


def generate_puddle_rain_ripple(out_path: pathlib.Path, rng: np.random.Generator) -> None:
    """512x512 RGBA8_UNORM (STRICTLY 1 MIP!): Periodic Poisson-disk concentric raindrop ripples.

    Channel contract (SurfaceWetness.hlsl EvalConcentricRippleLayer):
      - RG: Constant-magnitude radial unit slope (+R=+X, +G=+Y, |nXY|=0.69) centered at 0.5, flat (0.5, 0.5) outside
      - B : Concave radial gradient (1 - r/R)^1.32 from 1.0 at center -> 0.0 at edge (exact outward ring speed)
      - A : Discrete constant phase offset ID per drop (uint8 in [1..254], skewed u^2.15 burst cadence); NO MIPMAPS!
    """
    n = 512
    # Pre-sample 92 radii spanning [19.0 .. 33.0 px] (median ~22.5 px, p75 ~27 px) and place largest first
    # so large sweeping ripples coexist with smaller drops at ~55% coverage.
    target_n = 91
    cand_radii = sorted(
        (float(18.2 + 14.2 * rng.beta(1.0, 2.65)) for _ in range(target_n)),
        reverse=True,
    )
    circles: list[tuple[float, float, float, int]] = []
    # Permute bursty gamma-1.95 phase distribution across disks so impacts have organic irregular cadence
    u_phases = (np.arange(target_n, dtype=np.float64) + rng.uniform(0.15, 0.85, size=target_n)) / target_n
    rng.shuffle(u_phases)
    phase_ids = [int(np.clip(round((u ** 1.95) * 254.0), 1, 254)) for u in u_phases]

    for idx, rad in enumerate(cand_radii):
        placed = False
        for pad in (0.6, -0.5, -2.0):
            for _ in range(1800):
                cx = float(rng.uniform(0.0, n))
                cy = float(rng.uniform(0.0, n))
                ok = True
                for ox, oy, orad, _ in circles:
                    dx = cx - ox
                    dx -= round(dx / n) * n
                    dy = cy - oy
                    dy -= round(dy / n) * n
                    if dx * dx + dy * dy < (rad + orad + pad) ** 2:
                        ok = False
                        break
                if ok:
                    circles.append((cx, cy, rad, phase_ids[idx]))
                    placed = True
                    break
            if placed:
                break

    out = np.zeros((n, n, 4), dtype=np.float32)
    out[..., 0] = 0.5
    out[..., 1] = 0.5

    yy, xx = np.meshgrid(np.arange(n, dtype=np.float32), np.arange(n, dtype=np.float32), indexing="ij")
    for cx, cy, rad, phase_u8 in circles:
        dx = xx - cx
        dx -= np.round(dx / n) * n
        dy = yy - cy
        dy -= np.round(dy / n) * n
        dist = np.sqrt(dx * dx + dy * dy)
        mask = dist < rad
        if not np.any(mask):
            continue
        rn = dist[mask] / rad  # 0 at center -> 1 at edge
        inv_d = 1.0 / np.maximum(dist[mask], 1e-4)
        ux = dx[mask] * inv_d
        uy = dy[mask] * inv_d
        # Constant radial unit normal amplitude (0.345 in [0,1] -> |nXY|=0.690 in [-1,1]), tiny smooth core at r<1.5px
        core = np.clip(dist[mask] / 1.5, 0.0, 1.0)
        slope_env = 0.345 * core
        out[mask, 0] = np.clip(0.5 + ux * slope_env, 0.0, 1.0)
        out[mask, 1] = np.clip(0.5 + uy * slope_env, 0.0, 1.0)
        # B = concave radial profile (1 - r/R)^1.32 matching exact ripple ring speed & outer-ring deceleration
        out[mask, 2] = np.clip((1.0 - rn) ** 1.32, 0.0, 1.0)
        # A = flat discrete phase ID (strictly constant per disk!)
        out[mask, 3] = phase_u8 / 255.0

    # CRITICAL: generate_mips=False so Alpha phase IDs never blend across mip boundaries!
    mips = write_dds_2d(out_path, out, DXGI_FORMAT_R8G8B8A8_UNORM, generate_mips=False)
    print(
        f"  [OK] {out_path.name}: {n}x{n} RGBA8 ({mips} mip, {len(circles)} periodic disks) | "
        f"RG_std=({out[...,0].std():.3f},{out[...,1].std():.3f}) B_mean={out[...,2].mean():.3f}"
    )


def generate_puddle_wind(out_path: pathlib.Path, rng: np.random.Generator) -> None:
    """512x512 RGBA8_UNORM: RG = gentle seamless capillary wind ripple normals, B = wind gust mask."""
    n = 512
    # Capillary wave height field -> periodic finite-difference normal with target std ~0.027
    h_field = _periodic_fbm_2d(n, n, [(5.0, 0.45), (10.0, 0.55), (20.0, 0.40), (40.0, 0.22)], rng)
    gx = (np.roll(h_field, -1, axis=1) - np.roll(h_field, 1, axis=1)) * 0.5
    gy = (np.roll(h_field, -1, axis=0) - np.roll(h_field, 1, axis=0)) * 0.5
    # Calibrate slope RMS to match SurfaceWetness.hlsl 0.14*windFactor (std ~0.027 in [0,1] space)
    scale = 0.027 / max(float(gx.std()), 1e-6)
    nx = np.clip(0.5 + gx * scale, 0.35, 0.65)
    ny = np.clip(0.5 + gy * scale, 0.35, 0.65)

    # B: High-contrast billowy wind-gust distortion mask (mean ~0.36, std ~0.36)
    fbm_b = _periodic_fbm_2d(n, n, [(2.2, 0.62), (4.8, 0.40), (10.0, 0.22), (20.0, 0.10)], rng)
    mask_b = np.clip((fbm_b + 0.08) * 0.56 + 0.26, 0.0, 1.0)
    mask_b = np.clip((mask_b - 0.16) / 0.68, 0.0, 1.0)

    rgba = np.stack([nx, ny, mask_b, np.ones_like(nx)], axis=-1).astype(np.float32)
    mips = write_dds_2d(out_path, rgba, DXGI_FORMAT_R8G8B8A8_UNORM, generate_mips=True, normalize_rg=True)
    print(
        f"  [OK] {out_path.name}: {n}x{n} RGBA8 ({mips} mips) | "
        f"RG_std=({nx.std():.3f},{ny.std():.3f}) B_mean={mask_b.mean():.3f} B_std={mask_b.std():.3f}"
    )


def main() -> None:
    ap = argparse.ArgumentParser(description="Generate all 11 WetnessEffects DX10 .dds assets.")
    ap.add_argument("--output", type=pathlib.Path, required=True, help="Output directory for WetnessEffects/Assets")
    ap.add_argument("--seed", type=int, default=20261228, help="Base PRNG seed")
    args = ap.parse_args()

    rng = np.random.default_rng(args.seed)
    args.output.mkdir(parents=True, exist_ok=True)
    print(f"Generating 11 WetnessEffects DX10 DDS assets -> {args.output}")
    generate_rain_focus(args.output / "rain_focus.dds", rng)
    generate_rain_outfocus(args.output / "rain_outfocus.dds", rng)
    generate_splash_dot(args.output / "splash_dot.dds")
    generate_splash_scale(args.output / "splash_scale.dds", rng)
    generate_splash_droplets(args.output / "splash_droplets.dds", rng)
    generate_curtain_mask(args.output / "curtain_mask.dds", rng)
    generate_curtain_noise_128(args.output / "curtain_noise_128.dds", rng)
    generate_glimmer_32(args.output / "glimmer_32.dds", rng)
    generate_puddle_mask(args.output / "puddle_mask.dds", rng)
    generate_puddle_rain_ripple(args.output / "puddle_rain_ripple.dds", rng)
    generate_puddle_wind(args.output / "puddle_wind.dds", rng)


if __name__ == "__main__":
    main()
