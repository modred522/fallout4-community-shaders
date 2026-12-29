# SPDX-License-Identifier: GPL-3.0-or-later
"""WaterCausticsEW (1024^2 R8): light focused by a smooth periodic water surface.

Rays that cross a Gaussian wave surface are displaced by its slope and collected on the bottom just past
the first focus. The picture is the density of the rays: thin folds, lens-shaped double folds and bright knots.
The spectrum (centre 9 waves per tile, 0.75 octaves wide), focal strength 1.05, and tone curve shape the
caustic contrast and filament sharpness.
"""
from __future__ import annotations

import numpy as np
from numpy.fft import fft2, ifft2

import wtl

PROB = [0, .01, .05, .1, .25, .5, .75, .9, .95, .99, .9968, 1]
TONE = [0, .0078, .0235, .0353, .0588, .102, .1765, .3529, .5373, .8667, 1, 1]


def caustics(seed=2313, n=1024, centre=9.0, width=.75, focus=1.05, blur=.6, rays=4096):
    rng = np.random.default_rng(seed)
    m = wtl.gaussian_modes(rng, 512, lambda x, y, k: np.exp(-.5 * (np.log2(k / centre) / width) ** 2) / k)
    m = wtl.resample_modes(m, rays)
    kx, ky, k = wtl.kgrid(rays)
    w = 2 * np.pi / n
    strength = focus / np.real(ifft2(-(k * w) ** 2 * m)).std()          # focal length x rms curvature
    dx = np.real(ifft2(1j * kx * w * m)) * strength
    dy = np.real(ifft2(1j * ky * w * m)) * strength
    ss = 2
    d = wtl.splat(dx * ss, dy * ss, np.ones((rays, rays)), n * ss / rays, n * ss)
    d = wtl.box_down(wtl.lowpass(d, blur * ss), ss)
    return wtl.match_quantiles(d, PROB, TONE)
