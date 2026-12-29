# SPDX-License-Identifier: GPL-3.0-or-later
"""Shared building blocks of the Commonwealth Shaders water texture generators.

Seeded periodic spectral, morphological, and quantile-mapping primitives for procedural water textures.
"""
from __future__ import annotations

import numpy as np
from numba import njit, prange
from numpy.fft import fft2, fftfreq, ifft2


# --------------------------------------------------------------------------- spectra
def kgrid(n: int):
    ky = fftfreq(n)[:, None] * n
    kx = fftfreq(n)[None, :] * n
    return kx, ky, np.maximum(np.hypot(kx, ky), 1e-9)


def gaussian_modes(rng: np.random.Generator, n: int, amp) -> np.ndarray:
    """Fourier modes of a real periodic Gaussian field; amp(kx, ky, k) is the amplitude spectrum."""
    kx, ky, k = kgrid(n)
    f = fft2(rng.standard_normal((n, n))) * amp(kx, ky, k)
    f[0, 0] = 0.0
    f[n // 2, :] = 0.0
    f[:, n // 2] = 0.0
    return f


def resample_modes(f: np.ndarray, s: int) -> np.ndarray:
    """Zero-pad (or crop) a mode array to another grid size, keeping real-space values."""
    n = f.shape[0]
    h = min(n, s) // 2
    out = np.zeros((s, s), complex)
    out[:h, :h] = f[:h, :h]
    out[-h + 1:, :h] = f[-h + 1:, :h]
    out[:h, -h + 1:] = f[:h, -h + 1:]
    out[-h + 1:, -h + 1:] = f[-h + 1:, -h + 1:]
    return out * (s / n) ** 2


def lowpass(a: np.ndarray, sigma: float) -> np.ndarray:
    """Periodic Gaussian blur, sigma in pixels."""
    _, _, k = kgrid(a.shape[0])
    return np.real(ifft2(fft2(a) * np.exp(-0.5 * (2 * np.pi * k / a.shape[0] * sigma) ** 2)))


def box_down(a: np.ndarray, f: int) -> np.ndarray:
    h, w = a.shape[:2]
    return a.reshape(h // f, f, w // f, f, *a.shape[2:]).mean((1, 3))


def match_quantiles(a: np.ndarray, q, v) -> np.ndarray:
    """Monotone tone curve that gives `a` the quantiles v at the probabilities q."""
    s = np.sort(a.ravel())
    x = np.interp(q, np.linspace(0, 1, s.size), s)
    x = np.maximum.accumulate(x + np.arange(len(x)) * 1e-12)
    return np.interp(a, x, v)


# --------------------------------------------------------------------------- Perlin (improved noise, periodic)
def _fade(t):
    return t * t * t * (t * (t * 6.0 - 15.0) + 10.0)


def perlin(rng: np.random.Generator, size: int, cells: int, offset=(0.5, 0.5), z: float = 0.0) -> np.ndarray:
    """Periodic improved Perlin noise: a slice at height z (0..1) of the 3-D noise with the 12 cube-edge gradients."""
    e = np.array([(1, 1, 0), (-1, 1, 0), (1, -1, 0), (-1, -1, 0), (1, 0, 1), (-1, 0, 1), (1, 0, -1), (-1, 0, -1), (0, 1, 1), (0, -1, 1), (0, 1, -1), (0, -1, -1)], float)
    y = (np.arange(size) + offset[0]) * cells / size
    x = (np.arange(size) + offset[1]) * cells / size
    iy, ix = np.floor(y).astype(int), np.floor(x).astype(int)
    fy, fx = (y - iy)[:, None], (x - ix)[None, :]
    u, v, w = _fade(fx), _fade(fy), _fade(z)
    out = np.zeros((size, size))
    for dz, wz in ((0, 1 - w), (1, w)):
        g = e[rng.integers(0, 12, (cells, cells))]
        if wz == 0:
            continue
        for dy in (0, 1):
            for dx in (0, 1):
                gg = g[np.ix_((iy + dy) % cells, (ix + dx) % cells)]
                out += wz * (u if dx else 1 - u) * (v if dy else 1 - v) * (gg[..., 0] * (fx - dx) + gg[..., 1] * (fy - dy) + gg[..., 2] * (z - dz))
    return out


# --------------------------------------------------------------------------- choppy (Tessendorf) wave surface
@njit(cache=True, fastmath=True)
def _raster(X, Y, H, SX, SY, M):
    """Top view of the displaced periodic grid: z-buffered triangles, keeps height and surface slopes."""
    s = H.shape[0]
    zb = np.full((M, M), -1e30, np.float32)
    ox = np.zeros((M, M), np.float32)
    oy = np.zeros((M, M), np.float32)
    k = M / s
    for i in range(s):
        i1 = (i + 1) % s
        for j in range(s):
            j1 = (j + 1) % s
            px = (j * k + X[i, j], (j + 1) * k + X[i, j1], j * k + X[i1, j], (j + 1) * k + X[i1, j1])
            py = (i * k + Y[i, j], i * k + Y[i, j1], (i + 1) * k + Y[i1, j], (i + 1) * k + Y[i1, j1])
            h = (H[i, j], H[i, j1], H[i1, j], H[i1, j1])
            a = (SX[i, j], SX[i, j1], SX[i1, j], SX[i1, j1])
            b = (SY[i, j], SY[i, j1], SY[i1, j], SY[i1, j1])
            for t in range(2):
                p, q, r = (0, 1, 2) if t == 0 else (1, 3, 2)
                x0, y0, x1, y1, x2, y2 = px[p], py[p], px[q], py[q], px[r], py[r]
                d = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0)
                if abs(d) < 1e-9:
                    continue
                ya, yb = int(np.ceil(min(y0, y1, y2) - 0.5)), int(np.floor(max(y0, y1, y2) - 0.5))
                xa, xb = int(np.ceil(min(x0, x1, x2) - 0.5)), int(np.floor(max(x0, x1, x2) - 0.5))
                for yy in range(ya, yb + 1):
                    cy = yy + 0.5
                    for xx in range(xa, xb + 1):
                        cx = xx + 0.5
                        w1 = ((cx - x0) * (y2 - y0) - (x2 - x0) * (cy - y0)) / d
                        w2 = ((x1 - x0) * (cy - y0) - (cx - x0) * (y1 - y0)) / d
                        w0 = 1.0 - w1 - w2
                        if w0 < -1e-6 or w1 < -1e-6 or w2 < -1e-6:
                            continue
                        z = w0 * h[p] + w1 * h[q] + w2 * h[r]
                        u, v = yy % M, xx % M
                        if z > zb[u, v]:
                            zb[u, v] = z
                            ox[u, v] = w0 * a[p] + w1 * a[q] + w2 * a[r]
                            oy[u, v] = w0 * b[p] + w1 * b[q] + w2 * b[r]
    return zb, ox, oy


class Choppy:
    """Gaussian wave field whose points are pushed sideways towards the crests (Tessendorf 2001)."""

    def __init__(self, modes: np.ndarray, size: int, chop: float, grid: int):
        n = modes.shape[0]
        kx, ky, k = kgrid(grid)
        f = resample_modes(modes, grid)
        w = 2 * np.pi / size                       # wavenumber index -> radians per output pixel
        re = lambda m: np.real(ifft2(m))
        self.size, self.grid, self.f, self.w, self.k = size, grid, f, w, k
        self.h = re(f)
        # D = -chop * grad(h) / |k| moves matter uphill, so crests get sharp and troughs round
        self.dx, self.dy = re(chop * 1j * kx / k * f), re(chop * 1j * ky / k * f)
        self.hx, self.hy = re(1j * kx * w * f), re(1j * ky * w * f)
        self.jxx, self.jyy, self.jxy = re(-chop * kx * kx / k * w * f), re(-chop * ky * ky / k * w * f), re(-chop * kx * ky / k * w * f)
        self.jac = (1 + self.jxx) * (1 + self.jyy) - self.jxy ** 2

    def surface(self, ss: int):
        """Height and true surface slopes on a (size*ss)^2 grid seen from above."""
        d = np.where(np.abs(self.jac) < 0.02, np.where(self.jac < 0, -0.02, 0.02), self.jac)
        sx = (self.hx * (1 + self.jyy) - self.hy * self.jxy) / d
        sy = (self.hy * (1 + self.jxx) - self.hx * self.jxy) / d
        c = 12.0
        q = np.maximum(np.hypot(sx, sy) / c, 1.0)
        f32 = lambda a: a.astype(np.float32)
        return _raster(f32(self.dx * ss), f32(self.dy * ss), f32(self.h), f32(sx / q), f32(sy / q), self.size * ss)


@njit(cache=True, fastmath=True)
def splat(X, Y, V, k, M):
    """Deposit the value V of every displaced grid point on an M^2 periodic image (bilinear)."""
    s = V.shape[0]
    o = np.zeros((M, M))
    for i in range(s):
        for j in range(s):
            x = (j + 0.5) * k + X[i, j] - 0.5
            y = (i + 0.5) * k + Y[i, j] - 0.5
            x0, y0 = np.floor(x), np.floor(y)
            fx, fy = x - x0, y - y0
            a, b = int(y0) % M, int(x0) % M
            a1, b1 = (a + 1) % M, (b + 1) % M
            v = V[i, j]
            o[a, b] += (1 - fx) * (1 - fy) * v
            o[a, b1] += fx * (1 - fy) * v
            o[a1, b] += (1 - fx) * fy * v
            o[a1, b1] += fx * fy * v
    return o


# --------------------------------------------------------------------------- inviscid Burgers / Hopf-Lax surface
@njit(cache=True, fastmath=True)
def _envelope_rows(f, a, pad):
    """1-D lower envelope of parabolas f(q) + a (x-q)^2 along rows, periodic (Felzenszwalb & Huttenlocher 2012)."""
    h, n = f.shape
    out = np.empty_like(f)
    m = n + 2 * pad
    v = np.empty(m, np.int64)
    z = np.empty(m + 1)
    for r in range(h):
        g = f[r]
        k = 0
        v[0] = 0
        z[0], z[1] = -1e30, 1e30
        for q in range(1, m):
            fq = g[(q - pad) % n]
            while True:
                p = v[k]
                s = ((fq + a * q * q) - (g[(p - pad) % n] + a * p * p)) / (2 * a * (q - p))
                if s > z[k]:
                    break
                k -= 1
            k += 1
            v[k] = q
            z[k], z[k + 1] = s, 1e30
        k = 0
        for x in range(pad, pad + n):
            while z[k + 1] < x:
                k += 1
            p = v[k]
            out[r, x - pad] = a * (x - p) * (x - p) + g[(p - pad) % n]
    return out


def parabolic_min(h: np.ndarray, curvature, pad=128) -> np.ndarray:
    """min_q h(q) + curvature/2 |x-q|^2: round bowls that meet in sharp crests (Hopf-Lax solution).

    curvature and pad may be (x, y) pairs for waves that are stretched along one axis.
    """
    cx, cy = curvature if np.ndim(curvature) else (curvature, curvature)
    px, py = pad if np.ndim(pad) else (pad, pad)
    t = _envelope_rows(h.astype(np.float64), 0.5 * cx, int(px))
    return _envelope_rows(np.ascontiguousarray(t.T), 0.5 * cy, int(py)).T
