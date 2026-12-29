# SPDX-License-Identifier: GPL-3.0-or-later
"""WaterRiverFoamNSH, made from CC0 photographs (see SOURCES.md; set WATER_CC0_PHOTOS or place in sources_cc0/).

Each photograph is brought to one scale, freed of sun glints and uneven light, normalized to the target
per-band contrast and tone curve, and stitched on a periodic torus. Relief normals are derived from the
resulting foam height field via a multi-band gradient filter.
"""
from __future__ import annotations

import os
from pathlib import Path

import cv2
import numpy as np
from numba import njit
from numpy.fft import fft2, ifft2
from scipy.spatial import cKDTree

import quilt
import wtl

PHOTOS = Path(os.environ["WATER_CC0_PHOTOS"]) if "WATER_CC0_PHOTOS" in os.environ else (Path(__file__).resolve().parent / "sources_cc0")
PROB = [0, .01, .05, .1, .2, .35, .5, .65, .8, .9, .95, .99, .999, 1]

RIVER_TONE = [0, .0353, .1373, .2157, .3647, .5176, .6275, .7098, .7843, .8431, .8824, .9412, .9961, 1]
# strength of the fine detail at a given brightness: the dark parts carry a net of foam too
RIVER_BRIGHT = [.1, .175, .25, .325, .4, .475, .55, .625, .7, .775, .85]
RIVER_DETAIL = [.0876, .0877, .0921, .0959, .0984, .094, .0846, .0744, .062, .0499, .0382]
# broad light and dark areas: RMS by wavenumber 1, 2, 3 ... of the tile, and their tone distribution
RIVER_BROAD = [.055, .068, .064, .064, .054, .043, .040, .040, .036, .031, .029, .026, .025, .023, .021, .020]
RIVER_BROAD_TONE = [.171, .241, .351, .407, .463, .53, .59, .644, .694, .744, .779, .81, .819, .825]
RIVER_CONTRAST = [.08839, .06177, .06603, .05434, .05531, .05318, .05309, .05314, .04837, .0438, .03746, .03099, .0239, .01621, .008, .00264]
#               file                      scale  crop (x0, y0, x1, y1)  share  glint radius, height
RIVER_PHOTOS = [("rawpixel_6029985", 1.4, (0, 0, .93, 1), 1.3, 2, .10),
                ("stocksnap_GNFPPHLJYC", 1.4, None, 1.3, 2, .10),
                ("rawpixel_6029985", 1.9, (0, 0, .93, 1), .7, 2, .10),
                ("stocksnap_GNFPPHLJYC", 1.85, None, .7, 2, .10),
                ("rawpixel_5950285", 1.5, (0, .30, 1, 1), 1.1, 2, .10),
                ("neonbrand_whitewater", .34, (0, .12, .60, 1), .6, 2, .10)]


def prepare(photos, tone, contrast, light, strength, boost):
    """Photographs as grey maps with the tones, contrast and detail wanted, and maps of the places that stay too smooth."""
    out, flaws = [], []
    for name, scale, crop, _, radius, keep in photos:
        a = quilt.load_grey(PHOTOS / f"{name}.jpg", scale, crop)
        a = quilt.even_light(quilt.remove_glints(a, radius, keep), light, strength)
        for _ in range(2):
            a = quilt.to_contrast(wtl.match_quantiles(a, PROB, tone), contrast, .25, boost)
        a = wtl.match_quantiles(a, PROB, tone)
        m, t = quilt.texture_strength(a)
        flaw = np.clip(1.6 - 2 * t / np.interp(m, RIVER_BRIGHT, RIVER_DETAIL), 0, 1)
        flaws.append(cv2.resize(flaw.astype(np.float32), (a.shape[1] // 16 + 1, a.shape[0] // 16 + 1), interpolation=cv2.INTER_AREA))
        a = quilt.even_texture(a, RIVER_BRIGHT, RIVER_DETAIL)
        out.append(wtl.match_quantiles(a, PROB, tone).astype(np.float32))
    return out, flaws


def broad_light(rng, n):
    """Random map of the broad light and dark areas."""
    k0 = np.arange(1, len(RIVER_BROAD) + 1)

    def amp(kx, ky, k):
        a = np.interp(np.log(np.maximum(k, 1e-3)), np.log(k0), np.array(RIVER_BROAD) / np.sqrt(2 * np.pi * k0))
        return a * np.exp(-(k / 14) ** 4)

    return wtl.match_quantiles(np.real(ifft2(wtl.gaussian_modes(rng, n, amp))), PROB, RIVER_BROAD_TONE)


@njit
def _pits(P, x, y, r, d):
    """Small round pits (centre, radius, depth) with a bright rim towards the light, on a periodic map."""
    n = P.shape[0]
    for c in range(len(x)):
        k = int(r[c] * 1.9 + 2)
        for i in range(int(y[c]) - k, int(y[c]) + k + 1):
            for j in range(int(x[c]) - k, int(x[c]) + k + 1):
                u, v = j + .5 - x[c], i + .5 - y[c]
                q = np.sqrt(u * u + v * v) / r[c]
                if q < 1.9:
                    rim = np.exp(-((q - 1.25) / .28) ** 2) * (.5 + .5 * (v - .6 * u) / (r[c] * max(q, .2)))
                    P[i % n, j % n] += d[c] * (.45 * rim - np.exp(-(q / .82) ** 4))


def _bands(rng, n):
    """band(lo, hi): noise of unit strength with lo..hi waves per tile."""
    def band(lo, hi):
        a = np.real(ifft2(wtl.gaussian_modes(rng, n, lambda kx, ky, k: np.exp(-(lo / np.maximum(k, 1e-6)) ** 4 - (k / hi) ** 4))))
        return a / a.std()
    return band


def bubbles(foam, rng, number=260000, sizes=(1.0, 4.6, 2.9), depth=.074):
    """Burst bubbles on the thick foam: little pits, crowded in some places and rare in others."""
    n = foam.shape[0]
    band = _bands(rng, n)
    thick = np.clip((wtl.lowpass(foam, 3.) - .50) / .16, 0, 1) * np.clip(1.5 - np.abs(foam - wtl.lowpass(foam, 6.)) / .10, 0, 1)
    crowd = thick * (np.clip(.45 + .40 * band(6, 22) + .25 * band(20, 60), 0, None) + .12)
    g = rng.choice(n * n, number, p=(crowd / crowd.sum()).ravel())
    r0, r1, p = sizes
    r = r0 * (1 - rng.random(number) * (1 - (r0 / r1) ** p)) ** (-1 / p)
    out = np.zeros((n, n))
    _pits(out, g % n + rng.random(number), g // n + rng.random(number), r, depth * rng.uniform(.3, 1.3, number) * np.clip(r / 2., .5, 1.5))
    return np.clip(out, -.30, .08)


def lace(foam, rng, cells=((21, .17, 2.3), (10, .12, 1.6)), dots=3500):
    """Thin threads and crumbs of foam on the dark water: walls between uneven cells, drawn only here and there."""
    n = foam.shape[0]
    band = _bands(rng, n)
    dark = np.clip((.50 - wtl.lowpass(foam, 7.)) / .22, 0, 1)
    y, x = np.mgrid[:n, :n] + .5
    x, y = x + 6 * band(12, 50) + 2 * band(60, 200), y + 6 * band(12, 50) + 2 * band(60, 200)
    out = np.zeros((n, n))
    for size, height, width in cells:
        q = rng.random((int((n / size) ** 2), 2)) * n
        d, _ = cKDTree(q, boxsize=n).query(np.stack([x % n, y % n], -1), k=2, workers=-1)
        gap = d[..., 1] - d[..., 0]
        w = width * np.exp(.45 * band(30, 160))
        out += height * np.exp(-(gap / w) ** 1.3) * np.clip(.15 + .75 * band(10, 60) + .5 * band(60, 250), 0, 1.6)
    g = rng.choice(n * n, dots, p=(lambda c: (c / c.sum()).ravel())(dark * np.clip(.1 + band(8, 60), 0, None) ** 1.5 + 1e-9))
    r = 1.0 * (1 - rng.random(dots) * (1 - (1.0 / 3.2) ** 2.5)) ** (-1 / 2.5)
    crumbs = np.zeros((n, n))
    _pits(crumbs, g % n + rng.random(dots), g // n + rng.random(dots), r, -rng.uniform(.05, .22, dots))
    return dark * (out - wtl.lowpass(out, 12.) + np.clip(crumbs, 0, .3) + .012 * band(150, 600))


def relief(foam, rng, height=.040):
    """Lumps of the thick foam, lit from the upper left."""
    n = foam.shape[0]
    band = _bands(rng, n)
    h = band(14, 45) + .30 * np.abs(band(30, 90)) + .16 * band(80, 200)
    s = np.roll(h, -2, (0, 1)) - np.roll(h, 2, (0, 1))
    thick = np.clip((wtl.lowpass(foam, 6.) - .48) / .18, 0, 1)
    return height * thick * np.tanh(s / s.std() * .7) * np.clip(.8 + .4 * band(5, 20), 0, 1.6)


def finish(a, tone, contrast, broad_tone, rng):
    """Add what the photographs are too coarse to show, then set the tones and the contrast of every scale."""
    a = wtl.match_quantiles(a, PROB, tone)
    for _ in range(2):                                   # no burnt-out or empty areas
        low = wtl.lowpass(a, 60)
        a = wtl.match_quantiles(a + wtl.match_quantiles(low, PROB, broad_tone) - low, PROB, tone)
    a = a + bubbles(a, rng) + lace(a, rng) + relief(a, rng)
    for _ in range(2):
        a = quilt.to_contrast(wtl.match_quantiles(a, PROB, tone), contrast, .6, 1.7, periodic=True)
    return np.clip(wtl.match_quantiles(a, PROB, tone), 0, 1)


def assemble(prepared, photos, n, patch, step, seed, tries, repair, reuse, reduce, avoid, follow):
    rng = np.random.default_rng(seed)
    q = quilt.Quilt(prepared[0], n, patch, rng, weights=[p[3] for p in photos], reuse=reuse, reduce=reduce,
                    flaws=prepared[1], avoid=avoid, guide=broad_light(rng, n).astype(np.float32), follow=follow)
    return q.fill(step, tries, repair).solve(), q


def river_foam(seed=302, prepared=None):
    p = prepared or prepare(RIVER_PHOTOS, RIVER_TONE, RIVER_CONTRAST, 300, .6, 2.5)
    a, q = assemble(p, RIVER_PHOTOS, 2048, 520, 341, seed, 60, 20, .45, 4, .5, .8)
    return finish(a, RIVER_TONE, RIVER_CONTRAST, RIVER_BROAD_TONE, np.random.default_rng(seed + 1000)), q


# slope of the surface (pixels per pixel) per unit slope of the foam value, by wavenumber of the 2048 px tile
NSH_K = np.sqrt(np.array([1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768]) *
                np.array([2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1025]))
NSH_GAIN = [222.7, 218.4, 207.0, 195.3, 167.6, 132.6, 92.2, 63.8, 45.7, 31.7, 22.5, 15.3, 10.6, 7.06, 4.80, 3.11, 2.10, 1.34, .20]


def river_foam_nsh(foam):
    """RG = unit normal of the foam seen as a height at every scale, B = blurred foam, A = foam."""
    n = foam.shape[0]
    kx, ky, k = wtl.kgrid(n)
    f = fft2(foam) * np.interp(np.log(k), np.log(NSH_K), NSH_GAIN) * 2 * np.pi / n
    sx, sy = np.real(ifft2(1j * kx * f)), np.real(ifft2(1j * ky * f))
    q = .5 / np.sqrt(1 + sx * sx + sy * sy)
    return np.clip(np.stack([.4983 - sx * q, .4987 - sy * q, wtl.lowpass(foam, 5.0), foam], -1), 0, 1)
