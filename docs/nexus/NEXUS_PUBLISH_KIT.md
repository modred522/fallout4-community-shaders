# Commonwealth Shaders v1.0.0 — Nexus Mods 发布表单与素材清单

本文件汇总上传 Nexus Mods（Fallout 4 专区）时每一栏可直接复制粘贴的英文内容、中文对照说明、文件上传清单与封面/图库推荐。

---

## 1. 基本信息栏（Mod Details）

- **Mod Name（标题）**：`Commonwealth Shaders`
- **Category（分类）**：`Visuals and Graphics`（或 `Shaders / Lighting`，Fallout 4 N网主分类为 **Visuals and Graphics**）
- **Version（版本号）**：`1.0.0`
- **Brief Overview（简介，限 250 字符，当前 235 字符）**：
  ```text
  Next-gen physical rendering overhaul, optional DXR 1.1 hardware ray tracing, volumetric clouds/water/rain, Unified PBR, and GPU-driven Scene Engine for Fallout 4 (OG/NG/AE) — standalone F4SE plugin with built-in Shift+F2 panel.
  ```
- **Recommended Tags（推荐标签）**：
  `Shaders`, `Graphics`, `Lighting`, `Ray Tracing`, `Water`, `Weather`, `Volumetric Clouds`, `PBR`, `F4SE`, `Performance`, `High FPS`, `Night Vision`, `Thermal Vision`, `English`, `Chinese`
- **Description（正文）**：直接完整复制 [`docs/nexus/description.bbcode`](description.bbcode) 全部内容（上传完宣传片到 YouTube 后，把第 6 行替换成 `[youtube]你的视频ID[/youtube]`）。

---

## 2. Nexus AI 内容披露栏（AI-Generated Content Disclosure）

按 Nexus Mods 规范，因主包附带的 `Shaders\FO4\Atmosphere\HighClouds\` 中包含 **7 张 AI 辅助生成的高空云层贴图**，建议勾选 AI 内容披露并粘贴以下透明说明：

```text
Only 7 optional upper-altitude zenith cloud mask textures (in Data\Shaders\FO4\Atmosphere\HighClouds\) were assisted with Seedream 5.5 and processed into seamless 2-channel masks (documented per file in HighClouds\CREDITS.md). All C++/HLSL code, volumetric cloud volumes, rain/puddle maps, ocean/river/foam/caustic/splash textures, creative film LUTs, and fonts are 100% hand-authored, procedurally generated, CC0, MIT, or SIL OFL 1.1. Removing the HighClouds folder cleanly disables upper cloud sheets with zero errors.
```

---

## 3. 依赖项栏（Requirements）

### Nexus Requirements（必填 / 推荐）
| Mod 名称 | 类型 | 链接 / 说明 |
|---|---|---|
| **Address Library for F4SE Plugins** | Required（必填） | https://www.nexusmods.com/fallout4/mods/47327 — Match your game version (OG 1.10.163 / NG 1.10.984 / AE 1.11.240) |
| **Addictol** | Optional / Recommended | https://www.nexusmods.com/fallout4/mods/84214 — Strongly recommended engine bug-fix patch |

### Off-Site Requirements（站外必填）
| 名称 | 链接 | 说明 |
|---|---|---|
| **Fallout 4 Script Extender (F4SE)** | https://f4se.silverlock.org/ | Required — matching your Fallout 4 edition (OG / NG / AE) |

---

## 4. 上传文件清单（Files Tab）

所有打包产物输出在 `D:\FO4Mod\Packages\Nexus_v1.0.0\`（同时保留 manifest 与 SHA-256 校验值）：

### Main File（主文件）
- **File Name**：`Commonwealth Shaders`
- **Version**：`1.0.0`
- **Archive**：`CommonwealthShaders_v1.0.0_<short_hash>.zip`
- **File Description（可直接粘贴）**：
  ```text
  Complete GPL-3.0 open-license release for Fallout 4 OG (1.10.163), NG (1.10.984), and AE (1.11.240) in a single DLL. Includes all 28 signed-off visual & engine modules, CWMeshBaker.exe, precompiled SM6.6 DX12/DXR shaders, procedural cloud/rain/water/puddle assets, creative film LUTs, built-in Shift+F2 bilingual panel, upper cloud sheets (HighClouds), and weather packs. No ESP/ESM file. Mutually exclusive with official FO4CommunityShaders.dll and ENB.
  ```

### Optional File 1（可选：内置超分与帧生成运行库）
- **File Name**：`Upscaling and Frame Generation Runtimes`
- **Version**：`1.0.0`
- **Archive**：`CommonwealthShaders_UpscalingRuntimes_v1.0.0.zip`
- **File Description（可直接粘贴）**：
  ```text
  Optional proprietary vendor SDK binaries required ONLY if you plan to enable Commonwealth Shaders' built-in NVIDIA DLSS / DLSS-G / Reflex or AMD FSR 3 / FSR 4 / Frame Generation (borderless windowed mode required). Includes NVIDIA Streamline, AMD FidelityFX, and Microsoft DX12 Agility SDK with all 7 original vendor license files verbatim. NOT required for TAA, DXR 1.1 Hardware Ray Tracing, or Scene Engine.
  ```

### Optional File 2（可选：NAC X 伴生无后处理补丁）
- **File Name**：`NAC X Neutral PostFX (ESL Companion Patch)`
- **Version**：`1.0.0`
- **Archive**：`CommonwealthShaders_NACX_Neutral_PostFX_v1.0.0.zip`
- **File Description（可直接粘贴）**：
  ```text
  For NAC X users only. ESL-flagged companion plugin (does not consume a full ESP slot) requiring Fallout4.esm, DLCCoast.esm, DLCNukaWorld.esm, and NAC.esp. Load AFTER NAC.esp to neutralize conflicting NAC X post-processing imagespaces and 2D lightning billboards while letting Commonwealth Shaders' built-in Weather\NAC.toml drive NAC X's full weather library cleanly.
  ```

### Miscellaneous File（文档包：PBR 材质与玻璃制作参考文档）
- **File Name**：`Unified PBR, Parallax and Translucency Asset Authoring Guide (EN / ZH)`
- **Category on Nexus**：`Miscellaneous Files`
- **Version**：`1.0.0`
- **Archive**：`CommonwealthShaders_PBR_Asset_Guide_v1.0.0.zip`
- **File Description（可直接粘贴）**：
  ```text
  Documentation pack for mod authors and texture creators (NOT needed for gameplay). Contains both English (PBR_ASSET_GUIDE.md) and Simplified Chinese (PBR_ASSET_GUIDE.zh-CN.md) technical guides for Commonwealth Shaders' Unified PBR pipeline: L0 vanilla normalization, L1 zero-JSON *_orm.dds / *_pbr.dds direct textures, L2 Data\PBRMaterials\*.json overrides (ClearCoat, Fuzz, Subsurface, 3D POM, glTF/UE channel remapping), and dual-pass physical glass (thin / solid / fabric).
  ```

---

## 5. 权限与鸣谢栏（Permissions & Credits）

- **License / Permissions**：选择 **Open / GPL-3.0-or-later**（允许开源二次分发与修改，须保留 GPL-3.0 协议、Modding/Linking Exceptions 及 `ATTRIBUTION.md` 署名；可选超分运行库包中的第三方厂商 DLL 遵循其各自原厂许可）。
- **Credits Text（可直接粘贴）**：
  ```text
  - Fallout 4 Community Shaders (northaxosky/fallout4-community-shaders) & Skyrim Community Shaders (community-shaders/skyrim-community-shaders) — upstream D3D11 shader substrate, shared HLSL/C++ lighting modules, and architecture (GPL-3.0-or-later).
  - Dear Modding FO4 — CommonLibF4 (MIT).
  - Sebastien Hillaire (Sky & Atmosphere LUTs, MIT), RenoDX (Color Grading, MIT), Bend Studio (Screen-Space Shadows, MIT), AMD FidelityFX & Anti-Lag 2 (MIT).
  - G'MIC Film LUTs (YahiaAngelo/Film-Luts, MIT) & Google Noto Sans/Serif SC (SIL OFL 1.1).
  - Verified CC0 1.0 & CC-BY Wikimedia Commons / Unsplash / Rawpixel / StockSnap photography contributors (full URLs in ATTRIBUTION.md, WaterAssets-SOURCES.md, and HighClouds/CREDITS.md).
  - momusdigital/f4_decomp (CC0 1.0 clean-room engine layout reference).
  ```

---

## 6. 更新日志栏（Changelogs Tab — `1.0.0`）

```text
v1.0.0 — Initial Nexus Mods Release (OG 1.10.163 / NG 1.10.984 / AE 1.11.240)

- Complete standalone physically based rendering pipeline (CommonwealthShaders.dll) with independent paths, automatic mutual-exclusion guard, and zero ESP/ESM plugins.
- Sky & Atmosphere: Hillaire physical sky with CIE 1931 broadband ozone twilight, 3D volumetric clouds + upper cloud genera, 3D Beer Shadow Map crepuscular rays, physical height & froxel fog, balanced deep-contrast interior volumetrics with preserved room ambient hue, and 3D branching storm lightning.
- Lighting, GI & Optional DXR 1.1 Ray Tracing: 3-cascade DDGI with solid-voxel wall occlusion, VB-GTAO, Hi-Z SSR, Light Limit Fix for effects/water/glass, plus opt-in D3D12 DXR 1.1 hardware ray tracing (sun/local soft shadows including dynamic actors & power armor/furniture props, multi-bounce RTGI with radiance cache, and GGX hardware reflections).
- Water & Precipitation: Single Layer Water optics, 512x512 GPU FFT ocean waves with hardware tessellation, 3D Cnoidal surf, universal watershed river flow & 3-phase foam, 60 Hz interactive wading ripples, 3D splashes, mip-filtered horizon ocean cloud reflections, 3D rain streaks/curtains, porous wetness, and 4-layer puddles.
- Materials, Foliage & Characters: Unified GGX PBR (VanillaPBR L0/L1/L2 + 3D POM), dual-pass physical glass, Burley skin SSS, anisotropic hair, TwoSidedBxDF backlit foliage, and 256x256 grass/shrub bend & wind fields.
- Scene Engine & Performance: CWMeshBaker.exe v3 distant meshlets (under 256 MiB with full NormalAtlas & crisp window cutouts), distant grass & terrain PBR, built-in High-FPS Physics Fix with cloth/hair wind stabilization, runtime Havok static compounding, vanilla engine CPU optimizations, and VRAM governor.
- Post Processing, Tactical Optics & UI: Post-DoF Exposure Fusion local exposure, clean bokeh DoF, 7 open-license cinema/film LUTs, Gen 3+ Night Vision & hardware-stencil-coupled LWIR Thermal / ENVG-B Fusion, bilingual Shift+F2 panel with CJK IME, Performance/High/Ultra presets, Vanilla A/B comparison, and one-click Bug Report export.
```

---

## 7. 置顶帖模板（Posts Tab — Sticky Post）

```bbcode
[b][color=#42FA60]Welcome to Commonwealth Shaders v1.0.0 — Quick Start & Bug Reporting[/color][/b]

Before posting a bug report or question, please check these 5 quick points:
[list=1]
[*][b]One-Click Bug Report → GitHub Issues:[/b] If you encounter any bug, visual issue, or crash, please press [b]Shift+F2[/b] → [b]Bug Report[/b] tab → write a short description and click Export. Then submit the exported bundle (clean screenshot + coordinates + [b]CommonwealthShaders.toml[/b] + [b]CommonwealthShaders.log[/b]) on [url=https://github.com/modred522/fallout4-community-shaders/issues/new/choose][b]GitHub Issues[/b][/url] — this is our primary and fastest bug-tracking channel![/*]
[*][b]Distant World Baker (CWMeshBaker.exe):[/b] Offline baking is [b]NOT required[/b] — entering the world in-game automatically bakes and caches your load order in just ~5–10 seconds. Offline CLI instructions (including MO2 profile mode) are in the Description if you want to pre-bake manually.[/*]
[*][b]No Double Shader Hooks:[/b] Make sure official [b]FO4CommunityShaders.dll[/b] and [b]ENB[/b] are uninstalled. Overlapping mods (like standalone Upscaling, High FPS Physics Fix, or Draw Calls Reducer) are yielded automatically — check the notice banner on the module's page in [b]Shift+F2[/b].[/*]
[*][b]Optional DXR 1.1 Ray Tracing:[/b] RT is opt-in ([b]load = false[/b] by default). Enable loading on the [b]Ray Tracing[/b] page in [b]Shift+F2[/b] and restart once. Recommended: 12 GB+ VRAM for full 4K/1440p RT; 8 GB GPUs should use half-res RT or DDGI + SSR.[/*]
[*][b]DLSS / FSR / Frame Gen:[/b] Requires the optional [b]Upscaling & Frame Generation Runtimes[/b] file AND [b]Borderless Windowed[/b] mode.[/*]
[*][b]OG 1.10.163 Players:[/b] Remove any legacy [b]d3dcompiler_47.dll[/b] next to [b]Fallout4.exe[/b] and set [b]bNVFlexEnable=0[/b] on RTX GPUs.[/*]
[/list]
```

---

## 8. 封面图与图库推荐（已导出至 `D:\FO4Mod\Packages\Nexus_v1.0.0\gallery\`）

Nexus 推荐主封面尺寸 **1920×1080 / 3840×2160（16:9 横图，单张 ≤ 8–10 MB JPEG/PNG）**，所有候选 4K 精选图已从成片 `CommonwealthShaders_ReleaseFilm_EN.mp4` 与 `stills/final/` 自动导出并压缩至 Nexus 上传友好大小：

| 顺序 | 文件名 | 展示主题 |
|---|---|---|
| **封面主图** | `00_cover_banner.jpg` | `COMMONWEALTH SHADERS — The Commonwealth, as you remember it.` 4K 宽屏主视觉 |
| **01** | `01_sanctuary_morning.jpg` | 庇护山庄清晨物理大气与阴影 |
| **02** | `02_forest_godrays.jpg` | 3D Beer Shadow Map 森林体积丁达尔光束 |
| **03** | `03_storm_lightning.jpg` | 雷暴黄昏灯塔 + 3D 分叉实体闪电 |
| **04** | `04_rain_puddles.jpg` | 雨后庇护山庄积水倒影与潮湿路面 |
| **05** | `05_river_rapids.jpg` | 内陆河流 3 相流动光学与急流白沫 |
| **06** | `06_ocean_sunset.jpg` | 波士顿港 512² GPU FFT 黄金日落海浪 |
| **07** | `07_museum_rt_pa.jpg` | 自由博物馆室内体积光 + 动力甲 DXR 1.1 软阴影 |
| **08** | `08_thirdrail_interior.jpg` | 第三铁轨室内深黑对比与门口光锥 |
| **09** | `09_glass_pbr.jpg` | 双通道物理玻璃（核子可乐瓶与牛奶瓶折射） |
| **10** | `10_skin_dof_piper.jpg` | Burley 皮肤 SSS + 物理焦外散景景深 |
| **11** | `11_power_armor_pbr.jpg` | 统一多散射 GGX 金属 PBR（动力甲近景） |
| **12** | `12_tactical_nvg_thermal.jpg` | 三代微光夜视 / LWIR 红外热成像（死亡爪） |
| **13** | `13_boston_skyline_nanite.jpg` | CWMeshBaker 远景波士顿天际线与黄金日落 |
| **14** | `14_ingame_panel_ui.jpg` | 内置 `Shift+F2` 面板与实时设置预览 |
