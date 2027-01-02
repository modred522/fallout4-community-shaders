# Commonwealth Shaders v1.0.0 — Nexus Mods 发布表单与素材清单

本文件汇总上传 Nexus Mods（Fallout 4 专区）时每一栏可直接复制粘贴的英文内容、中文对照说明、文件上传清单与封面/图库推荐。

---

## 1. 基本信息栏（Mod Details）

- **Mod Name（标题）**：`Commonwealth Shaders`
- **Category（分类）**：`Visuals and Graphics`（或 `Shaders / Lighting`，Fallout 4 N网主分类为 **Visuals and Graphics**）
- **Version（版本号）**：`1.0.0`
- **Brief Overview（简介，限 250 字符，当前 244 字符）**：
  ```text
  Next-gen physical rendering overhaul, GPU-driven Scene Engine replacing broken Precombines/Previs in real time, optional DXR 2.0 ray tracing, volumetric sky/water/rain & Unified PBR for Fallout 4 (AE/OG; NG experimental) — built-in Shift+F2 UI.
  ```
- **Recommended Tags（推荐标签）**：
  `Shaders`, `Graphics`, `Lighting`, `Ray Tracing`, `Performance`, `Optimization`, `Precombines`, `Previs`, `Water`, `Weather`, `Volumetric Clouds`, `PBR`, `F4SE`, `High FPS`, `Night Vision`, `Thermal Vision`, `English`, `Chinese`
- **Description（正文）**：直接完整复制 [`docs/nexus/description.bbcode`](description.bbcode) 全部内容（顶部已嵌入官方宣传片 `[youtube]mMChs9gBpQo[/youtube]`）。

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
| **Address Library for F4SE Plugins** | Required（必填） | https://www.nexusmods.com/fallout4/mods/47327 — Match your game version (AE 1.11.240 & OG 1.10.163 verified; NG 1.10.984 experimental/untested) |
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
- **Version**：`1.0.0`（若已在 N 网发布 1.0.0 可发为 `1.0.1` 或直接替换隔离中的主文件）
- **Archive**：`CommonwealthShaders_v1.0.0_<short_hash>.zip`（**0 个 `.exe` 文件**）
- **File Description（可直接粘贴）**：
  ```text
  Complete GPL-3.0 open-license release in a single DLL with ZERO .exe files (live-tested on Fallout 4 AE 1.11.240 and OG 1.10.163; NG 1.10.984 is experimental/untested via Address Library). Includes all 30 signed-off visual & engine modules — including the GPU-driven Scene Engine with built-in in-process distant world/grass baker (replacing broken Precombines/Previs with live two-phase Hi-Z culling, GPU cluster batching & runtime Havok static compounding), opt-in live-toggle DXR 2.0 Ray Tracing (ReSTIR GI, SHaRC radiance cache, ReBLUR denoiser, hybrid SSRT->DXR reflections), refactored 3-tier Performance/High/Ultra presets, precompiled SM6.6 DX12/DXR shaders, procedural cloud/rain/water/puddle assets, creative film LUTs, built-in Shift+F2 bilingual panel, HighClouds, and weather packs. No ESP/ESM file. Mutually exclusive with official FO4CommunityShaders.dll and ENB.
  ```

### Optional File 1（可选：内置超分与帧生成运行库）
- **File Name**：`Upscaling and Frame Generation Runtimes`
- **Version**：`1.0.0`
- **Archive**：`CommonwealthShaders_UpscalingRuntimes_v1.0.0.zip`
- **File Description（可直接粘贴）**：
  ```text
  Optional proprietary vendor SDK binaries required ONLY if you plan to enable Commonwealth Shaders' built-in NVIDIA DLSS / DLSS-G / Reflex or AMD FSR 3 / FSR 4 / Frame Generation (borderless windowed mode required). Includes NVIDIA Streamline, AMD FidelityFX, and Microsoft DX12 Agility SDK with all 7 original vendor license files verbatim. NOT required for TAA, DXR 2.0 Hardware Ray Tracing, or Scene Engine.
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

## 6. 更新日志栏（Changelogs Tab）

### 最新更新（可直接填 `1.0.1` 或合并至 `1.0.0` 替换版）

```text
- Built-In Distant World Baker (Zero .exe in Main Package): Embedded the distant mesh/grass Cluster DAG baker directly inside CommonwealthShaders.dll on a low-priority background thread (atomic cache writes, native MO2/Vortex VFS inheritance, ~5-15s live hot-swap) and removed CWMeshBaker.exe from the main Nexus archive so automated security scans pass cleanly. (Standalone CLI CWMeshBaker.exe remains optionally available on GitHub Releases.)
- Pure GPL-3.0 DXR 2.0 Pipeline Upgrade (Live Toggle, 0 MiB VRAM When Off): Upgraded optional Hardware Ray Tracing with SHaRC multi-bounce world radiance caching, ReSTIR GI spatiotemporal reservoir resampling, hit-distance-guided ReBLUR denoising, reversed hybrid Hi-Z SSRT -> DXR specular reflections, and zero-restart live toggling from Shift+F2.
- Ray Tracing Shadow Fixes: Fixed short-range shadow pop-in on dynamic doors, filing cabinets, containers, and uncovered props (raised dynamic TLAS admission cap from 64 to 384 with pre-deduplication and physical angular-size ranking), and added native BSDynamicTriShape Stream 1 + depth-writing actor hair shadow support so third-person player and NPC heads/hair cast complete shadows.
- 3-Tier Quality Presets Overhaul (Performance / High / Ultra): Rebuilt all three presets across all 25 visual/engine modules so every tier enjoys all win-win visual/performance foundations, scales cleanly across GPUs (Ultra gracefully falls back to D3D11 Ultra on non-DXR GPUs), and never overwrites user hardware/display preferences (Upscaling, Frame Gen, HDR, Tactical Optics, High FPS Physics).
- Stability & Exit Fixes: Eliminated OG 1.10.163 exit-to-desktop deadlock under LdrpLoaderLock and hardened D3D12 cross-frame descriptor upload isolation, fence readback ordering, and VRAM Guard hysteresis.
```

### 初始版本日志（`1.0.0`）

```text
v1.0.0 — Initial Nexus Mods Release (AE 1.11.240 & OG 1.10.163 Verified; NG 1.10.984 Experimental/Untested)

- Complete standalone physically based rendering pipeline (CommonwealthShaders.dll) with independent paths, automatic mutual-exclusion guard, and zero ESP/ESM plugins.
- Sky & Atmosphere: Hillaire physical sky with CIE 1931 broadband ozone twilight, 3D volumetric clouds + upper cloud genera, 3D Beer Shadow Map crepuscular rays, physical height & froxel fog, balanced deep-contrast interior volumetrics with preserved room ambient hue, and 3D branching storm lightning.
- Lighting, GI & Optional DXR 1.1 Ray Tracing: 3-cascade DDGI with solid-voxel wall occlusion, VB-GTAO, Hi-Z SSR, Light Limit Fix for effects/water/glass, plus opt-in D3D12 DXR 1.1 hardware ray tracing (sun/local soft shadows including dynamic actors & power armor/furniture props, multi-bounce RTGI with radiance cache, and GGX hardware reflections).
- Water & Precipitation: Single Layer Water optics, 512x512 GPU FFT ocean waves with hardware tessellation, 3D Cnoidal surf, universal watershed river flow & 3-phase foam, 60 Hz interactive wading ripples, 3D splashes, mip-filtered horizon ocean cloud reflections, 3D rain streaks/curtains, porous wetness, and 4-layer puddles.
- Materials, Foliage & Characters: Unified GGX PBR (VanillaPBR L0/L1/L2 + 3D POM), dual-pass physical glass, Burley skin SSS, anisotropic hair, TwoSidedBxDF backlit foliage, and 256x256 grass/shrub bend & wind fields.
- Scene Engine & Precombine/Previs Replacement: Live GPU two-phase SharedHiZ occlusion culling (BypassVanillaPrecombine), 64-triangle GPU cluster Z-prepass / Unified PBR G-Buffer / 3-cascade sun shadows, front-end CPU scene-graph pruning, runtime Havok StaticPhysicsCompound for uncombined cells, CWMeshBaker.exe v3 distant meshlets (under 256 MiB with full NormalAtlas & crisp window cutouts), distant grass & terrain PBR, built-in High-FPS Physics Fix with cloth/hair wind stabilization, vanilla engine CPU optimizations, and VRAM governor.
- Post Processing, Tactical Optics & UI: Post-DoF Exposure Fusion local exposure, clean bokeh DoF, 7 open-license cinema/film LUTs, Gen 3+ Night Vision & hardware-stencil-coupled LWIR Thermal / ENVG-B Fusion, bilingual Shift+F2 panel with CJK IME, Performance/High/Ultra presets, Vanilla A/B comparison, and one-click Bug Report export.
```

---

## 7. 置顶帖模板（Posts Tab — Sticky Post）

```bbcode
[b][color=#42FA60]Welcome to Commonwealth Shaders v1.0.0 — Quick Start & Bug Reporting[/color][/b]

Before posting a bug report or question, please check these 7 quick points:
[list=1]
[*][b]Game Version Support:[/b] Tested and verified on [b]AE 1.11.240[/b] and [b]OG 1.10.163[/b]. [b]NG 1.10.984[/b] is wired via Address Library in the same DLL but has [b]not yet been live-tested[/b] — NG players are welcome to report results on GitHub Issues.[/*]
[*][b]One-Click Bug Report → GitHub Issues:[/b] If you encounter any bug, visual issue, or crash, please press [b]Shift+F2[/b] → [b]Bug Report[/b] tab → write a short description and click Export. Then submit the exported bundle (clean screenshot + coordinates + [b]CommonwealthShaders.toml[/b] + [b]CommonwealthShaders.log[/b]) on [url=https://github.com/modred522/fallout4-community-shaders/issues/new/choose][b]GitHub Issues[/b][/url] — this is our primary and fastest bug-tracking channel![/*]
[*][b]Built-In Distant World Baker (Zero .exe):[/b] Offline baking is [b]NOT required[/b] — the baker is built directly into [b]CommonwealthShaders.dll[/b] and automatically bakes/caches your load order in ~5–15 seconds in the background (with native MO2/Vortex VFS support). An optional standalone CLI tool is on GitHub Releases if you prefer offline pre-baking.[/*]
[*][b]No Double Shader Hooks:[/b] Make sure official [b]FO4CommunityShaders.dll[/b] and [b]ENB[/b] are uninstalled. Overlapping mods (like standalone Upscaling, High FPS Physics Fix, or Draw Calls Reducer) are yielded automatically — check the notice banner on the module's page in [b]Shift+F2[/b].[/*]
[*][b]Optional DXR 2.0 Ray Tracing (Live Toggle):[/b] RT is opt-in ([b]enabled = false[/b] by default, [b]0 MiB VRAM[/b] when off). Toggle it ON live on the [b]Ray Tracing[/b] page in [b]Shift+F2[/b] (or choose the [b]Ultra[/b] preset) — no restart required! Recommended: 12 GB+ VRAM for full 1440p/4K DXR 2.0; 8 GB GPUs should use half-res RT or the [b]High[/b] DDGI + SSR preset.[/*]
[*][b]DLSS / FSR / Frame Gen:[/b] Requires the optional [b]Upscaling & Frame Generation Runtimes[/b] file AND [b]Borderless Windowed[/b] mode.[/*]
[*][b]OG 1.10.163 Players:[/b] Remove any legacy [b]d3dcompiler_47.dll[/b] next to [b]Fallout4.exe[/b] and set [b]bNVFlexEnable=0[/b] on RTX GPUs.[/*]
[/list]
```

---

## 8. 封面图与图库

宣传片与 N 网封面/图库截图由宣传片会话另行产出与整理；官方宣传片已嵌入正文（`https://youtu.be/mMChs9gBpQo` → `[youtube]mMChs9gBpQo[/youtube]`）。
