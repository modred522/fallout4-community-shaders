# SPDX-License-Identifier: GPL-3.0-or-later
"""Seamless textures from photographs: patches are laid on a torus, cut along the cheapest seam (graph-cut textures,
Kwatra et al. 2003) and joined in the gradient domain, so neither seams nor brightness steps remain.
"""
from __future__ import annotations

import cv2
import numpy as np
from numpy.fft import fft2, ifft2
from scipy.sparse import coo_matrix
from scipy.sparse.csgraph import breadth_first_order, maximum_flow

import wtl


def _min_cut(cost, old, new):
    """Boolean map of the pixels that take the new patch; `old` / `new` are the pixels whose side is fixed."""
    h, w = cost.shape
    n = h * w
    idx = np.arange(n).reshape(h, w)
    c = np.minimum(cost * 400, 60000).astype(np.int64) + 1
    a = np.concatenate([idx[:, :-1].ravel(), idx[:-1].ravel()])
    b = np.concatenate([idx[:, 1:].ravel(), idx[1:].ravel()])
    v = np.concatenate([(c[:, :-1] + c[:, 1:]).ravel(), (c[:-1] + c[1:]).ravel()])
    o, m = idx[old], idx[new & ~old]
    big = 2_000_000
    s, t = n, n + 1
    rows = np.concatenate([a, b, np.full(o.size, s), m])
    cols = np.concatenate([b, a, o, np.full(m.size, t)])
    vals = np.concatenate([v, v, np.full(o.size, big), np.full(m.size, big)]).astype(np.int32)
    g = coo_matrix((vals, (rows, cols)), (n + 2, n + 2)).tocsr()
    r = g - maximum_flow(g, s, t).flow
    r.data = np.maximum(r.data, 0)
    r.eliminate_zeros()
    side = np.ones(n + 2, bool)
    side[breadth_first_order(r, s, return_predecessors=False)] = False
    return side[:n].reshape(h, w)


def _turn(a, code):
    a = np.rot90(a, code & 3)
    return a[:, ::-1] if code & 4 else a


class Quilt:
    """Torus of size n filled with patches of the given photographs (2-D arrays in the same tone range)."""

    def __init__(self, photos, n, patch, rng, reduce=4, turns=tuple(range(8)), reuse=.15, weights=None, flaws=None, avoid=0., guide=None, follow=0.):
        """flaws = maps (1/16 size) of the places a patch should not take, guide = n x n map of the broad brightness to follow."""
        self.flaws, self.avoid, self.guide, self.follow = flaws, avoid, guide, follow
        self.photos = [np.ascontiguousarray(p.astype(np.float32)) for p in photos]
        self.used = [np.zeros((p.shape[0] // 16 + 1, p.shape[1] // 16 + 1), np.float32) for p in photos]
        self.n, self.p, self.rng, self.r, self.turns, self.reuse = n, patch, rng, reduce, turns, reuse
        self.weights = np.asarray(weights if weights is not None else [p.size for p in photos], float)
        self.weights /= self.weights.sum()
        self.value = np.zeros((n, n), np.float32)
        self.gx = np.zeros((n, n), np.float32)
        self.gy = np.zeros((n, n), np.float32)
        self.full = np.zeros((n, n), bool)
        self.seam = np.zeros((n, n), np.float32)

    def _pick(self):
        i = self.rng.choice(len(self.photos), p=self.weights)
        h, w = self.photos[i].shape
        q = self.p + 1
        return i, int(self.rng.integers(0, h - q + 1)), int(self.rng.integers(0, w - q + 1)), int(self.rng.choice(self.turns))

    def _cut(self, c):
        i, y, x, t = c
        q = self.p + 1
        return _turn(self.photos[i][y:y + q, x:x + q], t)

    def _usage(self, c):
        i, y, x, _ = c
        w = np.s_[y // 16:(y + self.p) // 16, x // 16:(x + self.p) // 16]
        return self.reuse * self.used[i][w].mean() + (self.avoid * self.flaws[i][w].mean() if self.flaws else 0)

    def place(self, cy, cx, tries, core=.22, accept=None):
        """Put the best of `tries` random patches with its middle at (cy, cx)."""
        n, p, r = self.n, self.p, self.r
        yy, xx = (np.arange(p) + cy - p // 2) % n, (np.arange(p) + cx - p // 2) % n
        ix = np.ix_(yy, xx)
        old, full = self.value[ix], self.full[ix]
        small = lambda a: cv2.resize(a.astype(np.float32), (p // r, p // r), interpolation=cv2.INTER_AREA)
        so, sf = small(old), small(full) > .5
        g = np.abs(np.linspace(-1, 1, p // r))
        rad = np.hypot(*np.meshgrid(g, g))
        ring = sf & (rad > core * 1.5)
        broad = lambda a: cv2.GaussianBlur(a, (0, 0), 40 / r)
        aim = broad(small(self.guide[ix])) if self.guide is not None else None
        best = None
        for _ in range(tries):
            c = self._pick()
            s = small(self._cut(c)[:p, :p])
            e = (np.abs(s - so)[ring].mean() if ring.any() else 0) + self._usage(c)
            if aim is not None:
                e += self.follow * np.abs(broad(s) - aim).mean()
            if best is None or e < best[0]:
                best = (e, c, s)
        _, c, s = best
        d = np.abs(s - so)
        gs = np.abs(cv2.Sobel(so, cv2.CV_32F, 1, 0)) + np.abs(cv2.Sobel(so, cv2.CV_32F, 0, 1)) + np.abs(cv2.Sobel(s, cv2.CV_32F, 1, 0)) + np.abs(cv2.Sobel(s, cv2.CV_32F, 0, 1))
        cost = d / (1 + 1.5 * gs)                        # seams like to run along existing edges
        edge = np.zeros_like(sf)
        edge[[0, -1]] = True
        edge[:, [0, -1]] = True
        new = (rad < core) | ~sf
        take = _min_cut(cost, edge & sf, new)
        m = cv2.resize(take.astype(np.float32), (p, p), interpolation=cv2.INTER_LINEAR) > .5
        m |= ~full
        b = self._cut(c)
        for store, val in ((self.value, b[:p, :p]), (self.gx, b[:p, 1:] - b[:p, :-1]), (self.gy, b[1:, :p] - b[:-1, :p])):
            a = store[ix]
            a[m] = val[m]
            store[ix] = a
        f = self.full[ix]
        f[m] = True
        self.full[ix] = f
        i, y, x, _ = c
        self.used[i][y // 16:(y + p) // 16, x // 16:(x + p) // 16] += m.mean()
        line = cv2.dilate(m.astype(np.uint8), np.ones((3, 3))) - cv2.erode(m.astype(np.uint8), np.ones((3, 3)))
        sm = self.seam[ix]
        sm[m] = 0
        sm = np.maximum(sm, line * cv2.resize(d, (p, p)))
        self.seam[ix] = sm

    def fill(self, step, tries=24, repair=0):
        k = int(np.ceil(self.n / step))
        for i in range(k):
            for j in range(k):
                y, x = (i + .5 * (j % 2)) * self.n / k, j * self.n / k
                self.place(int(y + self.rng.integers(-step // 8, step // 8 + 1)), int(x + self.rng.integers(-step // 8, step // 8 + 1)), tries)
        while not self.full.all():
            y, x = np.argwhere(~self.full)[self.rng.integers((~self.full).sum())]
            self.place(int(y), int(x), tries)
        for _ in range(repair):                          # cover the worst seams with new patches
            s = cv2.GaussianBlur(np.pad(self.seam, 64, mode="wrap"), (0, 0), 20)[64:-64, 64:-64]
            y, x = np.unravel_index(np.argmax(s), s.shape)
            self.place(int(y), int(x), tries)
        return self

    def solve(self, hold=2e-4):
        """Image whose gradients are those of the patches; `hold` keeps the broad brightness of the patches."""
        n = self.n
        w = 2 * np.pi * np.fft.fftfreq(n)
        dx, dy = (np.exp(1j * w) - 1)[None, :], (np.exp(1j * w) - 1)[:, None]
        v = self.value if self.guide is None else self.value + self.guide - wtl.lowpass(self.value, 60)
        num = hold * fft2(v) + np.conj(dx) * fft2(self.gx) + np.conj(dy) * fft2(self.gy)
        return np.real(ifft2(num / (hold + np.abs(dx) ** 2 + np.abs(dy) ** 2)))


def load_grey(path, scale, box=None):
    """Photograph as sRGB luma 0..1, optionally cropped to box = (x0, y0, x1, y1) in fractions, resized with an area filter."""
    a = cv2.imdecode(np.fromfile(str(path), np.uint8), cv2.IMREAD_GRAYSCALE).astype(np.float32) / 255
    h, w = a.shape
    if box:
        a = a[int(box[1] * h):int(box[3] * h), int(box[0] * w):int(box[2] * w)]
    return cv2.resize(a, None, fx=scale, fy=scale, interpolation=cv2.INTER_AREA)


def remove_glints(a, radius=2, keep=.10):
    """Sun glints on water are tiny bright dots: cut whatever stands more than `keep` above its opening."""
    k = cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (2 * radius + 1,) * 2)
    o = cv2.GaussianBlur(cv2.morphologyEx(a, cv2.MORPH_OPEN, k), (0, 0), .7)
    return np.minimum(a, o + keep)


def even_light(a, sigma, strength=1.0):
    """Flatten slow changes of brightness and contrast across a photograph (sigma in pixels)."""
    f = max(1, int(sigma / 12))                          # the slow part needs no resolution: work on a small copy
    h, w = a.shape
    size = (max(8, w // f), max(8, h // f))

    def slow(z):
        z = cv2.GaussianBlur(cv2.resize(z, size, interpolation=cv2.INTER_AREA), (0, 0), sigma / f, borderType=cv2.BORDER_REFLECT_101)
        return cv2.resize(z, (w, h), interpolation=cv2.INTER_CUBIC)

    m = slow(a)
    s = np.sqrt(np.maximum(slow((a - m) ** 2), 1e-6))
    mean, std = a.mean(), a.std()
    return a + strength * ((a - m) / np.maximum(s, .25 * std) * std + mean - a)


def texture_strength(a, fine=6, around=24):
    """Mean brightness and RMS of the fine detail around every pixel."""
    b = lambda z, s: cv2.GaussianBlur(z.astype(np.float32), (0, 0), s)
    return b(a, around), np.sqrt(b((a - b(a, fine)) ** 2, around))


def even_texture(a, bright, strength, amount=.8, most=2.4, fine=6):
    """Give the detail the strength it should have at its brightness (`strength` at the brightness values `bright`)."""
    m, t = texture_strength(a, fine)
    g = np.clip(np.interp(m, bright, strength) / np.maximum(t, 1e-3), .5, most) ** amount
    low = cv2.GaussianBlur(a.astype(np.float32), (0, 0), fine)
    return low + g * (a - low)


# --------------------------------------------------------------------------- contrast per scale
FREQ = 2.0 ** np.arange(-9, -0.99, .5)                   # band edges, cycles per pixel
FREQ_C = np.sqrt(FREQ[:-1] * FREQ[1:])


def band_contrast(a, window=1024, periodic=False):
    """RMS contrast of an image in half-octave frequency bands (Welch estimate, or exact for a tile)."""
    if periodic:
        blocks, n, m, w = [a], a.shape[0], a.shape[1], 1.0
    else:
        n, m = min(window, a.shape[0]), min(window, a.shape[1])
        w = np.hanning(n)[:, None] * np.hanning(m)[None]
        w = w / np.sqrt((w ** 2).mean())
        ys, xs = np.unique(np.linspace(0, a.shape[0] - n, 3).astype(int)), np.unique(np.linspace(0, a.shape[1] - m, 3).astype(int))
        blocks = [a[y:y + n, x:x + m] for y in ys for x in xs]
    f = np.hypot(np.fft.fftfreq(n)[:, None], np.fft.fftfreq(m)[None])
    i = np.digitize(f, FREQ)
    p = sum(np.bincount(i.ravel(), (np.abs(fft2((b - b.mean()) * w)) ** 2).ravel(), len(FREQ) + 1) for b in blocks)
    return np.sqrt(p[1:len(FREQ)] / len(blocks)) / (n * m)


def to_contrast(a, target, lo=.25, hi=4.0, periodic=False):
    """Filter an image so that its contrast in every band becomes `target`."""
    g = np.clip(np.asarray(target) / np.maximum(band_contrast(a, periodic=periodic), 1e-9), lo, hi)
    g = np.convolve(np.pad(np.log(g), 1, mode="edge"), [.25, .5, .25], "valid")
    b = a if periodic else np.block([[a, a[:, ::-1]], [a[::-1], a[::-1, ::-1]]])
    f = np.hypot(np.fft.fftfreq(b.shape[0])[:, None], np.fft.fftfreq(b.shape[1])[None])
    h = np.exp(np.interp(np.log(np.maximum(f, 1e-6)), np.log(FREQ_C), g))
    m = b.mean()
    return (np.real(ifft2(fft2(b - m) * h)) + m)[:a.shape[0], :a.shape[1]]
