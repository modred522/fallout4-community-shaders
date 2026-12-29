# SPDX-License-Identifier: GPL-3.0-or-later
"""WaterDetailNormals slices 0 and 1 (1024^2 RG8 normals) and WaterRiverDetailWave (512^2 RGBA8).

Procedural periodic wave-normal and river-detail generators using the spectral and tone constants below.

Slice 0   six wave layers, each one the inviscid (Hopf-Lax) limit of a Gaussian sea: round bowls that meet in sharp
          crests. Every finer layer rides on the coarser ones, so ripples bunch up along the big crests.
Slice 1   one Gaussian sea with long crests along x, points pushed towards the crests (Tessendorf choppy waves).
River     A = crests of one surface of round bowls at several moments (long waves persist, short ones do not), as in
          the foam accumulation of an ocean simulation; height = the long waves plus ripples on the same crests.
"""
from __future__ import annotations

import numpy as np
from numpy.fft import fft2, ifft2
from scipy.ndimage import map_coordinates
from scipy.optimize import nnls

import wtl

TAU = 2 * np.pi


def _unit(a):
    return (a - a.mean()) / a.std()


def _bands(p, k, edges):
    """Sum of p over the wavenumber bands given by edges."""
    i = np.digitize(k, edges)
    return np.bincount(i.ravel(), p.ravel(), len(edges) + 1)[1:len(edges)]


def slopes(h):
    return (np.roll(h, -1, 1) - np.roll(h, 1, 1)) / 2, (np.roll(h, -1, 0) - np.roll(h, 1, 0)) / 2


def normal_rg(h, limit=1.0):
    """x and y of the normal of height h (pixels), stored as 0.5 + 0.5 n; downhill is positive.

    limit = 1 gives the unit normal, 0 the bare slopes.
    """
    sx, sy = slopes(h)
    q = .5 / np.sqrt(1 + limit * (sx * sx + sy * sy))
    return np.stack([.5 - sx * q, .5 - sy * q], -1)


# --------------------------------------------------------------------------- slice 0
S0_EDGES = np.array([1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256])
S0_SLOPE_ENERGY = np.array([2.121e-4, 5.404e-4, 1.36e-3, 5.166e-3, 4.743e-3, 8.615e-3, 7.413e-3, 1.153e-2,
                            7.43e-3, 9.12e-3, 6.756e-3, 6.454e-3, 1.885e-3, 7.263e-4, 4.611e-5])
S0_WEIGHT = np.array([1, 1, 1, 1, 1, 1, 1, 1, 1.5, 2.5, 3, 3, 2, 1, 1])
#                 centre  development  blur   ride      (waves per tile, -, px, -)
S0_LAYERS = [(2.6, 1.35, 1.0, .12), (5, 1.55, 1.0, .12), (10, 1.35, 1.1, .10),
             (20, 1.40, 1.2, .10), (38, 1.80, 1.2, .08), (80, 6.0, 1.1, 0)]


def detail_s0(seed=44, n=1024, asymmetry=.92):
    rng = np.random.default_rng(seed)
    kx, ky, k = wtl.kgrid(n)
    w = TAU / n
    y, x = np.mgrid[0:n, 0:n].astype(float)
    qx, qy, parts, first = x.copy(), y.copy(), [], None
    for i, (centre, dev, blur, ride) in enumerate(S0_LAYERS):
        h = np.real(ifft2(wtl.gaussian_modes(rng, n, lambda a, b, q: np.exp(-.5 * (np.log2(q / centre) / .5) ** 2) / q)))
        curv = (TAU * centre / n) ** 2 / dev
        z = wtl.parabolic_min(h / h.std(), curv, int(min(480, 3 * n / centre + 8)))
        curv /= z.std()
        z = _unit(z)
        if i:
            z = map_coordinates(z, [qy % n, qx % n], order=3, mode="grid-wrap")
        z = wtl.lowpass(z, blur)
        if i == 0:
            first = z
        elif i == 1:                                     # a few of the longest crests stand out
            parts.append(_unit(np.exp(asymmetry * _unit(_unit(first) + .75 * _unit(z)))))
        else:
            parts.append(z)
        f = fft2(z) * np.exp(-.5 * (w * k * .06 * n / centre) ** 2)
        qx -= ride * np.real(ifft2(1j * kx * w * f)) / curv
        qy -= ride * np.real(ifft2(1j * ky * w * f)) / curv
    e = np.array([_bands(np.abs(fft2(z)) ** 2 * k ** 2, k, S0_EDGES) for z in parts]).T / n ** 4 * w ** 2
    g = S0_WEIGHT / S0_SLOPE_ENERGY
    amp, _ = nnls((e * g[:, None])[1:13], (S0_SLOPE_ENERGY * g)[1:13])
    return sum(np.sqrt(a) * z for a, z in zip(amp, parts))


# --------------------------------------------------------------------------- slice 1
S1_KY = np.array([.5, 1.4, 2.5, 3.5, 5, 7, 10, 14, 20, 28, 40, 56, 80, 140])
S1_ENERGY = np.array([.02, .0702, .1537, .3615, .357, .382, .298, .177, .0893, .0274, .00223, .00034, 2.6e-5, 1e-8])
S1_EDGES = np.array([0, 1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64])


def detail_s1(seed=5, n=1024, chop=1.05, blur=1.5, rounds=4):
    rng = np.random.default_rng(seed)
    kx, ky, _ = wtl.kgrid(n)
    ay = np.abs(ky)
    noise = fft2(rng.standard_normal((n, n))) * n / np.sqrt(2)
    spread = np.sqrt(1.2 ** 2 + (ay / 6.4) ** 2)            # rms kx of the waves with wavenumber ky
    shape = np.exp(-kx ** 2 / (4 * spread ** 2)) * np.exp(-.5 * (ay / 30) ** 4) * (ay < 200)
    row = np.digitize(np.broadcast_to(ay, (n, n)), S1_EDGES)
    gain = np.ones(len(S1_KY))
    for i in range(rounds + 1):
        line = np.exp(np.interp(np.log(np.maximum(ay, .5)), np.log(S1_KY), np.log(S1_ENERGY * gain)))
        m = noise * np.sqrt(line / (spread * np.sqrt(TAU))) * shape
        m[0, 0] = 0
        m[n // 2] = 0
        m[:, n // 2] = 0
        z, _, _ = wtl.Choppy(m, n, chop, n).surface(1)
        z = wtl.lowpass(z.astype(float) - z.mean(), blur)
        got = np.bincount(row.ravel(), (np.abs(fft2(z)) ** 2).ravel(), len(S1_EDGES) + 1)[1:11] / n ** 4 / np.diff(S1_EDGES)[:10]
        if i < rounds:
            gain[:10] *= np.clip(S1_ENERGY[:10] / got, .4, 2.5)
    return z


# --------------------------------------------------------------------------- river detail wave
RV_EDGES = np.array([1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 8, 10, 12.5, 16, 20, 25, 32, 40, 50, 64, 80, 100])
RV_ENERGY = np.array([.0176, .0377, .225, .0909, .238, .103, .12, .0697, .0398, .027, .0154, .00944, .00352, .00157, 6.18e-4, 1.36e-4, 2.78e-5])
RV_PROB = [0, .29, .3, .4, .5, .6, .7, .8, .85, .9, .94, .97, .985, .993, .997, .999, .9997, 1]
RV_INK = [0, 0, .0039, .0314, .0706, .1059, .1529, .2078, .2471, .2941, .3529, .4275, .498, .5686, .6431, .7294, .8275, 1.0]


def crest_web(rng, n, slope, longest, shortest, moments, persist, bowl=1.25, stay=1.0, dip=0.0, boost=0.0, shifts=()):
    """Ink left by the crests of a sea of round bowls seen at several moments, and the mean height.

    Every moment is the Hopf-Lax limit of a Gaussian sea: bowls no tighter than `bowl` times the rms curvature that
    meet in sharp crests, a connected web with three-way junctions. The ink is the downward curvature, so it marks
    the crests. At every moment the waves longer than n/persist are the same (`stay` = the part of them that lasts)
    and the shorter ones are new, so the webs run side by side along the lasting crests. `dip` weakens the waves
    around 13 per tile, `boost` strengthens those around 5, which make the big rings, and every moment is distorted
    by smooth shifts (rms in pixels, waves per tile) so that the lines of a bundle keep apart.
    """
    m2 = 2 * n
    _, _, k = wtl.kgrid(n)
    bump = lambda q, at, width: np.exp(-(np.log(q / at) / width) ** 2)
    amp = lambda a, b, q: (q ** -slope * np.exp(-.5 * (longest / q) ** 4 - (q / shortest) ** 2)
                           * (1 - dip * bump(q, 13, .42)) * (1 + boost * bump(q, 5.2, .25)))
    re = lambda f: np.real(ifft2(f))
    yy, xx = np.mgrid[0:m2, 0:m2].astype(np.float32)
    base = wtl.gaussian_modes(rng, n, amp)
    keep = stay * np.exp(-.5 * (k / persist) ** 2)
    new = np.sqrt(1 - keep * keep)
    scale = np.sqrt((np.abs(base) ** 2 * k ** 4).sum() / n ** 4) * (TAU / m2) ** 2                 # rms curvature -> 1

    def shake():
        out = np.zeros((m2, m2), np.float32)
        for size, waves in shifts:
            z = re(wtl.resample_modes(wtl.gaussian_modes(rng, n, lambda a, b, q: np.exp(-.5 * (np.log2(q / waves) / .6) ** 2) / q), m2))
            out += (z / z.std() * 2 * size).astype(np.float32)
        return out

    ink, mean = np.zeros((m2, m2)), np.zeros((m2, m2))
    for _ in range(moments):
        h = re(wtl.resample_modes((base * keep + wtl.gaussian_modes(rng, n, amp) * new) / scale, m2))
        z = wtl.lowpass(wtl.parabolic_min(h, bowl, 160), .7)
        line = np.maximum(4 * z - np.roll(z, 1, 0) - np.roll(z, -1, 0) - np.roll(z, 1, 1) - np.roll(z, -1, 1), 0)
        if shifts:
            line = map_coordinates(line.astype(np.float32), [yy + shake(), xx + shake()], order=1, mode="grid-wrap")
        ink += line
        mean += z / moments
    return wtl.box_down(ink, 2), wtl.box_down(mean, 2)


def river_detail_wave(seed=1, n=512, own=.45):
    rng = np.random.default_rng(seed)
    _, _, k = wtl.kgrid(n)
    ink, sea = crest_web(rng, n, 2.4, 4.2, 60, 8, 26, stay=.95, dip=.45, boost=.35, shifts=((.6, 45),))
    ink = wtl.match_quantiles(ink, RV_PROB, RV_INK)
    ripples = np.real(ifft2(wtl.gaussian_modes(rng, n, lambda a, b, q: 1 / q)))    # they belong to no crest
    centres = np.sqrt(RV_EDGES[:-1] * RV_EDGES[1:])

    def fit(f):
        """Radial gain that gives the modes f the measured band energies."""
        e = _bands(np.abs(f) ** 2, k, RV_EDGES) / n ** 4
        return f * np.exp(np.interp(np.log(k), np.log(centres), .5 * np.log(RV_ENERGY / np.maximum(e, 1e-16))))

    part = own / (1 + (10 / k) ** 4)                                         # the long waves are the sea alone
    f = np.sqrt(1 - part ** 2) * fit(fft2(_unit(sea))) + part * fit(fft2(ripples))
    for _ in range(4):                                                       # the gain is smooth in k, so one pass is not enough
        f = fit(f)
    f *= np.exp(-(np.maximum(k - 90, 0) / 40) ** 2)
    f[0, 0] = 0
    h = np.real(ifft2(f))
    h /= np.sqrt(np.mean(np.square(slopes(h))))
    tall = .39
    for _ in range(12):                                                      # height that gives the normal its measured contrast
        rg = normal_rg(tall * h, .3)
        tall *= .1918 / np.sqrt(np.mean((rg - .5) ** 2))
    b = _unit(wtl.lowpass(h, 2.8))
    return np.clip(np.dstack([rg, .4452 + .1377 * b, ink]), 0, 1)
