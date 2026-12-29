# SPDX-License-Identifier: GPL-3.0-or-later
"""WaterWindNoise (512^2 RGBA8) and WaterSeaCurrentNoise (1024^2 RGBA8).

Procedural periodic spectral noise maps driven by the band-amplitude and tone-curve constants below.
"""
from __future__ import annotations

import numpy as np
from numpy.fft import fft2, ifft2

import wtl

PROB = np.array([0, .001, .01, .05, .1, .25, .5, .75, .9, .95, .99, .999, 1])
EDGES = np.array([1, 2, 3, 4, 5, 6, 8, 10, 12, 16, 20, 24, 32, 40, 48, 64, 80, 96, 128, 160, 192, 256, 363])
CENTRES = np.sqrt(EDGES[:-1] * (EDGES[1:] - 0.999))

# amplitude per Fourier mode (x 1e-3) in the bands EDGES
WIND_AMP = {
    "R": [16.0, 24.2, 14.7, 15.7, 9.93, 4.57, 1.35, .309, .018, .006, .003, 1e-3, 1e-4, 1e-5, 0, 0, 0, 0, 0, 0, 0, 0],
    "G": [2.76, 6.76, 7.28, 8.63, 5.54, 5.44, 2.11, .492, .032, .02, .01, 3e-3, 1e-3, 1e-4, 0, 0, 0, 0, 0, 0, 0, 0],
    "B": [24.5, 19.9, 17.3, 17.3, 6.53, 5.15, 3.10, 2.14, 1.21, .829, .447, .313, .193, .114, .076, .049, .029, .019, .013, .008, .004, .002],
    "A": [21.7, 20.8, 18.3, 9.85, 7.32, 6.19, 3.81, 2.64, 1.89, 1.70, 1.34, .923, .625, .442, .321, .210, .166, .120, .079, .062, .040, .022],
}
WIND_Q = {
    "R": [.031, .051, .188, .306, .349, .443, .557, .671, .761, .812, .902, .984, 1.0],
    "G": [.243, .251, .290, .341, .369, .416, .475, .533, .596, .631, .686, .745, .769],
    "B": [.016, .063, .133, .212, .267, .357, .475, .608, .725, .788, .886, .969, 1.0],
    "A": [0, 0, .039, .169, .247, .376, .506, .624, .714, .765, .851, .929, 1.0],
}
SEA_Q = {
    "R": [0, .161, .216, .275, .325, .404, .498, .592, .671, .714, .780, .851, 1.0],
    "G": [0, .078, .165, .251, .302, .392, .498, .604, .694, .745, .827, .910, 1.0],
    "B": [0, .012, .051, .118, .169, .263, .408, .576, .702, .780, .937, 1.0, 1.0],
    "A": [0, .071, .118, .165, .200, .267, .341, .424, .498, .541, .612, .686, .824],
}


def _amp(k, amps):
    a = np.maximum(np.asarray(amps, float), 1e-7) * 1e-3
    return np.exp(np.interp(np.log(np.maximum(k, 1.0)), np.log(CENTRES), np.log(a)))


def _band_amp(f, k):
    p = np.abs(f / f.size) ** 2
    return np.array([np.sqrt(p[(k >= a - .5) & (k < b - .5)].mean()) for a, b in zip(EDGES[:-1], EDGES[1:])])


def shape(a, amps, q, rounds=3):
    """Give a field the radial spectrum `amps` and the quantiles q (alternating projections)."""
    _, _, k = wtl.kgrid(a.shape[0])
    for _ in range(rounds):
        f = fft2(a - a.mean())
        f[0, 0] = 0
        a = np.real(ifft2(f * _amp(k, amps) / np.maximum(_amp(k, _band_amp(f, k) * 1e3), 1e-12)))
        a = wtl.match_quantiles(a, PROB, q)
    return a


def random_phase(rng, n, amps, q, cos4=0.0):
    """Gaussian noise with a measured spectrum; cos4 is the four-fold anisotropy of its power."""
    ang = lambda x, y: np.sqrt(np.maximum(1 + cos4 * np.cos(4 * np.arctan2(y, x)), 0))
    a = np.real(ifft2(wtl.gaussian_modes(rng, n, lambda x, y, k: _amp(k, amps) * ang(x, y))))
    return shape(a, amps, q, 2)


def spots(rng, n, cells, per_cell, radius=.35):
    """Soft dark spots of random depth dropped at random places (anti-aliased: 4x grid, Gaussian kernel)."""
    m, big = max(1, int(cells * cells * per_cell)), n * 4
    a = np.zeros((big, big))
    c = (rng.random((m, 2)) * big).astype(int)
    np.add.at(a, (c[:, 0], c[:, 1]), rng.random(m))
    _, _, k = wtl.kgrid(n)
    f = wtl.resample_modes(fft2(a), n)
    x = -np.real(ifft2(f * np.exp(-.5 * (2 * np.pi * k / cells * radius) ** 2)))
    return (x - x.mean()) / x.std()


def wind_noise(seed=2101, n=512):
    out = np.zeros((n, n, 4))
    for i, (c, cos4) in enumerate((("R", 0), ("G", 0), ("B", -.45))):
        out[..., i] = random_phase(np.random.default_rng(seed + i), n, WIND_AMP[c], WIND_Q[c], cos4)
    rng = np.random.default_rng(seed + 9)
    a = sum(spots(rng, n, cells, dens) * .6 ** i for i, (cells, dens) in enumerate(((3, 1.5), (6, 2), (12, 2), (24, 1.8), (48, 1.5), (96, 1.8), (192, 6))))
    out[..., 3] = shape(a, WIND_AMP["A"], WIND_Q["A"])
    return out


def sea_current_noise(seed=2201, n=1024):
    rng = np.random.default_rng(seed)
    p = lambda cells, z=0.0: wtl.perlin(rng, n, cells, z=z)
    fields = {
        "R": p(16),
        "G": sum(p(48 * 2 ** i) * .5 ** i for i in range(4)),
        "B": sum(np.abs(p(16 * 2 ** i, .014 * 2 ** i)) * .5 ** i for i in range(3)),   # turbulence
        "A": p(384),
    }
    return np.stack([wtl.match_quantiles(fields[c], PROB, SEA_Q[c]) for c in "RGBA"], -1)
