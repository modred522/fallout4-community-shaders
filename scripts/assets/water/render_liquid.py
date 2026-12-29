# SPDX-License-Identifier: GPL-3.0-or-later
"""Milky rendering of a periodic layer of liquid particles: light enters from above and spreads in the liquid."""
from __future__ import annotations

import numpy as np
from numba import njit, prange


@njit(parallel=True, fastmath=True)
def density(X, start, order, shape, scale, radius):
    """Smooth density (arbitrary units) on a grid with `scale` voxels per cell; particles must be grouped in x strips 8 cells wide."""
    nx, ny, nz = shape
    D = np.zeros(shape, np.float32)
    k = int(radius) + 1
    s = np.float32(1 / radius ** 3)
    for c in range(2):
        for h in prange((len(start) - 1) // 2):
            for o in range(start[2 * h + c], start[2 * h + c + 1]):
                p = order[o]
                x, y, z = X[p, 0] * scale, X[p, 1] * scale, X[p, 2] * scale
                a, b, d = int(x), int(y), int(z)
                for i in range(a - k, a + k + 1):
                    for j in range(b - k, b + k + 1):
                        e = (i + .5 - x) ** 2 + (j + .5 - y) ** 2
                        if e < radius * radius:
                            for l in range(max(0, d - k), min(nz, d + k + 1)):
                                q = 1 - (e + (l + .5 - z) ** 2) / (radius * radius)
                                if q > 0:
                                    D[i % nx, j % ny, l] += s * q * q
    return D


@njit(parallel=True, fastmath=True)
def light(D, absorb, sx, sy, spread):
    """Light arriving at every voxel from above; it drifts by (sx, sy) voxels per layer and diffuses sideways."""
    nx, ny, nz = D.shape
    L = np.empty_like(D)
    S = np.ones((nx, ny), np.float32)
    N = np.empty_like(S)
    ax, ay = int(np.floor(sx)), int(np.floor(sy))
    fx, fy = sx - ax, sy - ay
    for l in range(nz - 1, -1, -1):
        for i in prange(nx):
            for j in range(ny):
                L[i, j, l] = S[i, j]
        for i in prange(nx):                             # absorb, then shift and blur for the next layer
            for j in range(ny):
                S[i, j] *= np.exp(-absorb * D[i, j, l])
        for i in prange(nx):
            for j in range(ny):
                u, v = i - ax, j - ay
                c = (1 - fx) * (1 - fy) * S[u % nx, v % ny] + fx * (1 - fy) * S[(u - 1) % nx, v % ny] + (1 - fx) * fy * S[u % nx, (v - 1) % ny] + fx * fy * S[(u - 1) % nx, (v - 1) % ny]
                m = S[(u + 1) % nx, v % ny] + S[(u - 1) % nx, v % ny] + S[u % nx, (v + 1) % ny] + S[u % nx, (v - 1) % ny]
                N[i, j] = (1 - 4 * spread) * c + spread * m
        S, N = N, S
    return L


@njit(parallel=True, fastmath=True)
def _blur(A, w):
    """Blur the periodic volume A in place with the symmetric kernel w (middle first) along all three axes."""
    nx, ny, nz = A.shape
    k = len(w) - 1
    for i in prange(nx):
        t, line = np.empty((ny, nz), np.float32), np.empty(nz, np.float32)
        for j in range(ny):
            for l in range(nz):
                t[j, l] = w[0] * A[i, j, l]
            for d in range(1, k + 1):
                a, b = (j - d) % ny, (j + d) % ny
                for l in range(nz):
                    t[j, l] += w[d] * (A[i, a, l] + A[i, b, l])
        for j in range(ny):
            for l in range(nz):
                line[l] = w[0] * t[j, l]
                for d in range(1, k + 1):
                    line[l] += w[d] * (t[j, max(l - d, 0)] + t[j, min(l + d, nz - 1)])
            A[i, j] = line
    for j in prange(ny):
        t = np.empty((nx, nz), np.float32)
        for i in range(nx):
            for l in range(nz):
                t[i, l] = w[0] * A[i, j, l]
            for d in range(1, k + 1):
                a, b = (i - d) % nx, (i + d) % nx
                for l in range(nz):
                    t[i, l] += w[d] * (A[a, j, l] + A[b, j, l])
        for i in range(nx):
            A[i, j] = t[i]


@njit(parallel=True, fastmath=True)
def _clip(A, lo, hi):
    nx, ny, nz = A.shape
    for i in prange(nx):
        for j in range(ny):
            for l in range(nz):
                A[i, j, l] = min(max((A[i, j, l] - lo) / (hi - lo), 0.), 1.)


def round_off(D, sigma, threshold):
    """Round the surface of the density D in place: blur it by `sigma` voxels and make it steep again
    (the motion by curvature of Merriman, Bence and Osher 1992: surface tension acting for a moment)."""
    w = np.exp(-np.arange(int(3 * sigma + 1) + 1) ** 2 / (2 * sigma ** 2))
    _clip(D, 0., 1.)
    _blur(D, (w / (2 * w.sum() - w[0])).astype(np.float32))
    _clip(D, threshold - .25, threshold + .25)


@njit(parallel=True, fastmath=True)
def view(D, L, out, scale, tilt, opacity, lo, hi):
    """Orthographic picture of the periodic volume D lit by L, and the mean height seen in it (in voxels).

    One pixel is `scale` voxels wide. The rows of the picture run along (1, 1) of the volume and its columns along (1, -1),
    so a picture of the diagonal of the volume is periodic too. The view leans by `tilt` voxels per voxel of depth.
    """
    nx, ny, nz = D.shape
    P, Z = np.zeros((out, out), np.float32), np.zeros((out, out), np.float32)
    h = np.sqrt(.5)
    for r in prange(out):
        for c in range(out):
            X, T, a, m = (c + .5) * scale, 1., 0., 0.
            for s in range(2 * nz - 2):
                z = nz - 1.01 - .5 * s
                Y = (r + .5) * scale + z * tilt
                x, y = (X + Y) * h - .5, (Y - X) * h - .5
                i, j, l = int(np.floor(x)), int(np.floor(y)), int(z)
                if D[i % nx, j % ny, l] + D[(i + 1) % nx, (j + 1) % ny, l + 1] + D[(i + 1) % nx, j % ny, l] + D[i % nx, (j + 1) % ny, l + 1] <= 0:
                    continue                             # empty
                fx, fy, fz = x - i, y - j, z - l
                d = g = 0.
                for u in range(2):
                    for v in range(2):
                        for w in range(2):
                            q = (fx if u else 1 - fx) * (fy if v else 1 - fy) * (fz if w else 1 - fz)
                            d += q * D[(i + u) % nx, (j + v) % ny, l + w]
                            g += q * L[(i + u) % nx, (j + v) % ny, l + w]
                t = min(max((d - lo) / (hi - lo), 0.), 1.)
                b = 1 - np.exp(-opacity * t * t * (3 - 2 * t))
                a += T * b * g
                m += T * b * z
                T *= 1 - b
                if T < .004:
                    break
            P[r, c], Z[r, c] = a, m
    return P, Z


@njit(parallel=True, fastmath=True)
def crowding(X, M):
    """Density of the liquid around every particle, read from the grid mass M: small for lone particles."""
    nx, ny, nz = M.shape
    r = np.empty(X.shape[0], np.float32)
    for p in prange(X.shape[0]):
        a, b, c, s = int(X[p, 0] + .5), int(X[p, 1] + .5), int(X[p, 2] + .5), np.float32(0)
        for i in range(-1, 1):
            for j in range(-1, 1):
                for l in range(-1, 1):
                    s += M[(a + i) % nx, (b + j) % ny, min(max(c + l, 0), nz - 1)]
        r[p] = s / 8
    return r


@njit(fastmath=True)
def spray(A, x, y, r, e, t, bright, soft):
    """Draw round or drawn-out droplets (centre, radius, stretch, direction, brightness) on the periodic picture A."""
    n = A.shape[0]
    for d in range(len(x)):
        k = int(r[d] * e[d] + 3 * soft + 2)
        c, s = np.cos(t[d]), np.sin(t[d])
        for i in range(int(y[d]) - k, int(y[d]) + k + 1):
            for j in range(int(x[d]) - k, int(x[d]) + k + 1):
                u, v = (j + .5 - x[d]) * c + (i + .5 - y[d]) * s, -(j + .5 - x[d]) * s + (i + .5 - y[d]) * c
                q = np.sqrt((u / e[d]) ** 2 + (v * np.sqrt(e[d])) ** 2)
                w = 1 / (1 + np.exp((q - r[d]) / (.35 * soft)))
                if w > .01:
                    h = max(0., 1 - (q / (r[d] + .5)) ** 2)            # brighter towards the middle
                    a = A[i % n, j % n]
                    A[i % n, j % n] = a + w * (max(bright[d] * (.82 + .18 * h), a + .02) - a) * .85
