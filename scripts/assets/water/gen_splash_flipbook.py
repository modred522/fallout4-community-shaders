# SPDX-License-Identifier: GPL-3.0-or-later
"""WaterSplashFlipbook: one violent burst of water seen from the side, 4 x 2 frames of 256 px, generated from scratch.

All the water leaves one place at once and every piece of it keeps its own velocity, so the picture at time t is a map of
the velocities scaled up by the distance covered so far (drag slows light pieces), plus gravity. The pieces are:
  threads  the rims that stay when sheets of water burst: curves in velocity space that share nodes, are nearly straight
           from node to node, stretch, thin out and break into drops
  sheets   the last closed ones, between two rims, torn open within the first four frames
  jets     two uneven bundles of directions, filled with slugs of water and with nets of short threads
  drops    from the torn threads, stopped ones in the jets, free ones in clusters
  spray    20000 fine drops that are a bundle of streaks in the first frame, and mist around the base
Alpha is the covered share of a pixel during the exposure; the normal is computed from it.
"""
from __future__ import annotations

import numpy as np
from numba import njit
from numpy.fft import fft2, fftfreq, ifft2, irfft, rfft
from scipy.ndimage import map_coordinates

import wtl

F, S = 256, 4                                            # frame size, supersampling
END = 7.5                                                # time of the last frame; frame k is taken at k + 1/2
FALL = 2.0                                               # gravity, pixels per frame squared


# --------------------------------------------------------------------------- drawing
@njit(fastmath=True)
def _capsules(c, a, b, r, q):
    """Paths a -> b (x, y) of discs with radius r, all in subpixels, drawn with opacity q over the lighter of old and new."""
    n = c.shape[0]
    for e in range(len(r)):
        if r[e] < .5:
            continue
        x, y, dx, dy = a[e, 0], a[e, 1], b[e, 0] - a[e, 0], b[e, 1] - a[e, 1]
        l2, k = dx * dx + dy * dy + 1e-9, r[e] + 1.5
        for i in range(max(0, int(min(y, y + dy) - k)), min(n, int(max(y, y + dy) + k) + 2)):
            for j in range(max(0, int(min(x, x + dx) - k)), min(n, int(max(x, x + dx) + k) + 2)):
                u, v = j + .5 - x, i + .5 - y
                t = min(max((u * dx + v * dy) / l2, 0.), 1.)
                w = min(r[e] + .5 - np.sqrt((u - t * dx) ** 2 + (v - t * dy) ** 2), 1.) * q[e]
                if w > c[i, j]:
                    c[i, j] = w


@njit(fastmath=True)
def _streaks(c, a, b, r, q):
    """Adds the optical depth of fine drops: soft streaks a -> b, thinner towards their ends."""
    n = c.shape[0]
    for e in range(len(r)):
        x, y, dx, dy = a[e, 0], a[e, 1], b[e, 0] - a[e, 0], b[e, 1] - a[e, 1]
        l2, k = dx * dx + dy * dy + 1e-9, 2.2 * r[e] + 1
        for i in range(max(0, int(min(y, y + dy) - k)), min(n, int(max(y, y + dy) + k) + 2)):
            for j in range(max(0, int(min(x, x + dx) - k)), min(n, int(max(x, x + dx) + k) + 2)):
                u, v = j + .5 - x, i + .5 - y
                t = min(max((u * dx + v * dy) / l2, 0.), 1.)
                c[i, j] += q[e] * np.exp(-((u - t * dx) ** 2 + (v - t * dy) ** 2) / r[e] ** 2) * (1 - .55 * abs(2 * t - 1))


# --------------------------------------------------------------------------- lines
def _along(rng, n, lo, hi, step):
    """Noise along a line (unit variance) with wavelengths between lo and hi pixels, sampled every `step` pixels."""
    m = 2 ** int(np.ceil(np.log2(n + 32)))
    k = np.abs(fftfreq(m, step)[:m // 2 + 1])
    v = irfft(rfft(rng.standard_normal(m)) * np.exp(-(1 / hi / np.maximum(k, 1e-9)) ** 4 - (k * lo) ** 4), m)
    return v[:n] / max(v.std(), 1e-9)


def _curve(points, stiff=0., step=.4):
    """Curve through the points, resampled to equal steps; `stiff` 0 is Catmull-Rom, 1 is straight from point to point."""
    p = np.asarray(points, float)
    p = np.vstack([2 * p[0] - p[1], p, 2 * p[-1] - p[-2]])
    u = np.linspace(0, len(p) - 3 - 1e-6, 1500)
    i = u.astype(int)
    t = (u - i)[:, None]
    m = (1 - stiff) * .5 * (p[2:] - p[:-2])
    x = ((2 * t ** 3 - 3 * t ** 2 + 1) * p[i + 1] + (t ** 3 - 2 * t ** 2 + t) * m[i]
         + (3 * t ** 2 - 2 * t ** 3) * p[i + 2] + (t ** 3 - t ** 2) * m[i + 1])
    s = np.r_[0, np.cumsum(np.hypot(*np.diff(x, axis=0).T))]
    w = np.linspace(0, s[-1], max(12, int(s[-1] / step)))
    return np.stack([np.interp(w, s, x[:, 0]), np.interp(w, s, x[:, 1])], -1), s[-1]


def _tangent(x):
    t = np.gradient(x, axis=0)
    return t / np.maximum(np.hypot(*t.T), 1e-9)[:, None]


# --------------------------------------------------------------------------- pieces of water
class _Burst:
    """Positions are given as they are in the last frame; `drag` 0 is ballistic, large values stop early; `start` is the
    distance from the base at time 0."""

    def __init__(self, rng):
        self.rng, self.threads, self.sheets, self.drops = rng, [], [], []
        u = rng.uniform
        self.side = rng.choice([-1, 1])                  # +1: angle 0 is to the right
        self.base = np.array([128 - self.side * u(0, 12), u(160, 167)])
        # a long jet up to one side, a flatter one to the other side, a weak one; each is a bundle of fingers
        bundles = (u(130, 152), 8, 6, 1., 1.), (u(1, 23), 11, 6, .75, .74), (u(35, 110), 20, 2, .10, .8)
        self.jets = np.array([(rng.normal(angle, wide), u(1.6, 4.2), share * rng.gamma(2, .5), reach * u(.6, 1))
                              for angle, wide, n, share, reach in bundles for _ in range(n)])

    def pick(self, n):
        """n fingers of the jets, by their share of the water: angle, width, share, reach."""
        return self.jets[self.rng.choice(len(self.jets), n, p=self.jets[:, 2] / self.jets[:, 2].sum())]

    def at(self, angle, far):
        a = np.radians(angle)
        return self.base + np.stack([np.cos(a) * self.side, -.84 * np.sin(a)], -1) * np.asarray(far)[..., None]

    def off(self, s):
        return self.rng.normal(0, s, 2)

    def place(self, x, start, drag, t, fall=1.):
        q = np.where(drag < 1e-3, t / END, (1 - np.exp(-drag * t)) / (1 - np.exp(-np.maximum(drag, 1e-3) * END)))
        q = q[..., None] if np.ndim(q) else q
        p = self.base + (x - self.base) * q + start * (1 - q)
        p[:, 1] += .5 * FALL * fall * (t * t - t * END)
        return p

    def add_drops(self, x, start, r, drag, born, life, fall=1., opacity=1., drift=0.):
        n = len(x)
        r, drag, born, life, opacity = (np.broadcast_to(np.asarray(v, float), (n,)).copy() for v in (r, drag, born, life, opacity))
        self.drops.append((x, start, r, drag, born, life, opacity, self.rng.normal(0, 1, (n, 2)) * drift, fall))

    def thread(self, points, r, drag=0., tears=99., life=99., sway=1.6, crook=.65, start=(0, 0), spread=3., thin=.38,
               taper=.6, tip=0., stiff=0.):
        """A thread through `points`; it tears into drops around the time `tears` and is gone `life` frames later."""
        rng = self.rng
        x, length = _curve(points, stiff)
        n, step = len(x), length / max(len(x) - 1, 1)
        noise = lambda lo, hi: _along(rng, n, lo, hi, step)
        t = _tangent(x)
        normal = np.stack([-t[:, 1], t[:, 0]], -1)
        u = np.linspace(0, 1, n)
        ends = np.minimum(1, 7 * u * (1 - u) + .1)[:, None]
        x = x + ends * normal * (sway * noise(40, 160) * min(1, length / 90))[:, None]
        x = x + ends * normal * (.12 * noise(4, 13))[:, None]
        kinks = ends * normal * ((noise(9, 36) + .25 * noise(4, 11)) * crook * min(1, length / 14))[:, None]
        width = r * np.exp(.28 * noise(14, 90) + .23 * noise(2.2, 8))
        width = width * (1 - taper * np.abs(2 * u - 1) ** (3 if taper < 1 else 2)) * (1 - tip * u)
        s = u * length
        knots = np.zeros(n)
        for c in np.r_[rng.uniform(0, length, rng.poisson(length / 50)), [0, length] * (rng.random(2) < .4)]:
            for d in rng.normal(0, 1.3, rng.integers(1, 4)):
                knots = np.maximum(knots, rng.uniform(.2, 1.) * np.exp(-.5 * ((s - c - d) / rng.uniform(.6, 1.3)) ** 2))
        width = width * (1 + .8 * knots)
        torn = tears + 1.3 * noise(16, 110) if tears < 50 else np.full(n, tears)
        begin = np.stack([noise(35, 200), noise(35, 200)], -1) * spread + np.asarray(start, float)
        self.threads.append(dict(x=x, start=begin, kinks=kinks, r=width, drag=drag, torn=torn, thin=thin, last=tears + life))
        c = np.cumsum(1.7 + rng.exponential(3.6, int(length / 3) + 4))
        c = np.minimum((c[c < length] / max(step, 1e-9)).astype(int), n - 1)
        c = c[torn[c] < END + .5]
        if len(c):
            size = np.minimum(width[c] * 1.18 * np.exp(rng.normal(0, .34, len(c))), 1.2)
            self.add_drops(x[c], begin[c], size, drag, torn[c], np.minimum(life, rng.gamma(3., 1.7, len(c))), drift=.55)
        return x, begin

    def sheet(self, one, two, drag, dies, tone):
        """Water between two threads (positions, starts); holes open around the time `dies`."""
        n = 160
        cut = lambda v: v[np.linspace(0, len(v) - 1, n).astype(int)]
        self.sheets.append((*map(cut, one), *map(cut, two), drag, dies, tone, self.rng.uniform(0, F, 2)))


def _first_sheets(b):
    """The strong threads: rims of the first sheets, nearly straight from node to node, some right through the base."""
    rng, base, at, off, u = b.rng, b.base, b.at, b.off, b.rng.uniform
    root = lambda wide=26, high=26: base + [u(-wide, wide), u(-high, 6)]
    lasting = []
    for a, c, far in ((u(120, 144), u(24, 46), u(115, 155, 2)), (u(148, 176), u(4, 34), u(95, 135, 2))):
        bow, away = u(-7, 7, 2), b.side * u(14, 38)
        points = [at(a, far[0]), at(a + bow[0], far[0] * .55), base + [-away, u(-4, 12)],
                  base + [b.side * u(2, 26), u(4, 18)], at(c + bow[1], far[1] * .55), at(c, far[1])]
        lasting.append(b.thread(points, u(.52, .74), u(.05, .5), tears=u(9, 13), stiff=.45)[0])
    for a in (u(166, 186), u(-16, 10), u(18, 160)):
        far = u(85, 135)
        points = [root(), at(a + u(-9, 9), far * .5), at(a, far)]
        lasting.append(b.thread(points, u(.36, .58), u(.1, .9), tears=u(5, 11), life=5, stiff=.3)[0])
    for a in (u(122, 160), u(18, 55), u(60, 120)):       # sheets: two rims that meet in a node, with a whip beyond it
        far, half, drag = u(75, 130), rng.choice([-1, 1]) * u(5, 10), u(.1, .7)
        node, r = at(a, far), u(.38, .60)
        one = b.thread([root(20, 14), at(a + half + u(-2, 4), far * .55), node, node + off(11)], r, drag,
                       tears=u(3.5, 9), life=4, stiff=.45, spread=1.5)
        two = b.thread([root(20, 14), at(a - half + u(-4, 2), far * .55), node], r * u(.7, 1.1), drag,
                       tears=u(3, 7), life=4, stiff=.35, spread=1.5)
        b.sheet(one, two, drag, u(1.6, 3.4), u(.82, 1.))
        lasting += [one[0], two[0]]
    for _ in range(16):                                  # bridges between them, and whips
        p, q = lasting[rng.integers(len(lasting))], lasting[rng.integers(len(lasting))]
        p = p[rng.integers(len(p))]
        d = np.hypot(*(q - p).T)
        near = np.nonzero((d > 14) & (d < 70))[0]
        q = q[rng.choice(near)] if len(near) and rng.random() < .7 else p + off(20)
        b.thread([p, (p + q) / 2 + off(5), q], u(.20, .38), u(.2, .9), tears=u(2.6, 6.5), life=3.5, sway=1, taper=.3, stiff=.4)


def _body(b):
    """Threads and loops that shoot out of the base and fall apart first, and slugs of water in the jets."""
    rng, base, at, off, u = b.rng, b.base, b.at, b.off, b.rng.uniform
    for k in range(34):
        loop = k % 2
        a, far = np.clip(rng.normal(90, 78), -25, 205), 18 + rng.gamma(2.4, 14)
        g = b.pick(1)[0]
        start = at(g[0], u(4, 34) * g[3]) - base + off(3) if rng.random() < .4 else off(1) * [12, 8] + [0, -7]
        points = [base + off(9), at(a + rng.normal(0, 18), far * .5) + off(3), at(a, far)]
        if loop:
            points += [at(a + rng.normal(0, 40), far * .5), base + off(14)]
        r = np.clip(np.exp(rng.normal(np.log(.45), .4)), .2, .75)
        b.thread(points, r, u(0, .6), tears=u(1.4, 4.4), life=u(.5, 1.8), start=start, spread=5, crook=.9, thin=.52,
                 taper=.3, tip=0. if loop else .6, stiff=.2)
    for g in b.pick(26):
        a, far, long = rng.normal(g[0], g[1]), g[3] * u(16, 85), u(14, 44)
        points = [at(a, far - long / 2), at(a + rng.normal(0, 2), far) + off(1.5), at(a, far + long / 2)]
        b.thread(points, u(.25, .75), 2.5, tears=u(.8, 2.), life=u(.4, 1.2), start=off(5), spread=2, crook=1.2, thin=.45,
                 sway=1, taper=1.)


def _torn_sheets(b):
    """Nets of short threads that share nodes, their meshes stretched along the jets; loose pieces; a thread that hangs down."""
    rng, base, at, off, u = b.rng, b.base, b.at, b.off, b.rng.uniform
    n = 95
    g = b.pick(n)
    node = at(rng.normal(g[:, 0], g[:, 1] * 1.4), u(.22, 1, n) * g[:, 3] * 135)
    way = (node - base) / np.maximum(np.hypot(*(node - base).T), 1)[:, None]
    for i in range(n):
        d = node - node[i]
        far = np.hypot(.6 * d @ way[i], 1.5 * d @ [-way[i, 1], way[i, 0]])
        for j in np.argsort(far)[1:4]:
            if far[j] < 24 and (i < j or rng.random() < .3):
                b.thread([node[i], node[i] + d[j] / 2 + off(1 + .14 * far[j]), node[j]], u(.13, .44), 2.5, tears=u(1., 3.2),
                         life=u(1, 5), spread=.8, crook=.8, sway=1.2, thin=.3, taper=.2)
    for g in b.pick(50):
        c, long, turn = at(rng.normal(g[0], g[1] * 1.8), u(.3, 1) * g[3] * 140), u(8, 34), np.radians(rng.normal(0, 24))
        e = (c - base) / max(np.hypot(*(c - base)), 1) * long / 2
        e = np.array([e[0] * np.cos(turn) - e[1] * np.sin(turn), e[0] * np.sin(turn) + e[1] * np.cos(turn)])
        b.thread([c - e, c + off(.08 * long + 1.5), c + e], u(.12, .40), 2.5, tears=u(1., 3.), life=u(1, 5), start=off(3),
                 spread=2, crook=.8, sway=1.2, thin=.3, taper=1.)
    a, far = u(-120, -60), u(78, 100)
    b.thread([base + off(8), at(a + u(-14, 14), far * .5), at(a, far)], u(.12, .16), .6, tears=u(1.6, 2.6), life=1.2,
             crook=.3, spread=1, taper=.2)


def _free_drops(b):
    rng, at, u = b.rng, b.at, b.rng.uniform
    size = lambda n, mid, wide=.5: np.clip(np.exp(rng.normal(np.log(mid), wide, n)), .2, 1.2)
    n = 300                                              # stopped ones in the jets
    g = b.pick(n)
    x = at(rng.normal(g[:, 0], g[:, 1] * 2.4), u(.2, 1.05, n) * g[:, 3] * 145) + rng.normal(0, 5, (n, 2))
    b.add_drops(x, rng.normal(0, 7, (n, 2)), size(n, .38), 2.5, u(.3, 1.2, n), u(1.5, 13, n), .35, u(.4, 1, n))
    n, m = 680, 90                                       # ballistic ones: twins, tight and loose clusters
    g = b.pick(m)
    middle = at(np.where(rng.random(m) < .75, rng.normal(g[:, 0], g[:, 1] * 3), u(-40, 220, m)), rng.rayleigh(66, m))
    x = middle[rng.integers(0, m, n)] + rng.normal(0, 1, (n, 2)) * rng.choice([1.6, 7, 25], (n, 1), p=[.25, .42, .33])
    x[:, 1] += rng.gamma(1.4, 9, n)
    b.add_drops(x, rng.normal(0, 1, (n, 2)) * [11, 8] + [0, -8], size(n, .43), u(.05, .8, n), u(.5, 1.6, n), u(2., 14, n),
                1., u(.25, 1, n))
    n = 520                                              # small ones around the body, soon gone
    x = at(u(-60, 240, n), rng.gamma(2., 21, n))
    b.add_drops(x, rng.normal(0, 1, (n, 2)) * [13, 9] + [0, -8], size(n, .34, .35), u(.1, 1., n), u(.2, 1.2, n),
                rng.gamma(3., .85, n) + .5, 1., u(.15, 1, n))


def _fine_spray(b, n=20000):
    """Drops below a pixel: 60 % in the jets, 30 % in a faint wide fan, the rest soft puffs. Positions, starts, r, life, depth."""
    rng, u = b.rng, b.rng.uniform
    g, kind, fan = b.pick(n), np.arange(n) % 10, u(-48, -8)
    wide, soft = kind < 3, kind == 3
    far = np.where(wide, u(.15, .8, n) * .85, u(.05, 1, n) * g[:, 3]) * 150
    x = b.at(np.where(wide, rng.normal(fan, 17, n), rng.normal(g[:, 0], g[:, 1])), far)
    start = rng.normal(0, 1, (n, 2)) * [9, 7] + [0, -7]
    r = np.where(soft, u(1.2, 3., n), np.exp(rng.normal(np.log(.38), .3, n)))
    life = rng.exponential(.7, n) + np.where(soft, 1.1, .5)
    return x, start, r, life, rng.gamma(1.2, .5, n) * np.where(soft, .055, np.where(wide, .09, 1.))


class _Mist:
    """A bright heart that dissolves from the outside, a dome with a bowl-shaped bottom over it, smoke on one side and a plume below."""

    def __init__(self, b):
        rng, self.b = b.rng, b
        self.rough, self.lumps = self._field(2.5, 40), self._field(1.5, 16)
        self.veil, self.grain = self._field(4, 60, 1., 2.), self._field(16, 110)
        u = rng.uniform
        self.heart = [(*rng.normal(0, [9, 5]), u(9, 14), u(7, 11), u(.6, 1.4)) for _ in range(6)]
        self.smoke = [(u(-34, -10), u(-5, 11), u(17, 28), u(14, 22)) for _ in range(3)]
        self.plume, self.shift, self.lean = u(-6, 16), u(0, F, 2), rng.normal(0, .12)

    def _field(self, lo, hi, ax=1., ay=1.):
        """Smooth noise (unit variance) between lo and hi waves per frame, stretched where ax or ay is above 1."""
        def amp(kx, ky, k):
            h = np.maximum(np.hypot(kx * ax, ky * ay), 1e-6)
            return np.exp(-(lo / h) ** 4 - (h / hi) ** 4) / h
        v = np.real(ifft2(wtl.gaussian_modes(self.b.rng, F, amp)))
        return v / v.std()

    def depth(self, t):
        y, x = np.mgrid[:F, :F] + .5
        x, y, g = (x - self.b.base[0]) * self.b.side, y - self.b.base[1], t / END
        grow, early, late = .45 + .55 * (1 - np.exp(-t / 2.5)), np.exp(-t / 1.2), np.exp(-(t / 6.9) ** 4)
        see = lambda n, i, j: map_coordinates(n, [i + self.shift[0], j + self.shift[1]], order=1, mode="grid-wrap")
        rays = see(self.rough, .2 * np.hypot(x, y + 8), np.arctan2(y + 8, x) / 2 / np.pi * F * 3)
        rough, lumps, grain = (see(n, y / grow, x / grow) for n in (self.rough, self.lumps, self.grain))
        # heart
        wide, high = 1 + .3 * g + 1.2 * np.exp(-t / .9), 1 + .3 * g + .4 * np.exp(-t / 1.1)
        torn = np.exp(.3 * early * rays + (.5 - .05 * early) * rough)
        puff = lambda px, py, sx, sy: np.exp(-.25 * torn * (((x - px) / sx) ** 2 + ((y - py) / sy) ** 2) ** 2)
        d = sum(puff(px * wide - 7, py * high - 21, sx * wide, sy * high) * w for px, py, sx, sy, w in self.heart)
        d = d * 2.1 * np.exp(-(t / 2.1) ** 2)
        # dome and smoke
        dome = lambda x, y, sx, sy, n: np.clip(1 - (x / sx) ** 2 - (y / sy) ** 2 + n, 0, None) ** 1.8
        bowl = y + 24 - 11 * g + .4 * (np.hypot(x + 11, 16) - 16)
        d += dome(x + 11, bowl, 66, 50 - 10 * g, .13 * lumps) * .90 * late * np.clip(1 + .15 * early * rays + .05 * rough, 0, 3)
        uneven = (.15 - .05 * early) * (lumps + rough)
        smoke = sum(dome(x - px * (1 + .2 * g), y - py - 6 * g, sx, sy, uneven) for px, py, sx, sy in self.smoke)
        d += smoke * .26 * late * np.exp(.42 * rough)
        # plume
        plume = np.exp(-((x - self.plume - self.lean * y + 3 * lumps) / (13 + .05 * y)) ** 2)
        plume = plume * np.clip((y + 5) / 24, 0, 1) * np.clip(1.05 - y / (48 + 16 * g), 0, 1)
        d += plume * .55 * (1 - np.exp(-t / .8)) * np.exp(-t / 10) * np.clip(1 + .16 * np.roll(self.veil, int(20 * g), 0), 0, 3)
        return d * np.clip(1 + .14 * grain, 0, 3)


# --------------------------------------------------------------------------- one frame
def _draw_threads(c, b, t):
    for h in b.threads:
        left = np.clip((h["torn"] + .7 - t) / .7, 0, 1)
        if t > h["last"] + 4 or not left.any():
            continue
        jet, first = h["drag"] > 2, t < 1
        blur = .06 if jet and first else .02
        kinks = h["kinks"] * min(t / 2.5, 2.5 / t)
        p, q = (b.place(h["x"], h["start"], h["drag"], t + d) + kinks for d in (-blur, blur))
        most = 1.9 if jet else min(3.4 / (1 + .2 * t), 1.2 + 1.6 * t)
        r = np.minimum(h["r"] * (END / t) ** h["thin"], most) * left ** .5
        m, g = q - p, _tangent(p)
        across = np.abs(m[:, 0] * g[:, 1] - m[:, 1] * g[:, 0])
        opacity = np.minimum(1, 2.4 * r / np.maximum(across, .01)) ** (2 if first else 1) * np.minimum(1, r / .2)
        _capsules(c, p * S, q * S, np.maximum(r, .2) * S, opacity)


def _draw_sheets(c, b, t, noise):
    for x1, s1, x2, s2, drag, dies, tone, o in b.sheets:
        if t < dies + 1.5:
            p, q = b.place(x1, s1, drag, t), b.place(x2, s2, drag, t)
            v = np.linspace(0, 1, 2 + int(np.hypot(*(q - p).T).max() / .7))
            w = noise[((o[0] + v[:, None] * 40) % F).astype(int), ((o[1] + np.arange(len(p)) * .35) % F).astype(int)]
            w = np.clip(tone + .10 * w, 0, 1) * np.clip(.5 + .8 * w + 1.6 * (dies - t), 0, 1)
            x = p + (q - p) * v[:, None, None]
            _capsules(c, x[:-1].reshape(-1, 2) * S, x[1:].reshape(-1, 2) * S, np.full(w[1:].size, .5 * S), w[1:].ravel())


def _draw_drops(c, b, t):
    for x, start, r, drag, born, life, opacity, drift, fall in b.drops:
        age = t - born
        r = r * np.clip(age / .5, 0, 1) * np.clip((life - age) / np.minimum(1.5, life), 0, 1) ** .5
        live = r > .12
        if live.any():
            moved = drift * np.maximum(age, 0)[:, None]
            p, q = ((b.place(x, start, drag, t + d, fall) + moved)[live] for d in (-.045, .045))
            r = r[live]
            o = np.minimum(1, 2.6 * r / np.maximum(np.hypot(*(q - p).T), .01)) * np.maximum(opacity[live], np.clip(r - .2, 0, 1))
            _capsules(c, p * S, q * S, np.maximum(r, .3) * S, o * np.minimum(1, (r / .3) ** 2))


def _spray_depth(b, spray, t):
    live = spray[3] > t
    x, start, r, life, dense = (v[live] for v in spray)
    p, q = (b.place(x, start, 3.8, t + d, .35) for d in (-.06, .06))
    r = r * np.clip((life - t) / .8, 0, 1)
    c = np.zeros((F * 2, F * 2))
    _streaks(c, p * 2, q * 2, np.maximum(r, .35) * 2, dense * r / .42 * np.minimum(1, 1.6 / np.maximum(np.hypot(*(q - p).T), .1)))
    return wtl.box_down(c, 2)


# --------------------------------------------------------------------------- normals
# slope of the surface per unit step of alpha between neighbouring pixels, by frequency (cycles per pixel)
FREQ = np.array([.0013, .0028, .0057, .0098, .0139, .0196, .0277, .040, .0592, .0837, .1183, .1673, .2366, .3347, .5329])
GAIN = np.array([12.81, 12.64, 12.18, 11.45, 10.42, 8.98, 7.80, 6.43, 5.28, 4.22, 3.42, 2.70, 2.46, 2.58, 2.58])


def normal_from_alpha(a):
    """Unit normal of alpha seen as a height at every scale: RG = 1/2 + n/2, B = n_z itself."""
    wx, wy = 2 * np.pi * fftfreq(a.shape[1])[None], 2 * np.pi * fftfreq(a.shape[0])[:, None]
    f = fft2(a) * np.interp(np.log(np.maximum(np.hypot(wx, wy) / 2 / np.pi, 1e-6)), np.log(FREQ), GAIN)
    sx, sy = np.real(ifft2((1 - np.exp(-1j * wx)) * f)), np.real(ifft2((1 - np.exp(-1j * wy)) * f))
    q = 1 / np.sqrt(1 + sx * sx + sy * sy)
    return np.stack([.5 - .5 * sx * q, .5 - .5 * sy * q, q], -1)


# --------------------------------------------------------------------------- the map
def splash_flipbook(seed=115):
    """Normal (RGB) and alpha of the eight frames, row by row: an array (512, 1024, 4) in 0..1."""
    b = _Burst(np.random.default_rng(seed))
    _first_sheets(b)
    _body(b)
    _torn_sheets(b)
    _free_drops(b)
    spray, mist = _fine_spray(b), _Mist(b)
    y, x = np.mgrid[:F, :F] + .5
    inside = np.clip(np.minimum(np.minimum(x, F - x), np.minimum(y, F - y)) / 5 - .2, 0, 1)   # nothing touches the next frame
    out = np.zeros((2 * F, 4 * F))
    for k in range(8):
        t, c = k + .5, np.zeros((F * S, F * S))
        _draw_threads(c, b, t)
        _draw_sheets(c, b, t, mist.rough)
        _draw_drops(c, b, t)
        alpha = 1 - (1 - wtl.box_down(c, S)) * np.exp(-_spray_depth(b, spray, t) - mist.depth(t))
        out[k // 4 * F:(k // 4 + 1) * F, k % 4 * F:(k % 4 + 1) * F] = alpha * inside
    return np.clip(np.dstack([normal_from_alpha(out), out]), 0, 1)
