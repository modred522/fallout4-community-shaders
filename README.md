<div align="center">

# Commonwealth Shaders

**English** | [简体中文](README.zh-CN.md)

**Physically based rendering overhaul & GPU-driven scene engine for Fallout 4, built as a standalone open-source [F4SE](https://f4se.silverlock.org/) plugin.**

An independent GPL-3.0 fork built on [Fallout 4 Community Shaders](https://github.com/northaxosky/fallout4-community-shaders) and [Skyrim Community Shaders](https://github.com/community-shaders/skyrim-community-shaders).

<br>

[![CI](https://img.shields.io/github/actions/workflow/status/modred522/fallout4-community-shaders/pr.yml?branch=main&style=for-the-badge&label=CI&logo=githubactions&logoColor=white)](https://github.com/modred522/fallout4-community-shaders/actions/workflows/pr.yml)
[![License](https://img.shields.io/badge/license-GPL--3.0--or--later-blue?style=for-the-badge)](LICENSE)

[![Fallout 4](https://img.shields.io/badge/Fallout%204-OG%20%7C%20NG%20%7C%20AE-3a7d44?style=for-the-badge)](https://www.nexusmods.com/fallout4)
[![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C?style=for-the-badge&logo=cplusplus&logoColor=white)](xmake.lua)
[![Platform](https://img.shields.io/badge/platform-Windows%20x64-0078D6?style=for-the-badge&logo=windows&logoColor=white)](#-building-from-source)

<sub>[Overview](#architecture--major-systems) · [Assets & Packs](#assets--optional-packs) · [Install](#installation) · [Features](#features) · [Configuration](#feature-activation) · [In-Game Menu](#in-game-menu) · [Building](#building-from-source) · [Compatibility](#compatibility-notes) · [License](#license--attribution)</sub>

</div>

> [!IMPORTANT]
> **Standalone Plugin (`CommonwealthShaders.dll`)**
> Commonwealth Shaders ships with independent paths so it never collides with other shader installations: plugin binary `CommonwealthShaders.dll`, offline mesh baker `CWMeshBaker.exe`, settings folder `Data\F4SE\Plugins\CommonwealthShaders\`, shader cache `Data\CommonwealthShadersCache\`, and log file `Documents\My Games\Fallout4\F4SE\CommonwealthShaders.log`.
>
> **Mutual Exclusion**: Do **not** run official `FO4CommunityShaders.dll` alongside `CommonwealthShaders.dll` — both hook the same Fallout 4 rendering sites. If both are detected, Commonwealth Shaders skips its render hooks cleanly and logs the conflict in `CommonwealthShaders.log` (per-module conflicts are also shown on each affected module page). Please report bugs exclusively in [this repository's Issues](https://github.com/modred522/fallout4-community-shaders/issues).

---

## Architecture & Major Systems

Commonwealth Shaders builds upon the Fallout 4 D3D11 shader substrate (`northaxosky/fallout4-community-shaders`) and a pinned shared shader snapshot (`vendor/community-shaders-shared/`) to provide a unified, physically based rendering pipeline across all Fallout 4 editions:

### 1. Physical Rendering & Atmospheric Subsystems
- **Sky & Atmosphere**: Hillaire 2020 physical sky LUTs, single-layer 3D volumetric clouds with Jendersie & d'Eon droplet scattering + 4-octave multiple scattering, upper-altitude cloud genera, light-space Beer Shadow Map 3D crepuscular rays, physical height fog & froxel volumetrics (including room-scale interior volumetrics), Van Rhijn night airglow, volumetric in-cloud storm lightning, and procedural 3D branching lightning bolts.
- **Unified PBR, Parallax & Translucency**: Metallic-roughness multi-scattering GGX pipeline (`VanillaPBR`) supporting L0 vanilla materials, L1 zero-JSON `*_orm.dds` / `*_pbr.dds` textures, and L2 `Data\PBRMaterials\*.json` overrides (ClearCoat, Fuzz, Subsurface, per-layer terrain PBR, 3D POM, and height-blended terrain contact), paired with dual-pass `Translucency` (`thin` / `solid` / `fabric` glass and sheer cloth). See [docs/PBR_ASSET_GUIDE.md](docs/PBR_ASSET_GUIDE.md).
- **Real-Time Global Illumination, Reflections & Optional DXR 1.1 (`GlobalIllumination`, `ScreenSpaceReflections`, `RayTracing`)**: 3-cascade DDGI indirect lighting with solid-voxel anti-wall-leak occlusion and near-field trace, multi-pass Hi-Z `ScreenSpaceReflections`, and optional D3D12 DXR 1.1 hardware ray tracing (`RayTracing`: soft sun/local shadows, multi-bounce RTGI, GGX reflections, and world-space radiance cache).
- **Tactical Optics (`TacticalOptics`)**: Physical Gen 3+ low-light night vision (P43 Green / P45 White) and LWIR thermal imaging (White-Hot, Black-Hot, Ironbow, ENVG-B Fusion) with seamless vanilla night-vision IMAD replacement.
- **Physical Precipitation & Surface Wetness (`WetnessEffects`)**: GPU-instanced dual-shell 3D rain streaks, world-locked ground/roof/water impact splashes, distant volumetric rain curtains, physically based deferred surface wetness (Lagarde porosity darkening + water-film Fresnel sheen), standing puddles, 4-layer concentric raindrop ripples, wind ripples, and all-weather roof/eave occlusion.
- **Physical Ocean, Rivers & 3D Splashes (`WaterEffects` & `UnifiedWater`)**: Single Layer Water optics, 512×512 full-spectrum GPU FFT ocean swells with D3D11 hardware tessellation and private self-depth Z-buffer, non-repetitive 3D Cnoidal shoreline surf, universal WHC2 watershed routing & 6-level GPU multigrid river flow, 3-phase flow-advected river surface/optics/foam, 512×512 60 Hz interactive wading ripples, chromatic caustics, and persistent GPU 3D water splashes.
- **Skin, Hair & Foliage**: Pre-integrated terminator, Burley skin subsurface scattering, micro-normal relief, specular antialiasing, regional facial roughness, dual-lobe specular, anisotropic hair specular, TwoSidedBxDF backlit leaf transmission, hemisphere `GrassLighting`, and native 256×256 spring-damper 2D grass/shrub bend and wind fields.
- **Post Processing & Camera Optics**: Physically calibrated auto exposure, Exposure Fusion local exposure, fused half-res bloom, physical lens flare & DoF, ACES / GT7 tonemapping, open-license creative film LUTs, `ISGamma` LUT decoupling (`GameLUT = 0`), and day/night weather grading.

### 2. GPU-Driven Scene Engine & High-FPS Physics Uncap
- **`SceneEngine` + `CWMeshBaker.exe`**: Load-order-aware offline meshlet, grass, and distant-terrain baker paired with GPU-driven visibility culling, unified PBR G-Buffer batching, distant foliage/grass, and unified distant terrain PBR.
- **`HighFpsPhysicsFix`**: Built-in Havok/engine-timing decoupling removing Fallout 4's vanilla 60 FPS physics speed-up cap.

### 3. Four-Layer Physical Weather Core
- Driven by `src/World/Weather/*` and six modular weather packs (`Fallout4`, `DLCCoast`, `DLCNukaWorld`, `NAC`, `Review`, `Templates`) enforcing a strict one-way physical data flow (`Game Records -> Physical Weather Description -> Physical Rendering -> Artistic Overrides`) with full decoupling from third-party weather mods.

### 4. Cross-Edition Single-DLL Support
- One binary targets Fallout 4 **1.11.240 (AE)** and **1.10.163 (OG)** (live-tested and backed by offline AE & OG stock-shader identity and feature-shader compile verification suites), with **1.10.984 (NG)** wired via Address Library as experimental/untested.

---

## Assets & Optional Packs

All core shader assets are generated reproducibly by the open-source scripts in `scripts/assets/` and shipped directly in this repository under GPL-3.0-or-later / open licenses (see [ATTRIBUTION.md](ATTRIBUTION.md) for full provenance):

| Asset Group | Path (relative to `Data\`) | Distribution |
|---|---|---|
| **3D Volumetric Cloud Volumes** | `Shaders\FO4\Atmosphere\CloudVolumes\` (4 DX10 `.dds` files) | Included in repository & main release (`scripts/assets/generate_cloud_volumes.py`) |
| **Precipitation, Puddle & Ripple Maps** | `Shaders\FO4\WetnessEffects\Assets\` (11 DX10 `.dds` files) | Included in repository & main release (`scripts/assets/generate_rain_assets.py`) |
| **Ocean, River, Caustics & Splash Maps** | `Shaders\FO4\WaterEffects\Assets\` (12 DX10 `.dds` files) | Included in repository & main release (`scripts/assets/generate_water_luts.py` & `scripts/assets/water/`) |
| **Creative Film LUTs & Panel Fonts** | `F4SE\Plugins\CommonwealthShaders\{PostProcessing\LUTs,Fonts}\` | Included in repository & main release (MIT G'MIC LUTs; SIL OFL 1.1 Noto Sans/Serif SC subsets) |
| **Upper-Altitude Cloud Sheets** *(optional)* | `Shaders\FO4\Atmosphere\HighClouds\` (12 `.png` + `CREDITS.md`) | Included in official release builds (CC0 / CC-BY 4.0 + AI-assisted zenith sheets; skipped cleanly when absent) |
| **Upscaling & Frame Gen Runtimes** *(optional)* | `Shaders\Upscaling\Streamline\` (NVIDIA Streamline/DLSS/Reflex, AMD FidelityFX, optional DX12 Agility SDK) | Separate optional runtime pack (`CommonwealthShaders_UpscalingRuntimes_v*.zip`) or staged locally via `scripts/fetch-sdks.ps1` under vendor licenses. **Not required** for the main pack, DXR 1.1, or `SceneEngine`: all 23 SM6.6 `.dxil` shaders are precompiled in the main pack (`dxcompiler.dll` is dev-only) and missing `D3D12Core.dll` falls back automatically to the OS system `d3d12.dll` on Windows 10 20H1+ / Windows 11. |

---

## Requirements

| | |
|---|---|
| **Game** | Fallout 4 **1.11.240 (AE)** or **1.10.163 (OG)** (verified); **1.10.984 (NG)** experimental/untested. |
| **[Fallout 4 Script Extender (F4SE)](https://f4se.silverlock.org/)** | Required. |
| **[Address Library for F4SE](https://www.nexusmods.com/fallout4/mods/47327)** | Required. |
| **[Addictol](https://www.nexusmods.com/fallout4/mods/84214)** | Recommended engine stability & bug-fix patch. |

---

## Installation

1. Install the main release archive (`CommonwealthShaders_v*.zip`) via MO2 or Vortex (or build from source using [CONTRIBUTING.md](CONTRIBUTING.md)).
2. *(Optional)* Install the separate `CommonwealthShaders_UpscalingRuntimes_v*.zip` pack if you plan to enable DLSS, FSR 3/4, or Frame Generation.
3. Remove official `FO4CommunityShaders.dll` if previously installed (mutually exclusive).
4. Launch Fallout 4 through F4SE and press **`Shift+F2`** in-game to open the built-in configuration panel.
5. *(Optional)* Run `Data\F4SE\Plugins\CommonwealthShaders\CWMeshBaker.exe` against your load order to bake distant mesh/grass/terrain caches for `SceneEngine`.

Report issues through [this repository's Issues](https://github.com/modred522/fallout4-community-shaders/issues) with `Documents\My Games\Fallout4\F4SE\CommonwealthShaders.log` and `Data\F4SE\Plugins\CommonwealthShaders\CommonwealthShaders.toml` attached.

---

## Features

| Feature | Purpose |
|---|---|
| **Atmosphere** | Physical sky & atmospheric scattering, 3D volumetric clouds & upper genera, 3D Beer Shadow Map crepuscular rays, physical height & froxel fog, interior volumetrics, and dynamic 3D storm lightning. |
| **Post Processing** | Physically calibrated auto exposure, local exposure, fused half-res bloom, physical lens flare & DoF, ACES / GT7 tonemapping, open-license creative film LUTs, `ISGamma` decoupling, and day/night weather grading. |
| **Global Illumination** | Real-time 3-cascade DDGI indirect lighting with solid-voxel wall occlusion and near-field trace. |
| **Screen Space Reflections** | Multi-pass Hi-Z SSR with color pyramid, temporal resolve, two-pass spatial denoising, and separate water/deferred passes. |
| **Wetness Effects** | Physical porous surface wetness, standing puddles, 4-layer raindrop & wind ripples, GPU-instanced 3D rain streaks/splashes/curtains, and all-weather roof occlusion. |
| **Water Effects & Unified Water** | Single Layer Water optics, 512×512 GPU FFT ocean waves with 3D hardware tessellation, 3D Cnoidal shoreline surf, universal river flow, 3-phase river optics & foam, 60 Hz interactive wading ripples, 3D splashes, chromatic caustics, and distant unified water. |
| **PBR, Parallax & Translucency** | Unified Metallic-Roughness multi-scattering GGX (`VanillaPBR`: L0 / L1 `*_orm.dds` / L2 sidecar JSON), object & terrain 3D POM, ClearCoat / Fuzz / Subsurface, and dual-pass `thin` / `solid` / `fabric` glass shading. |
| **Skin, Hair & Foliage** | Burley skin SSS with micro-normals, anisotropic hair specular, TwoSidedBxDF backlit leaves, hemisphere `GrassLighting`, and native 256×256 spring-damper 2D grass/shrub bend & wind fields. |
| **Scene Engine & High-FPS Physics** | GPU-driven meshlet rendering, distant grass & unified distant terrain PBR (`CWMeshBaker.exe`), and unlocked high-FPS physics timing. |
| **Ray Tracing (Optional)** | D3D12 DXR 1.1 hardware ray-traced sun/local soft shadows, multi-bounce RTGI, GGX reflections, and surface-anchored radiance cache (default `load = false`). |
| **Tactical Optics** | Physical Gen 3+ night vision (P43/P45) and LWIR thermal / ENVG-B Fusion optics with seamless vanilla night-vision replacement. |
| **Shadows & Terrain** | Contact shadows (`ScreenSpaceShadows`), long-range heightmap shadows (`TerrainShadows`), physical sun soft shadows (`PhysicalShadows`), stochastic `TerrainVariation`, height-driven `TerrainBlending`, and `LODBlending`. |
| **Screen Space GI / Skylighting / Cubemaps / IBL** | VB-GTAO + bent-normal GI, GPU occluder skylighting, real-time environment cubemaps, and spherical-harmonics ambient lighting. |
| **Light Limit Fix** | Clustered forward lighting & local shadows for smoke, fire, rain, glass, and water, plus inverse-square physical falloff for authored [light TOML files](features/LightLimitFix/README.md). |
| **Sky Sync & Shader Fixes** | Celestial sun/moon/godray synchronization with Weather Core, plus always-active stock-shader fixes. |
| **Upscaling, Frame Generation & HDR** | TAA, FSR 3/4, DLSS, Multi Frame Generation, NVIDIA Reflex / AMD Anti-Lag 2, Motion Vector Fixes, and HDR10 output (`HDRDisplay`). |
| **Diagnostics & Tooling** | Real-time FPS & GPU pass profiler (`PerformanceOverlay`), in-game RenderDoc capture (`RenderDoc`), and optional [DevBench](https://github.com/northaxosky/bethesda-devbench) automation bridge (`RemoteControl`). |

---

## Feature activation

Settings live in `Data\F4SE\Plugins\CommonwealthShaders\CommonwealthShaders.toml`, created on first launch (in MO2, under Overwrite) and preserved across updates:

```toml
[features.ScreenSpaceShadows]
load = true
```

Feature loading is evaluated **at startup** — restart the game after toggling modules on or off. Parameters of already-loaded features update live in-game.

---

## Shader compilation

Shaders compile once on first launch (or after a shader update) and are cached in `Data\CommonwealthShadersCache\`. When compilation takes longer than a second, Continue, Load, and New Game wait behind the main menu spinner with a progress badge.

Set `background_compilation = true` under `[shader_cache]` to enter the game while shaders compile in the background (uncompiled variants render as stock until ready).

---

## In-game Menu

Press `Shift+F2` in game to open the native built-in panel (rebindable on the **Panel** page; no external UI mod required).

- Search settings by English or Chinese name, pinyin, or config key.
- Click any numeric value to type directly, hold `Shift` while dragging for fine adjustments, and right-click a row to restore its default.
- **Changed** lists every setting that differs from its default.
- Only `Shift+F2` is bound globally by default; toggling the performance readout and comparing with vanilla are right inside the panel (hold `Space` while the panel is open to peek at the scene).

---

## Building from source

See [CONTRIBUTING.md](CONTRIBUTING.md) for prerequisites, vendored shared shader layout, building (`CommonwealthShaders` & `CWMeshBaker`), testing, and creating release packages (`scripts/build_release_package.py`).

---

## Compatibility notes

- **Official `FO4CommunityShaders.dll`**, **ENB**, and standalone **Cloud Shadows (Asciim0v)** are unsupported and mutually exclusive (when detected, all Commonwealth Shaders hooks are skipped cleanly).
- Overlapping standalone plugins (`MotionVectorFixes`, `DynamicCubemapF4`, `Upscaling`, `Fallout4Upscaler` (OG), `AAAFrameGeneration`, `FO4Isotope`, `RenoDX`, `DrawCallsReducer`, `HighFPSPhysicsFix`) are detected automatically: Commonwealth Shaders yields the overlapping feature cleanly and shows the reason on the affected module page and in `CommonwealthShaders.log`.
- **NAC X**: Built-in `Weather/NAC.toml` adapts NAC X weathers automatically; keep any third-party post-FX cleanup in a separate companion ESP rather than modifying Commonwealth Shaders.
- **TrueThroughScope (TTS) & FakeThroughScope (FTS)**: Supported via the private `F4SE\Plugins\CommonwealthShaders\FO4CommunityShaders.dll` compatibility marker loaded automatically at runtime.
- **DX12 Agility SDK & `dxcompiler.dll` are optional**: All SM6.6 `.dxil` binaries are shipped precompiled in the main pack (`dxcompiler.dll` is only needed for live developer shader reload), and missing `D3D12Core.dll` transparently falls back to Windows' system `d3d12.dll`.
- Linux/Proton requires a Windows 10 `d3dcompiler_47.dll` in the prefix's `system32` or next to `Fallout4.exe`.
- **Fallout 4 OG (1.10.163) on Windows**: remove any legacy `d3dcompiler_47.dll` (`6.3.9600.16384`) left next to `Fallout4.exe` so Windows loads its modern system compiler. On NVIDIA RTX 20/30/40/50-series GPUs, disable vanilla NVIDIA Weapon Debris (`bNVFlexEnable=0`, `bNVFlexInstanceDebris=0`, `bNVFlexDrawDebris=0` in `Fallout4Prefs.ini`).
- Upscaling (except TAA) and frame generation require a DX12-capable GPU and borderless windowed mode.
- ReShade (standard `dxgi.dll` install) works with Upscaling and Frame Generation (`RESHADE_DEPTH_INPUT_IS_REVERSED=0`).

---

## License & Attribution

Licensed under **GPL-3.0-or-later** with the project [Modding and Linking Exceptions](EXCEPTIONS.md). See [LICENSE](LICENSE) for the full text and [ATTRIBUTION.md](ATTRIBUTION.md) for upstream credits, third-party library licenses, and bundled open-license asset provenance.

The panel's fonts (`PanelSans` and `PanelSerif`) are subsetted from Noto Sans SC and Noto Serif SC by `scripts/make-panel-fonts.py` under the [SIL Open Font License 1.1](package/F4SE/Plugins/CommonwealthShaders/Fonts/OFL.txt).
