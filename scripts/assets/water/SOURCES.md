# Water Asset Sources (CC0 1.0 Public Domain & Procedural Generators)

All bundled water textures under `features/WaterEffects/Shaders/FO4/WaterEffects/Assets/` are generated reproducibly by the scripts in `scripts/assets/water/` and `scripts/assets/generate_water_luts.py` under **GPL-3.0-or-later**.

Only `WaterRiverFoamNSH.dds` incorporates external photographic patches (`gen_foams.py` normalizes lighting/contrast, stitches patches on a periodic torus via minimum-error graph cuts, and layers procedural micro-bubbles and relief normals). Every other water texture is synthesized purely procedurally or via physics-based fluid/optical simulation.

## Public-Domain Photographic Sources (`WaterRiverFoamNSH.dds`)

| File | Author / Title | Source URL | License |
|---|---|---|---|
| `rawpixel_5950285.jpg` | rawpixel Public Domain Photo | https://www.rawpixel.com/image/5950285/free-public-domain-cc0-photo | CC0 1.0 |
| `rawpixel_6029985.jpg` | rawpixel — *Sea waves sea foam close* | https://www.rawpixel.com/image/6029985/photo-image-public-domain-blue-ocean | CC0 1.0 |
| `stocksnap_GNFPPHLJYC.jpg` | StockSnap — *Ocean Water* | https://stocksnap.io/photo/ocean-water-GNFPPHLJYC | CC0 1.0 |
| `neonbrand_whitewater.jpg` | NeONBRAND (2017-05-30) | https://commons.wikimedia.org/wiki/File:NeONBRAND_2017-05-30_(Unsplash).jpg | CC0 1.0 |

License statuses were verified on 2026-12-29 via Wikimedia Commons and Openverse (the Unsplash photograph was published prior to June 2017 under CC0 and is marked CC0 on Wikimedia Commons).
