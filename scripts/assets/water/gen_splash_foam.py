# SPDX-License-Identifier: GPL-3.0-or-later
"""WaterSplashFoam: rough white water seen from above at a slant, simulated and rendered here.

water()    a layer of liquid on hilly ground is stirred and splashes for a moment (fluid.py). A map of long bands decides
           what happens where: raised froth (fine stirring, many small drops in the air), masses of water that are thrown
           up and tear into sheets, or calm water. A few ropes of water hang over it.
draw()     light, height and lone drops of the liquid as the tile sees them. The box of the simulation stands at 45 degrees
           to the tile so the diamond-lattice tile repeats cleanly after half its size in both directions.
picture()  the alpha. High water is bright and fades towards its foot like hills in mist, what lies deep is out of
           focus. Drops and sparks too fine for the grid are drawn last.
Relief normals are derived from the alpha field via a calibrated multi-band gradient filter.
"""
from __future__ import annotations

import numpy as np
from numba import get_num_threads, njit
from numpy.fft import fft2, fftfreq, ifft2
from scipy.ndimage import map_coordinates

import fluid
import quilt
import render_liquid
import wtl

N = 1024
CELLS, HEIGHT = 1088, 128                                # simulation grid
PER = 4                                                  # particles per cell
VOXEL = 2                                                # voxels per cell when drawing
TILT = .5                                                # how far the view leans: rows per layer of height
DIAGONAL = np.sqrt(2.)

# calibrated spectral & tone targets for the splash foam sprite
PROB = [0, .01, .05, .1, .2, .35, .5, .65, .8, .9, .95, .99, .999, 1]
TONE = [.2902, .349, .3882, .4118, .4471, .4941, .5333, .5843, .651, .7059, .7373, .7882, .8275, .898]
CONTRAST = [.02845, .03076, .0341, .03087, .02481, .02731, .02619, .0244, .02338, .02029, .01663, .01275, .00873, .00479, .00163, .0009]
BLUR = [.7, 1.4, 2.8, 5.6, 11., 22., 44.]                # strength of the detail between two blurs where the surroundings are
LOCAL = np.array([[279, 272, 322, 323, 351, 309],        # dark ... bright (sixths of the tile), x 1e-5
                  [528, 517, 618, 612, 666, 579],
                  [982, 1026, 1206, 1179, 1290, 1099],
                  [1342, 1547, 1756, 1743, 1896, 1596],
                  [1433, 1933, 2077, 2110, 2162, 1772],
                  [1486, 2212, 2257, 2362, 2298, 1904],
                  [1538, 2218, 2144, 2211, 2386, 1944]]) * 1e-5
BROAD = .06826                                           # strength of the light blurred by 44 pixels


def _step(x, a, b):
    t = np.clip((x - a) / (b - a), 0, 1)
    return t * t * (3 - 2 * t)


def _rank(a):
    return np.argsort(np.argsort(a.ravel())).reshape(a.shape) / a.size


# --------------------------------------------------------------------------- random fields
def _octaves(rng, n):
    """band(length): noise of unit strength with wavelengths around `length` cells."""
    def band(length, width=.55):
        a = np.real(ifft2(wtl.gaussian_modes(rng, n, lambda kx, ky, k: np.exp(-(np.log(np.maximum(k, 1e-3) * length / n) / width) ** 2))))
        return a / a.std()
    return band


def _curl_noise(rng, n, nz, longest, shortest, slope):
    """Turbulent velocity without sources on an n x n x nz grid; its energy falls like k^-slope between two wavelengths."""
    kx, ky, kz = [a.astype(np.float32) for a in (fftfreq(n)[:, None, None], fftfreq(n)[None, :, None], fftfreq(nz)[None, None, :nz // 2 + 1])]
    k = np.sqrt(kx ** 2 + ky ** 2 + kz ** 2)
    k[0, 0, 0] = 1
    e = k ** (-(slope + 2) / 2) * np.exp(-(1 / (longest * k)) ** 4) * np.exp(-(k * shortest) ** 4) / k
    a = [np.fft.rfftn(rng.standard_normal((n, n, nz), dtype=np.float32)) * e for _ in range(3)]
    v = [np.fft.irfftn(1j * c, (n, n, nz)).astype(np.float32) for c in (ky * a[2] - kz * a[1], kz * a[0] - kx * a[2], kx * a[1] - ky * a[0])]
    s = np.sqrt(sum((c ** 2).mean() for c in v) / 3)
    return np.stack([c / s for c in v], -1)


def _regions(rng, n, length, stretch, angle):
    """0 (calm) .. 1 (froth), evenly distributed: long uneven bands."""
    c, s = np.cos(angle), np.sin(angle)

    def amp(kx, ky, k):
        u, v = kx * c + ky * s, -kx * s + ky * c
        return np.exp(-((u * stretch) ** 2 + v ** 2) * (length / n) ** 2)

    a = np.real(ifft2(wtl.gaussian_modes(rng, n, amp)))
    b = _octaves(rng, n)(length * .3, .5)
    return _rank(a / a.std() + .35 * b)


# --------------------------------------------------------------------------- liquid
@njit
def _drops(seed, n, low, top, r0, r1, power, number, crowd):
    """Drops (x, y, z, radius) between two heights that do not touch each other; crowd is the chance to stay at a place."""
    np.random.seed(seed)
    side = int(2 * r1 + 1.3)
    m = n // side
    first, after, D, c = np.full((m, m), -1), np.empty(number, np.int64), np.empty((number, 4)), 0
    for _ in range(number):
        r = r0 * (1 - np.random.random() * (1 - (r0 / r1) ** power)) ** (-1 / power)
        for _ in range(60):
            x, y, z = np.random.random() * n, np.random.random() * n, low + r + np.random.random() * (top - low - 2 * r)
            if np.random.random() > crowd[int(x), int(y)]:
                continue
            a, b, ok = min(int(x) // side, m - 1), min(int(y) // side, m - 1), True
            for i in range(-1, 2):
                for j in range(-1, 2):
                    e = first[(a + i) % m, (b + j) % m]
                    while e >= 0:
                        dx, dy, dz = abs(D[e, 0] - x), abs(D[e, 1] - y), D[e, 2] - z
                        dx, dy = min(dx, n - dx), min(dy, n - dy)
                        if dx * dx + dy * dy + dz * dz < (D[e, 3] + r + .3) ** 2:
                            ok = False
                        e = after[e]
            if ok:
                D[c] = (x, y, z, r)
                after[c] = first[a, b]
                first[a, b] = c
                c += 1
                break
    return D[:c]


def _balls(rng, D, z):
    """Particles of the drops D, moved to the heights z, and the number of the drop each belongs to."""
    k = np.repeat(np.arange(len(D)), np.maximum(4, (PER * 4.19 * D[:, 3] ** 3).astype(int)))
    b = rng.normal(size=(len(k), 3))
    b *= (rng.random(len(k)) ** (1 / 3) / np.linalg.norm(b, axis=1))[:, None] * D[k, 3:4]
    return b + np.stack([D[k, 0], D[k, 1], z[k]], -1), k


def _ropes(rng, n, top, sets):
    """Uneven ropes of water that rest on the crests of `top`; sets = (number, (length), (radius)) in cells."""
    X, V = [np.zeros((0, 3))], [np.zeros((0, 3))]
    for number, length, radius in sets:
        for _ in range(int(round(number))):
            l, r = rng.uniform(*length), radius[0] * (radius[1] / radius[0]) ** rng.random()
            t = rng.normal(np.pi / 2 - .55, .35) - np.pi / 4                   # down to the right in the tile
            m = int(2.4 * l * 4 * r * r * PER * 2.2)
            s, o = rng.uniform(0, 1, m), rng.uniform(-1, 1, (m, 2)) * r * 1.8
            ph, head = rng.uniform(0, 6.28, 6), rng.uniform(.1, .4)
            R = r * (.55 + head * np.exp(-((s - .22) / .16) ** 2) + .13 * np.sin(s * l / r * .5 + ph[0]) + .16 * np.sin(s * l / r * .23 + ph[1]))
            R *= np.clip(1 - np.abs(2 * s - 1) ** 3, 0, 1) ** .6 * (1 - .35 * s)
            ok = np.hypot(o[:, 0], o[:, 1]) < R
            s, o = s[ok], o[ok]
            ok = rng.random(len(s)) < np.pi * np.mean(np.maximum(R, 0) ** 2) * l * PER / max(len(s), 1)
            s, o = s[ok], o[ok]
            c, q = np.cos(t), np.sin(t)
            x0, y0 = rng.uniform(0, n, 2)

            def path(s, side=0):
                bend = l * (.07 * np.sin(s * 3.2 + ph[2]) + .015 * np.sin(s * 9 + ph[3])) + side
                return x0 + c * s * l - q * bend, y0 + q * s * l + c * bend

            k = np.linspace(0, 1, 40)
            x, y = path(k)
            line = top[x.astype(int) % n, y.astype(int) % n]
            fit = np.polyfit(k, line, 2)
            x, y = path(s, o[:, 0])
            z = np.polyval(fit, s) + .35 * (line - np.polyval(fit, k)).max() + 1.2 * r + o[:, 1]
            W = np.stack([c * (s - .5) * 2 + rng.normal(0, .5), q * (s - .5) * 2 + rng.normal(0, .5), np.full(len(s), .4)], -1)
            ok = z > 3
            X.append(np.stack([x % n, y % n, z], -1)[ok])
            V.append(W[ok])
    return np.concatenate(X), np.concatenate(V)


def water(seed, n=CELLS, height=HEIGHT, moment=4, log=None):
    """Particles of the tile and the map of its regions (0 calm .. 1 froth), both in the axes of the box."""
    rng = np.random.default_rng(seed)
    band = _octaves(rng, n)
    kind = _regions(rng, n, 470, 1.9, .80 + np.pi / 4)
    plateau, calm = _step(kind, .52, .80), 1 - _step(kind, .12, .42)
    hills = band(220, .45)
    hills = hills + .45 * band(220 / 2.3, .4)
    floor = np.clip(38 + 13 * hills * (1 - .5 * calm) + 30 * (kind - .5) + 6 * band(.5 * n), 2, height - 50)
    vigour = .35 + _step(kind, .08, .45) * (1 - .6 * plateau)
    depth = np.maximum(12 + 1.5 * band(100), 5)
    m = n * n * 19 * PER
    X = np.stack([rng.uniform(0, n, m), rng.uniform(0, n, m), rng.uniform(0, 19, m)], -1).astype(np.float32)
    i, j = X[:, 0].astype(int) % n, X[:, 1].astype(int) % n
    ok = X[:, 2] < depth[i, j]
    X, i, j = X[ok], i[ok], j[ok]
    s = np.clip(X[:, 2] / depth[i, j], 0, 1)             # 0 on the ground .. 1 on the surface
    X[:, 2] += floor[i, j]
    k = X[:, 2].astype(int) % 64
    # stirring: large masses everywhere, smaller ones mostly and the finest only in the froth
    V = 3.4 * _curl_noise(rng, n, 64, 200, 18, 2.2)[i, j, k] * (vigour[i, j] * (.35 + .65 * s))[:, None]
    V += 1.7 * _curl_noise(rng, n, 64, 60, 6, 1.8)[i, j, k] * ((.2 + (1 - .2) * plateau[i, j]) * (.35 + .65 * s))[:, None]
    V += 3. * _curl_noise(rng, n, 64, 14, 3.2, 1.)[i, j, k] * ((.03 + .97 * plateau[i, j]) * s ** 1.5)[:, None]
    jet = 3. * (np.clip(band(170) + .2, 0, None) ** 1.4 - .35) * vigour
    lean = np.clip(jet, 0, None)
    V += np.stack([.1 * lean[i, j] * s, -.6 * lean[i, j] * s, jet[i, j] * s], -1)
    for a in range(2):
        V[:, a] += 2.2 * (.6 * band(.5 * n) + .8 * band(110))[i, j] * s
    # drops in the air over the froth, ropes
    top, share = floor + depth, (n / 384) ** 2
    D = _drops(seed * 7 + 1, n, 0., 7., .8, 4., 2.2, int(50000 * share), np.clip((kind / kind.max()) ** 1.6 + .03, 0, 1))
    i, j = D[:, 0].astype(int) % n, D[:, 1].astype(int) % n
    Y, k = _balls(rng, D, D[:, 2] * (.35 + .65 * kind[i, j] / kind.max()) + 1 + top[i, j])
    fly = rng.normal(0, .7, (len(D), 3))
    fly[:, 2] = rng.normal(.6, 1.1, len(D))
    Q, W = _ropes(rng, n, top, ((.4 * share, (170, 300), (6., 9.5)), (.8 * share, (70, 170), (2.2, 4.5))))
    X, V = np.concatenate([X, Y, Q]), np.concatenate([V.astype(np.float32), fly[k], W])
    ok = X[:, 2] < height - 5
    liquid = fluid.Liquid((n, n, height), per_cell=PER, cohesion=3., gravity=.25, visc=.03, surface=4., floor=floor)
    liquid.add(X[ok], V[ok])
    del X, V
    while liquid.time < moment - 1e-3:
        liquid.advance(1.)
        if log:
            log(f"time {liquid.time:.0f} of {moment}, {len(liquid.X) / 1e6:.0f} million particles")
    return liquid.X, kind


# --------------------------------------------------------------------------- picture
def draw(X, height, size=N):
    """Light and height (in pixels) of the liquid on the tile, the lone particles, and the pixels per cell."""
    n = CELLS
    count, start = np.zeros((2 * get_num_threads(), n // fluid.SLAB), np.int64), np.zeros(n // fluid.SLAB + 1, np.int64)
    order, M = np.empty(len(X), np.int32), np.zeros((n, n, height), np.float32)
    fluid._order(X, n, count, start, order)
    fluid._mass(X, order, start, M, np.float32(1 / PER))
    c = render_liquid.crowding(X, M) > .22
    lone, X = X[~c], X[c]
    order = np.empty(len(X), np.int32)
    fluid._order(X, n, count, start, order)
    D = render_liquid.density(X, start, order, (n * VOXEL, n * VOXEL, height * VOXEL), float(VOXEL), 1.2 * VOXEL)
    q = D[::7, ::7]
    D /= np.median(q[q > .5 * np.median(q[q > 0])])
    render_liquid.round_off(D, 2., .42)
    sx, sy = .45, -.6                                    # the light comes from the upper left of the tile
    L = render_liquid.light(D, .035, (sx + sy) / DIAGONAL, (sy - sx) / DIAGONAL, .22)
    cell = size / (n * DIAGONAL)
    light, z = render_liquid.view(D, L, size, VOXEL / cell, TILT, .25, .08, .5)
    x, y, w = (lone[:, 0] - lone[:, 1]) / DIAGONAL, (lone[:, 0] + lone[:, 1]) / DIAGONAL, n * DIAGONAL
    lone = np.concatenate([np.stack([(x + k * w / 2) % w, (y + k * w / 2) % w, lone[:, 2]], -1) for k in (0, 1)])
    return light.astype(float), z.astype(float) / VOXEL * cell, lone, cell


def _turned(field, size=N):
    """A map of the box as the tile sees it."""
    n = field.shape[0]
    s = (np.arange(size) + .5) * n * DIAGONAL / size
    x, y = s[None], s[:, None]
    return map_coordinates(field, [((x + y) / DIAGONAL - .5) % n, ((y - x) / DIAGONAL - .5) % n], order=1, mode="grid-wrap")


def _waves(rng, n=N):
    """band(lo, hi): noise of unit strength with lo..hi waves per 1024 pixels."""
    def band(lo, hi):
        lo, hi = lo * n / 1024, hi * n / 1024
        a = np.real(ifft2(wtl.gaussian_modes(rng, n, lambda kx, ky, k: np.exp(-(lo / np.maximum(k, 1e-6)) ** 4 - (k / hi) ** 4))))
        return a / a.std()
    return band


def _streaks(noise, z, steps=9, length=1.1):
    """Noise smeared down the slopes: the fine lines that the flow draws on the liquid."""
    N = noise.shape[0]
    f = fft2(wtl.lowpass(z, 5))
    gx, gy = np.real(ifft2(f * 2j * np.pi * fftfreq(N)[None])), np.real(ifft2(f * 2j * np.pi * fftfreq(N)[:, None]))
    gy = gy - .15 * np.abs(gy).mean()
    q = np.hypot(gx, gy) + 1e-6
    gx, gy = length * gx / q, length * gy / q
    y, x = np.mgrid[:N, :N].astype(float)
    s = noise.copy()
    for way in (1, -1):
        u, v = x.copy(), y.copy()
        for _ in range(steps):
            i, j = v.astype(int) % N, u.astype(int) % N
            u, v = u + way * gx[i, j], v + way * gy[i, j]
            s += map_coordinates(noise, [v % N, u % N], order=1, mode="grid-wrap")
    return s / s.std()


def _tones(a, lo, hi, rounds=2):
    """Apply calibrated tone curve and per-band local contrast to the simulated splash foam."""
    a = wtl.match_quantiles(a, PROB, TONE)
    for _ in range(rounds):
        a = wtl.match_quantiles(quilt.to_contrast(a, CONTRAST, lo, hi, periodic=True), PROB, TONE)
    return a


def _by_brightness(a, lo=.5, hi=1.7):
    """Give every band the strength it should have at the brightness of its surroundings."""
    B = [a] + [wtl.lowpass(a, s) for s in BLUR]
    r, m = _rank(B[-1]), LOCAL.shape[1]
    out = B[-1].mean() + (B[-1] - B[-1].mean()) * np.clip(BROAD / B[-1].std(), .6, 1.8)
    for i, target in enumerate(LOCAL):
        d = B[i] - B[i + 1]
        have = np.array([d[(r >= c / m) & (r < (c + 1) / m)].std() for c in range(m)])
        out = out + d * wtl.lowpass(np.interp(r, (np.arange(m) + .5) / m, np.clip(target / have, lo, hi)), 8)
    return wtl.match_quantiles(out, PROB, TONE)


def picture(light, height, lone, kind, cell, seed):
    """Alpha of the tile. Heights are in pixels, `cell` is the size of a grid cell in pixels."""
    rng = np.random.default_rng(seed)
    N = height.shape[0]
    share_ = (N / 1024) ** 2                             # numbers below are for a tile of 1024 pixels
    band = _waves(rng, N)
    base = wtl.lowpass(height, 26)
    q = height - base
    z = base + np.where(q > 0, 9 * np.log1p(np.maximum(q, 0) / 9), q)       # what flies high over the rest is not much brighter
    rank = _rank(wtl.lowpass(z, .6))
    up, foam = _step(rank, .15, .75), _step(kind, .30, .92)
    # 1. height, light, and how far a point stands above its surroundings at four scales
    fine, sun = wtl.lowpass(z, .45), np.log(np.maximum(light, .05))
    sun = (sun - wtl.lowpass(sun, 40)) / sun.std()
    a = .42 * rank ** .9 + .15 * np.tanh(.7 * sun)
    for scale, reach, share, calmed in ((2.2, 1.4, .10, 0), (5., 3., .15, .45), (12., 6., .15, .45), (30., 12., .12, 0)):
        a += share * (1 - calmed * foam * up) * np.tanh((fine - wtl.lowpass(z, scale)) / reach)
    a += .022 * _streaks(band(60, 420), z) * (.35 + .65 * wtl.lowpass(up, 3))
    # 2. what lies deep is out of focus
    q = _step(wtl.lowpass(rank, 2.), .05, .32)
    m = 1 - .85 * q
    a = wtl.lowpass(q * a + (1 - q) * (.2 * a + .8 * wtl.lowpass(a * m, 3.2) / wtl.lowpass(m, 3.2)), .45)
    a = _tones(a, .6, 1.7)

    # 3. crumbs of froth, drops the simulation threw off, spray in patches, sparks
    def scatter(w, number):
        w, number = w + 1e-9, int(number * share_)
        g = rng.choice(N * N, number, p=(w / w.sum()).ravel())
        return g % N + rng.random(number), g // N + rng.random(number)

    def at(b, x, y):
        return b[y.astype(int) % N, x.astype(int) % N]

    def drop(x, y, r, bright, stretch, turn, soft):
        o = np.argsort(bright)
        render_liquid.spray(a, x[o], y[o], r[o], stretch[o], turn[o], bright[o], soft)

    def lift(x, y):                                      # drops stand out more over dark water
        return np.clip(.55 - at(wtl.lowpass(a, 4), x, y), 0, .25) / .25 * rng.random(len(x))

    patch = .6 * band(3, 9) + .4 * band(9, 34)
    x, y = scatter(np.clip(patch + .6, 0, None) * (foam * up) ** 1.3, 6000)
    r = np.minimum(.8 * (1 - rng.random(len(x))) ** (-1 / 3.), 2.6)
    drop(x, y, r, np.minimum(at(wtl.lowpass(a, 1.2), x, y) + rng.uniform(0, .09, len(x)), .87), np.ones(len(x)), np.zeros(len(x)), .9)
    # a crowd of droplets where froth breaks up over dark water
    edge = wtl.lowpass(up, 5)
    edge = np.clip(4 * edge * (1 - edge) - .35, 0, None) * np.clip(patch + .1, 0, None) ** 1.3
    x, y = scatter(edge * np.clip(.5 + band(12, 40), 0, None) ** 2, 1500)
    r = np.minimum(.9 * (1 - rng.random(len(x))) ** (-1 / 2.4), 4.2)
    drop(x, y, r, np.minimum(at(wtl.lowpass(a, 3.), x, y) + rng.uniform(.07, .22, len(x)) * np.clip(r / 1.4, .5, 1.1), .86),
         1 + np.minimum(rng.exponential(.3, len(x)), 1.5), rng.normal(1.0, .6, len(x)), .7)
    x, y = lone[:, 0] * cell % N, (lone[:, 1] - lone[:, 2] * TILT) * cell % N
    k = np.flatnonzero((lone[:, 2] > 8) & (lone[:, 2] * cell > at(wtl.lowpass(height, 2), x, y) + 4))
    k = k[rng.permutation(len(k))[:int(750 * share_)]]
    x, y = x[k], y[k]
    r = np.minimum(1.5 * (1 - rng.random(len(x))) ** (-1 / 1.9), 5.6)
    drop(x, y, r, np.minimum(at(wtl.lowpass(a, 2.5), x, y) + rng.uniform(.10, .24, len(x)) + .20 * lift(x, y), .86),
         1 + np.minimum(rng.exponential(.22, len(x)), 1.1), rng.normal(1.2, .5, len(x)), .75)
    x, y = scatter(np.clip(.8 * patch + .2, 0, None) ** 1.5, 1300)
    r = np.minimum((1 - rng.random(len(x))) ** (-1 / 2.1), 6.)
    drop(x, y, r, np.minimum(at(wtl.lowpass(a, 2.), x, y) + (rng.uniform(.08, .26, len(x)) + .2 * lift(x, y)) * np.clip(r / 1.5, .5, 1), .88),
         1 + np.minimum(rng.exponential(.25, len(x)), 1.4), rng.normal(-1.2, .6, len(x)), .75)
    x, y = scatter(np.clip(patch, 0, None) ** 2 * np.clip(a - .55, 0, None), 500)
    drop(x, y, rng.uniform(.5, 1.1, len(x)), np.minimum(at(a, x, y) + rng.uniform(.08, .22, len(x)), .9), np.ones(len(x)), np.zeros(len(x)), .6)
    a = wtl.lowpass(a, .4)
    for _ in range(4):
        a = _by_brightness(quilt.to_contrast(a, CONTRAST, .5, 1.5, periodic=True))
    return np.clip(a, 0, 1)


# normal (-1..1) per unit slope of alpha, by wavenumber of the tile
NORMAL_K = np.sqrt(np.array([1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384]) *
                   np.array([2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 513]))
NORMAL_GAIN = [204.3, 192.4, 188.3, 157.9, 120.6, 82.5, 55.4, 39.1, 26.7, 17.8, 11.89, 7.87, 5.03, 3.35, 2.03, 1.58, .24]


def splash_normal(a):
    """RGB normal of alpha seen as a height at every scale; the original normals are shorter than 1 where they lean."""
    kx, ky, k = wtl.kgrid(N)
    f = 1.28 * fft2(a) * np.interp(np.log(k), np.log(NORMAL_K), NORMAL_GAIN) * 2 * np.pi / N   # 1.28: what the unit length takes off again
    x, y = .0014 - np.real(ifft2(1j * kx * f)), .0058 - np.real(ifft2(1j * ky * f))
    r = np.hypot(x, y)
    q = 1 / np.sqrt(1 + r * r)
    r *= q
    return .5 + .5 * np.stack([x * q, y * q, 1 - r ** 2 - .33 * r ** 4], -1)


def tile(X, kind):
    """The four channels from the simulated water."""
    light, height, lone, cell = draw(X, HEIGHT)
    a = np.rint(picture(light, height, lone, _turned(kind), cell, 1) * 255) / 255
    return np.dstack([splash_normal(a), a])


def splash_foam(seed=47, log=print):
    """About twenty minutes on 20 threads, 15 GB of memory."""
    return tile(*water(seed, log=log))
