# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate the bundled procedural water DDS textures (ocean, river, caustics, noise & splashes).

    python build_all.py            all nine files
    python build_all.py foam wind  only these (see JOBS)

Output: features/WaterEffects/Shaders/FO4/WaterEffects/Assets (override with --out or WATER_ASSETS_OUT).
"""
from __future__ import annotations

import os
import subprocess
import sys
import time
from pathlib import Path

import numpy as np

from dds_io import DXGI_FORMAT_R8_UNORM as R8, DXGI_FORMAT_R8G8_UNORM as RG8, DXGI_FORMAT_R8G8B8A8_UNORM as RGBA8, write_dds_2d

OUT = Path(os.environ["WATER_ASSETS_OUT"]) if "WATER_ASSETS_OUT" in os.environ else (Path(__file__).resolve().parents[3] / "features" / "WaterEffects" / "Shaders" / "FO4" / "WaterEffects" / "Assets")


def wind():
    from gen_noise_maps import wind_noise
    return "WaterWindNoise", wind_noise(), RGBA8


def sea():
    from gen_noise_maps import sea_current_noise
    return "WaterSeaCurrentNoise", sea_current_noise(), RGBA8


def caustics():
    from gen_caustics import caustics as f
    return "WaterCausticsEW", f()[..., None], R8


def river_wave():
    from gen_waves import river_detail_wave
    return "WaterRiverDetailWave", river_detail_wave(), RGBA8


def river_foam():
    from gen_foams import river_foam as f, river_foam_nsh
    return "WaterRiverFoamNSH", river_foam_nsh(f()[0]), RGBA8


def foam():
    """The foam tile and the detail normals: slice 2 of the normals is computed from the foam."""
    from gen_foam_tile import foam_normal, foam_tile
    from gen_waves import detail_s0, detail_s1, normal_rg
    a = np.rint(foam_tile() * 255) / 255
    write("WaterDetailNormals", np.stack([normal_rg(detail_s0()), normal_rg(detail_s1()), foam_normal(a)]), RG8)
    return "WaterFoamTile", a[..., None], R8


def splash_foam():
    from gen_splash_foam import splash_foam as f
    return "WaterSplashFoam", f(), RGBA8


def flipbook():
    from gen_splash_flipbook import splash_flipbook
    return "WaterSplashFlipbook", splash_flipbook(), RGBA8


JOBS = {f.__name__: f for f in (wind, sea, caustics, river_wave, river_foam, foam, splash_foam, flipbook)}


def write(name, image, fmt):
    OUT.mkdir(exist_ok=True)
    write_dds_2d(OUT / f"{name}.dds", np.clip(image, 0, 1).astype(np.float32), fmt)


if __name__ == "__main__":
    names = sys.argv[1:] or list(JOBS)
    if len(names) == 1:
        t = time.time()
        write(*JOBS[names[0]]())
        print(f"{names[0]}: {time.time() - t:.0f} s", flush=True)
    else:                                                # one process per texture
        bad = [n for n, p in [(n, subprocess.Popen([sys.executable, __file__, n])) for n in names] if p.wait()]
        sys.exit(f"failed: {bad}" if bad else 0)
