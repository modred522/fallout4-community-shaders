# Water Asset Sources / 水体资产来源说明

> **License / 许可协议**: All bundled water textures under `features/WaterEffects/Shaders/FO4/WaterEffects/Assets/` are generated reproducibly by the scripts in `scripts/assets/water/` and `scripts/assets/generate_water_luts.py` under **GPL-3.0-or-later**.
>
> `features/WaterEffects/Shaders/FO4/WaterEffects/Assets/` 下的全部水体贴图均由 `scripts/assets/water/` 与 `scripts/assets/generate_water_luts.py` 开源脚本按 **GPL-3.0-or-later** 协议可复现生成。

Only `WaterRiverFoamNSH.dds` incorporates external photographic patches (`gen_foams.py` normalizes lighting/contrast, stitches patches on a periodic torus via minimum-error graph cuts, and layers procedural micro-bubbles and relief normals). Every other water texture is synthesized purely procedurally or via physics-based fluid/optical simulation.

仅 `WaterRiverFoamNSH.dds` 使用了外部公共领域实拍图块（由 `gen_foams.py` 统一光照与对比度、在周期环面上经最小误差图割无缝拼接，并由程序叠加微气泡与浮雕法线）；其余全部水体贴图均由纯程序算法或基于物理的流体/光学模拟生成。

## Public-Domain Photographic Sources (`WaterRiverFoamNSH.dds`) / 公共领域照片来源

| File / 文件 | Author / Title · 作者与标题 | Source URL / 来源页 | License / 许可 |
|---|---|---|---|
| `rawpixel_5950285.jpg` | rawpixel Public Domain Photo | https://www.rawpixel.com/image/5950285/free-public-domain-cc0-photo | CC0 1.0 |
| `rawpixel_6029985.jpg` | rawpixel — *Sea waves sea foam close* | https://www.rawpixel.com/image/6029985/photo-image-public-domain-blue-ocean | CC0 1.0 |
| `stocksnap_GNFPPHLJYC.jpg` | StockSnap — *Ocean Water* | https://stocksnap.io/photo/ocean-water-GNFPPHLJYC | CC0 1.0 |
| `neonbrand_whitewater.jpg` | NeONBRAND (2017-05-30) | https://commons.wikimedia.org/wiki/File:NeONBRAND_2017-05-30_(Unsplash).jpg | CC0 1.0 |

License statuses were verified on 2026-12-29 via Wikimedia Commons and Openverse (the Unsplash photograph was published prior to June 2017 under CC0 and is marked CC0 on Wikimedia Commons).

以上许可状态于 2026-12-29 经 Wikimedia Commons 与 Openverse 核实（该 Unsplash 照片发布于 2017 年 6 月前，适用 CC0 并在 Wikimedia Commons 标注为 CC0）。
