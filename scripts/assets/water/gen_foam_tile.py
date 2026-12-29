# SPDX-License-Identifier: GPL-3.0-or-later
"""WaterFoamTile: sea foam seen from above, generated from scratch.

Rising water opens holes in a layer of foam and pushes the foam into the walls between them. The walls of several
sets of cells (power diagrams of random discs) give wide cream lines, threads and fine cracks; the film between them is
brightest next to the lines and dark in the middle of the cells; it is filled with a raft of round bubbles, and torn
flakes lie beside the lines, mapped through the calibrated foam tone curve below.
"""
from __future__ import annotations

import numpy as np
from numba import njit, prange
from numpy.fft import fft2, ifft2

import wtl

N = 1024
PROB = [0, .01, .05, .1, .2, .35, .5, .65, .8, .9, .95, .99, .999, 1]
TONE = [0, 0, .0039, .0314, .098, .1843, .2824, .4196, .5765, .6824, .7451, .8314, .902, 1]
FLAT = 1.5                                               # cells are this much wider than high


@njit(parallel=True, fastmath=True)
def _cells(X, Y, cx, cy, R, n, flat):
    """Distances to the three nearest discs (negative inside) and the numbers of the two nearest."""
    h, w = X.shape
    D = np.empty((3, h, w), np.float32)
    K = np.empty((2, h, w), np.int32)
    for i in prange(h):
        for j in range(w):
            d1 = d2 = d3 = 1e9
            k = l = 0
            for m in range(len(R)):
                dx, dy = X[i, j] - cx[m], Y[i, j] - cy[m]
                dx -= n * np.round(dx / n)
                dy = (dy - n * np.round(dy / n)) * flat
                d = np.sqrt(dx * dx + dy * dy) - R[m]
                if d < d1:
                    d3, d2, l, d1, k = d2, d1, k, d, m
                elif d < d2:
                    d3, d2, l = d2, d, m
                elif d < d3:
                    d3 = d
            D[0, i, j], D[1, i, j], D[2, i, j], K[0, i, j], K[1, i, j] = d1, d2, d3, k, l
    return D, K


@njit
def _darts(seed, n, r0, r1, gap, tries, power, flat):
    """Random discs, large ones first; a new centre keeps gap*r away from the discs already there."""
    np.random.seed(seed)
    X, Y, R = np.empty(tries), np.empty(tries), np.empty(tries)
    c = 0
    for t in range(tries):
        r = r1 - (r1 - r0) * (t / tries) ** power
        x, y = np.random.random() * n, np.random.random() * n
        ok = True
        for e in range(c):
            dx, dy = abs(X[e] - x), abs(Y[e] - y)
            dx, dy = min(dx, n - dx), min(dy, n - dy) * flat
            if np.sqrt(dx * dx + dy * dy) - R[e] < gap * r:
                ok = False
                break
        if ok:
            X[c], Y[c], R[c] = x, y, r
            c += 1
    return X[:c], Y[:c], R[:c]


@njit
def _raft(seed, n, rad, density, coarse):
    """Bubbles of the given radii (largest first) that do not overlap, more of them where `density` is high; those wider
    than fine froth only where `coarse` is high."""
    np.random.seed(seed)
    tries, r1 = len(rad), rad[0]
    g, c = 8, 0
    m = n // g
    head, nxt = -np.ones((m, m), np.int32), np.empty(tries, np.int32)
    X, Y, R = np.empty(tries), np.empty(tries), np.empty(tries)
    for r in rad:
        for _ in range(6):
            x, y = np.random.random() * n, np.random.random() * n
            if np.random.random() > density[int(y), int(x)] or (r > 1.15 and np.random.random() > coarse[int(y), int(x)] ** (r / 1.6)):
                continue
            ok, k, u, v = True, int((r + r1) * .98 / g) + 1, int(y) // g, int(x) // g
            for i in range(-k, k + 1):
                for j in range(-k, k + 1):
                    e = head[(u + i) % m, (v + j) % m]
                    while ok and e >= 0:
                        dx, dy = abs(X[e] - x), abs(Y[e] - y)
                        dx, dy = min(dx, n - dx), min(dy, n - dy)
                        ok = dx * dx + dy * dy >= (.98 * (R[e] + r)) ** 2
                        e = nxt[e]
            if ok:
                X[c], Y[c], R[c], nxt[c] = x, y, r, head[u, v]
                head[u, v] = c
                c += 1
                break
    return X[:c], Y[:c], R[:c]


@njit
def _draw(X, Y, R, depth, n):
    """Dark insides and bright rims of the bubbles."""
    H, W = np.zeros((n, n)), np.zeros((n, n))
    for e in range(len(X)):
        r = R[e]
        k = int(r + 4)
        for i in range(int(Y[e]) - k, int(Y[e]) + k + 1):
            for j in range(int(X[e]) - k, int(X[e]) + k + 1):
                d = np.sqrt((i + .5 - Y[e]) ** 2 + (j + .5 - X[e]) ** 2)
                h, w = depth[e] / (1 + np.exp((d - r + .25) / .35)), depth[e] * np.exp(-((d - r - .5) / .75) ** 2)
                u, v = i % n, j % n
                H[u, v] = max(H[u, v], h)
                W[u, v] = max(W[u, v], w)
    return H, W


def _hash(K, seed):
    """One random number per pair of neighbouring cells."""
    a, b = np.minimum(K[0], K[1]).astype(np.uint64), np.maximum(K[0], K[1]).astype(np.uint64)
    h = (a * np.uint64(73856093)) ^ (b * np.uint64(19349663)) ^ np.uint64(seed * 83492791)
    h = (h ^ (h >> np.uint64(13))) * np.uint64(0x9E3779B97F4A7C15)
    return (h >> np.uint64(40)).astype(np.float64) / 2 ** 24


def step(x, a, b):
    t = np.clip((x - a) / (b - a), 0, 1)
    return t * t * (3 - 2 * t)


def foam_tile(seed=33):
    rng = np.random.default_rng(seed)
    yy, xx = np.mgrid[:N, :N] + .5

    def band(lo, hi, slope=0.):
        a = np.real(ifft2(wtl.gaussian_modes(rng, N, lambda kx, ky, k: np.exp(-(lo / k) ** 4 - (k / hi) ** 4) * k ** -slope)))
        return a / a.std()

    def drawn(lo, hi, e, slope=0.):
        """Noise whose grains are longer than high."""
        def f(kx, ky, k):
            k = np.maximum(np.hypot(kx * e, ky / e), 1e-9)
            return np.exp(-(lo / k) ** 4 - (k / hi) ** 4) * k ** -slope
        a = np.real(ifft2(wtl.gaussian_modes(rng, N, f)))
        return a / a.std()

    def warp():
        return sum(a * band(lo, hi, 1.) for a, lo, hi in ((9, 2, 12), (3.2, 12, 40), (1.5, 40, 110), (.50, 110, 260)))

    def cells(X, Y, k, r0, r1, gap, tries, power=.6, flat=FLAT):
        d = _darts(seed * 100 + k, N, r0, r1, gap, tries, power, flat)
        return d, *_cells(X, Y, *d, float(N), flat)

    def threads(D, K, k, share, w0, w1, junction, rough, power=2.2):
        """Signed distance (pixels, > 0 inside) to the foam on a share of the walls, and a random number per wall."""
        q = _hash(K, seed * 100 + k + 50)
        on = step(_hash(K, seed * 100 + k), 1 - share - .03, 1 - share + .03)
        w = (w0 + (w1 - w0) * q ** power + junction * np.exp(-(D[2] - D[0]) / 12) * q) * (1 + .5 * band(5, 24, .5)) + rough * band(12, 80, .6)
        return w * on - 1.2 * (1 - on) - (D[1] - D[0]) / 2, q

    def inside(v, w):
        return 1 - np.exp(-np.maximum(v, 0) / w)

    wx, wy = warp(), warp()
    X, Y = xx + wx, yy + wy
    region, low, cloud, mid = drawn(1.2, 3, 1.35), drawn(1.8, 7, 1.35, .7), band(9, 60, 1.), drawn(5, 26, 1.3, .8)
    # 1. lines and threads
    _, D, K = cells(xx + 1.6 * wx, yy + 1.6 * wy, 1, 66, 125, .7, 8000, flat=1.75)
    v0, _ = threads(D, K, 2, .72, 1.6, 14, 10, 1.1)
    big, D, K = cells(X, Y, 3, 26, 86, .62, 40000)
    v1, q1 = threads(D, K, 4, .80, .5, 5.2, 7, .6)
    lev, depth = rng.random(len(big[0]))[K[0]], step(-D[0] / big[2][K[0]], 0, .9)
    _, D2, K2 = cells(X + .8 * wy, Y - .8 * wx, 5, 9, 32, .75, 60000)
    v2, q2 = threads(D2, K2, 6, .62, .2, 1.9, 2.4, .7)
    milk = .52 + .05 * cloud + .035 * mid
    line0, line1 = step(v0, -3.2, 2.4), step(v1, -2.2, 1.7)
    # 2. film: bright beside the lines, dark in the middle of the cells, a third of which are open water
    src = np.maximum(line0, line1 * step(q1, .5, .95))
    glow = .35 * wtl.lowpass(src, 6) + 1.0 * wtl.lowpass(src, 16) + 1.7 * wtl.lowpass(src, 40)
    film = (.015 + .45 * glow) * np.exp(.42 * low + .34 * mid + .9 * (lev - .5))
    film *= 1 - depth * np.where(lev < .36, .93, .35)
    film = .75 * film + .25 * wtl.lowpass(film, 5)
    film *= .40 / np.quantile(film, .9)
    film = .66 * (1 - np.exp(-film / .56))
    film *= 1 + 0.42 * step(film, .02, .24) * np.tanh(.8 * (.80 * band(80, 220) + .6 * band(26, 80)))   # thick film is lace
    a = np.maximum(film, step(v2, -.9, 1.1) * (.22 + .34 * q2))
    a = np.maximum(a, line1 * (milk - .13 + .12 * q1 + .17 * inside(v1, 2.2) + .07 * np.exp(-np.maximum(v1, 0) / 1.4)))
    a = np.maximum(a, line0 * (milk - .02 + .17 * inside(v0, 5) + .07 * np.exp(-np.maximum(v0, 0) / 1.8)))
    # 3. parts of the tile are cream with many small openings
    small, D, K = cells(X + .7 * wy, Y + .7 * wx, 7, 8, 46, .74, 30000, .55)
    vs, _ = threads(D, K, 8, .86, .8, 7.5, 6, .6, 1.5)
    o = np.minimum(-D[0] + .5 * band(20, 90, .5), -vs)
    _, D3, K3 = cells(X - .6 * wy, Y + .9 * wx, 9, 4, 12, .8, 60000)
    v3, q3 = threads(D3, K3, 10, .36, .1, 1., 1, .5)
    lv, hole = rng.random(len(small[0]))[K[0]], step(o, -3.4, 2.2)
    dark = np.maximum(.02 + .24 * lv ** 1.8 * np.exp(-np.maximum(o, 0) / 12), step(v3, -.9, .9) * (.14 + .3 * q3))
    cream = milk - .08 + .05 * low + .05 * np.exp(np.minimum(o, 0) / 3) + .20 * inside(-o, 5)
    m = step(region + .45 * mid, .70, 1.45)
    a = a * (1 - m) + m * (cream * (1 - hole) + dark * hole)
    # 4. flakes: a band-limited noise cut at a level that depends on how much torn foam there is
    foamy = step(a, .07, .28)
    solid = np.maximum(np.maximum(line0, line1) * (1 - m), m * (1 - hole))
    swarm = step(band(3, 10, .5) + .45 * band(14, 60, .5), .55, 1.75) * (.45 + .55 * np.exp(np.minimum(np.maximum(v0, v1 - 6), 0) / 26)) * (1 - .75 * m)
    flakes = step(.95 * drawn(50, 105, 1.12) + .50 * band(110, 240) - 2.75 + 3.6 * swarm, -.12, .35)
    a = np.maximum(a, flakes * (.45 + .08 * band(60, 250) + .10 * swarm))
    # 5. bubbles: power-law size distribution with a few hundred large cells and dense micro-bubbles
    small_r = (2.9 ** -3.3 + rng.random(700000) * (.6 ** -3.3 - 2.9 ** -3.3)) ** (-1 / 3.3)
    radii = np.sort(np.concatenate([small_r, 2.9 * (1 - .88 * rng.random(700)) ** (-1 / 2.6)]))[::-1].copy()
    bx, by, br = _raft(seed * 100 + 11, N, radii, np.clip(.45 + .55 * step(film, .08, .30) + .35 * band(4, 20), .05, 1) * (.12 + .88 * foamy),
                       .04 + .96 * step(band(3, 12, .4), .1, 1.5))
    seen = np.clip(.72 + .28 * step(film, .04, .20) + .16 * band(2.5, 12), .45, 1)[by.astype(int) % N, bx.astype(int) % N]
    H, W = _draw(bx, by, br, seen * (.62 + .38 * step(br, .8, 2.2)) * np.clip(rng.normal(.88, .18, len(bx)), .2, 1), N)
    a = a * (1 - .92 * H * (1 - .68 * solid)) + .26 * W * foamy * (1 - .85 * step(a, .40, .60))
    a *= 1 + (.07 + .02 * step(a, .3, .5)) * band(70, 300, .3) * foamy
    return np.clip(wtl.match_quantiles(a, PROB, TONE), 0, 1)


# DetailNormals slice 2: change of the stored normal per unit slope of the foam value, by wavenumber of the tile
NORMAL_K = np.sqrt(np.array([1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192]) * np.array([2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 513]))
NORMAL_GAIN = [18.2, 18.1, 17.4, 16.5, 15.1, 12.3, 9.2, 5.97, 3.95, 2.3, 1.19, .547, .31, .09, 0]


def foam_normal(foam):
    """Soft normal of the foam relief height field (RG) via calibrated band-pass gradient filter."""
    kx, ky, k = wtl.kgrid(foam.shape[0])
    f = fft2(foam) * np.interp(np.log(k), np.log(NORMAL_K), NORMAL_GAIN) * 2 * np.pi / foam.shape[0]
    return np.clip(.494 - np.stack([np.real(ifft2(1j * kx * f)), np.real(ifft2(1j * ky * f))], -1), 0, 1)
