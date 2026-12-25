<div align="center">

# Fallout 4 Community Shaders

**Modern rendering features for Fallout 4, built as an open
[F4SE](https://f4se.silverlock.org/) plugin.**

Based on [Skyrim Community Shaders](https://github.com/community-shaders/skyrim-community-shaders).

<br>

[![CI](https://img.shields.io/github/actions/workflow/status/northaxosky/fallout4-community-shaders/pr.yml?branch=main&style=for-the-badge&label=CI&logo=githubactions&logoColor=white)](https://github.com/northaxosky/fallout4-community-shaders/actions/workflows/pr.yml)
[![Version](https://img.shields.io/github/v/release/northaxosky/fallout4-community-shaders?include_prereleases&sort=semver&display_name=tag&style=for-the-badge&label=version)](https://github.com/northaxosky/fallout4-community-shaders/releases)
[![License](https://img.shields.io/badge/license-GPL--3.0--or--later-blue?style=for-the-badge)](LICENSE)

[![Fallout 4](https://img.shields.io/badge/Fallout%204-OG%20%7C%20NG%20%7C%20AE-3a7d44?style=for-the-badge)](https://www.nexusmods.com/fallout4)
[![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C?style=for-the-badge&logo=cplusplus&logoColor=white)](xmake.lua)
[![Platform](https://img.shields.io/badge/platform-Windows%20x64-0078D6?style=for-the-badge&logo=windows&logoColor=white)](#-building-from-source)

<sub>[Fork Diff](#differences-from-upstream-main) · [Missing Assets](#missing-third-party-assets) · [Install](#installation) · [Features](#features) · [Activation](#feature-activation) · [Shaders](#shader-compilation) · [In-game Menu](#in-game-menu) · [Building](#building-from-source) · [Compatibility](#compatibility-notes) · [License](#license)</sub>

</div>

> [!WARNING]
> **Custom Fork (`custom` branch)**
> This branch is a personal fork of [northaxosky/fallout4-community-shaders](https://github.com/northaxosky/fallout4-community-shaders), synced with upstream `main` through commit `cc31b08b` (including all `extern/*` submodules). Features on this branch are under active development and testing. Please report issues specific to this fork in [this repository's Issues](https://github.com/modred522/fallout4-community-shaders/issues) rather than the upstream tracker.

> [!IMPORTANT]
> ### Missing Third-Party Assets
>
> Due to copyright and licensing restrictions, this Git repository contains **source code, shader source, and configuration files only**. It **excludes** the optional third-party runtime binary/texture asset packs listed below. If you want to enable the corresponding visual modules, you must legally obtain or author these assets yourself and place them under the matching `Data\` directories (**do not commit copyrighted or incompatible-license assets to Git**):
>
> | Target Path (relative to `Data\`) | Files | Purpose & Source |
> |---|---|---|
> | `Shaders\FO4\Atmosphere\UDSClouds\` | `uds_cells_128_rgba8.uvol`<br>`uds_cells_32_r8.uvol`<br>`uds_cloud_profile_64x256_rgba8.uvol`<br>`uds_formation_256x256x128_rg8.uvol` | **Volumetric cloud volume textures** required by `Atmosphere` volumetric clouds. Convert/extract from a legally owned copy of Unreal Engine's **Ultra Dynamic Sky (UDS)** plugin. |
> | `Shaders\FO4\Atmosphere\HighClouds\` | `ac_andes.png`, `ac_sheet.png`, `ac_soft.png`, `ac_thin.png`,<br>`as_smooth.png`, `as_striated.png`, `cc_grains.png`, `cc_undulatus.png`,<br>`ci_fibratus.png`, `ci_uncinus.png`, `cs_fibratus.png`, `cs_nebulosus.png` | **Tiling high-altitude cloud textures** (R: cloud coverage, G: internal shading) used by `Atmosphere` high clouds. Excluded due to CC BY-SA / third-party texture licensing constraints; supply your own compatible tiling cloud textures. |
> | `Shaders\FO4\WetnessEffects\Assets\` | `curtain_mask.uvol`, `curtain_noise_128.uvol`, `glimmer_32.uvol`,<br>`puddle_mask.uvol`, `puddle_rain_ripple.uvol`, `puddle_wind.uvol`,<br>`rain_focus.uvol`, `rain_outfocus.uvol`, `splash_dot.uvol`,<br>`splash_droplets.uvol`, `splash_scale.uvol` | **Physical rain, puddle, and ripple textures** used by `WetnessEffects` precipitation and puddle effects. Convert/extract from a legally owned copy of Unreal Engine's **Easy Rain** asset pack. |
> | `Shaders\FO4\WaterEffects\Assets\` | `WaterDetailNormals.dds`, `WaterVoronoiLut.dds`, `WaterSeaCurrentNoise.dds`, `WaterWindNoise.dds`,<br>`WaterFoamTile.dds`, `WaterCnoidalLut.dds`, `WaterCausticsEW.dds`,<br>`WaterRiverDetailWave.dds`, `WaterRiverFoamNSH.dds`,<br>`WaterSplashFoam.dds`, `WaterSplashFlipbook.dds`, `WaterSplashDrop.dds` | **Ocean detail, whitecap lace, Cnoidal surf & caustics textures** (**EasyWaterscape**), plus **3-phase river surface/foam & 3D splash sprite textures** (**FluidFlux**) used by `WaterEffects`. Convert/extract from legally owned copies of those UE plugins. Without them, ocean waves run cleanly in pure-FFT fallback, river optics/ripples fall back cleanly, and 3D water splashes run with procedural fallback (zero errors). |
>
> Without these optional third-party asset packs, the plugin still compiles and runs normally, and all other features work unaffected.

---

## Differences from Upstream `main`

Summary of changes on this `custom` branch relative to [northaxosky/fallout4-community-shaders](https://github.com/northaxosky/fallout4-community-shaders) (`main @ cc31b08b`; all `extern/*` submodules match upstream):

### 1. Six Custom / Reworked Rendering Features
- **Atmosphere (Physical Sky, Volumetric Clouds & Dynamic Lightning)**: Physical sky and atmospheric scattering, single-layer UDS volumetric clouds and high clouds, 3D volumetric light shafts, physical fog, physical night sky / Van Rhijn airglow, volumetric intra-cloud lightning, and 3D branching lightning; fully absorbs and replaces upstream's standalone `CloudShadows`.
- **PostProcessing (Physical Auto Exposure & Tonemapping)**: Physically calibrated auto exposure (smooth low-EV metering, luminance-driven night curve, and 6-axis exterior exposure floor), UE 5.6 Exposure Fusion local exposure, fused half-resolution bloom, 1-LSB TPDF SDR dithering, tonemapping (ACES / GT7, etc.), `ISGamma` 16³ LUT decoupling (`GameLUT = 0` by default), and day/night weather grading split.
- **ScreenSpaceReflections (Multi-Pass Hi-Z SSR)**: Rewritten SSR pipeline with conservative Hi-Z ray marching, scene color pyramid, temporal resolve, two-pass spatial denoising, separate water and deferred passes, smooth-surface extension, and debug views.
- **WetnessEffects (Physical Precipitation & Deferred Surface Wetness)**: Physical rain (streaks, splashes, curtains), eave/roof occlusion, natural dry/wet surface transitions, standing puddles, rain ripples, and wind ripples, integrated with `Atmosphere`, `DynamicCubemaps`, and `SSR`.
- **WaterEffects (Physical Ocean, Universal River Flow, Interactive Ripples & 3D Splashes)**: Reworked Single Layer Water optics, 512×512 full-spectrum GPU FFT ocean waves with D3D11 hardware tessellation and private self-depth Z-buffer, non-repetitive 3D Cnoidal shoreline breaking waves (with vanilla 2D shore-wave suppression), universal WHC2 watershed routing & 6-level GPU multigrid river flow, FluidFlux 3-phase clear river waves/optics/foam, 512×512 60 Hz world-space GPU interactive wading ripples, and persistent GPU 3D water splashes (optional third-party `.dds` assets degrade gracefully).
- **SubsurfaceScattering / Skin (Reworked Skin Rendering)**: Expands upstream SSS with pre-integrated terminator, Burley scattering, micro-normal relief, specular antialiasing, sheen, ear transmission, regional facial roughness zones, and dual-lobe specular.

### 2. Four-Layer Physical Weather Core
- Adds `src/World/Weather/*` and six weather pack configs (vanilla `Fallout4`, `DLCCoast`, `DLCNukaWorld`, `NAC`, `Review`, and `Templates`), built around a strict one-way data flow (`Game Records -> Physical Weather Description -> Physical Rendering -> Artistic Overrides`), replacing upstream's legacy `WeatherVariableRegistry`.
- `SkySync`, `IBL`, `DynamicCubemaps`, `Skylighting`, `TerrainShadows`, `ScreenSpaceShadows`, and `UnifiedWater` are integrated with physical sky reflections, zenith occlusion, and weather descriptions.
- Strictly decoupled from third-party weather mods (such as NAC X): removing legacy 2D texture lightning or conflicting post-processing is handled in separate companion ESPs rather than inside Community Shaders.

### 3. Feature Cleanup & Menu Consolidation (`29 -> 16` Feature Pages)
- **Removed two upstream features**: `CloudShadows` (merged into `Atmosphere`) and `CSEditor` (replaced by the custom Weather override editor and review tools).
- **Consolidated feature menu**: Companion/secondary features are hosted inside their primary feature pages (e.g., `HairSpecular` under **Material** alongside **Skin** and **Next-Gen Foliage**), while `ShaderFixes` runs automatically as core infrastructure without taking a menu page.

### 4. Core Pipeline, Shader Slot Remapping & Policy Differences
- **Shader slot remapping**: Remaps upstream `GBufferViews` (`t69-t72`) and `HairSpecular` (`t73`) to `t78-t82` to avoid colliding with `Skin` (`t70-t74`).
- **Intentional upstream skips**: Preserves `DynamicCubemaps` `t39-t41` and specular visibility outputs for `SSR` and `WetnessEffects`; skips upstream's `HDRDisplay` sun highlight boost to avoid interfering with physical sky and exposure metering.
- **Native Foliage Overhaul replaces upstream `GrassCollision`**: `Foliage` (Phase F1–F2) provides UE 5.7 TwoSidedBxDF leaf transmission, hemisphere `GrassLighting`, and a native 256×256 bitwise-wrapped spring-damper 2D vector bend field for grass, shrubs and low branches; legacy `GrassCollision` has been removed. Synced `HairSpecular` remains opt-in.

### 5. Fallout 4 OG (`1.10.163`) Hardening & Startup Diagnostics
- Fixes `F4SEPlugin_Query` version packing (`Plugin::VERSION.pack()`) and cleanly rejects the Creation Kit and unsupported legacy builds.
- Extends the compatibility plugin scanner to detect legacy OG plugins that export only `F4SEPlugin_Query` / `F4SEPlugin_Load` (including standalone `Fallout4Upscaler`).
- Extends the legacy `d3dcompiler_47.dll` (`< 10.x`, such as `6.3.9600.16384` left next to `Fallout4.exe`) path warning to native Windows.
- Expands startup diagnostics for runtime edition/version (`OG/NG/AE`), call-site anchor resolution, and byte-patch failures.
- Verified offline against both `StockShaderIdentityOG` and `FeatureShaderCompileOG` gates in addition to AE gates, and verified live on an isolated Fallout 4 OG `1.10.163` + F4SE `0.6.23` installation (full visual features + graceful degradation without optional local assets).

---

## Requirements

| | |
|---|---|
| **Game** | Fallout 4 **1.11.240** (AE), **1.10.984** (NG) or **1.10.163** (OG). |
| **[Fallout 4 Script Extender (F4SE)](https://f4se.silverlock.org/)** | Required. |
| **[Address Library for F4SE](https://www.nexusmods.com/fallout4/mods/47327)** | Required. |
| **[Addictol](https://www.nexusmods.com/fallout4/mods/84214)** | Recommended. All-in-one engine patch (stability, performance, bug fixes) by Dear-Modding-FO4 (includes me), the maintainers of the CommonLibF4 fork this plugin builds on. |

---

## Installation

For this `custom` branch, [build from source](#building-from-source) and install the staged output with your mod manager (plus any optional third-party runtime assets listed under [Missing Third-Party Assets](#missing-third-party-assets) if you intend to use those modules). Prebuilt upstream releases are available at [upstream Releases](https://github.com/northaxosky/fallout4-community-shaders/releases). Uninstall by removing the mod.

See the [changelog](CHANGELOG.md) for upstream release history, also available in-game under **General > Changelog**.

Report issues specific to this fork through [this repository's Issues](https://github.com/modred522/fallout4-community-shaders/issues) with `Documents\My Games\Fallout4\F4SE\FO4CommunityShaders.log` attached (do not report fork-specific bugs to the upstream tracker). For general Fallout 4 Community Shaders discussion, join the [Community Shaders Discord](https://discord.com/invite/nkrQybAsyy) and use its [Fallout 4 channel](https://discord.com/channels/1080142797870485606/1553853859972124712).

---

## Features

> Features ship **inactive** and are not all fully validated. See
> [activation](#feature-activation).

| Feature | Purpose |
|---|---|
| **Atmosphere** | Physical sky and atmospheric scattering, volumetric clouds (replacing standalone Cloud Shadows), high clouds, volumetric light shafts, physical fog, precipitation, and dynamic 3D lightning. *(UDS cloud & high-cloud textures excluded; see above.)* |
| **Post Processing** | Physically calibrated auto exposure, local exposure, fused half-res bloom, tonemapping (ACES / GT7), `ISGamma` LUT decoupling, and day/night weather grading. |
| **Screen Space Reflections** | Multi-pass Hi-Z SSR with color pyramid, temporal resolve, two-pass spatial denoising, separate water and deferred passes, and smooth-surface extension. |
| **Wetness Effects** | Physical dry/wet surface transitions, puddles, rain ripples, wind ripples, rain streaks/splashes/curtains, and roof occlusion. *(Rain/puddle `.uvol` assets excluded; see above.)* |
| **Skin / Subsurface Scattering** | Pre-integrated terminator, Burley scattering, micro-normal relief, specular antialiasing, sheen, ear transmission, regional facial roughness, and dual-lobe specular. |
| **Hair Specular** | Anisotropic tangent-shifted hair specular and self-shadowing (hosted under **Skin & Hair**, opt-in). |
| **Vanilla PBR** | Physically based specular/GGX and warm-metal live reflections for vanilla materials. |
| **Screen Space Shadows** | Contact shadows and finer shadow detail. |
| **Terrain Shadows** | Long-range shadows from terrain. |
| **Sky Sync** | Sun, moon and godray lighting follow the bodies in the sky, synced with the physical Weather Core. |
| **Volumetric Shadows** | Blurred sun shadow maps that soften the sun's soft, rim, and back lighting and shadow the sun on water and effects. |
| **Terrain Variation** | Stochastic terrain texture sampling to reduce tiling, including LOD terrain and landscape-textured meshes. |
| **Terrain Blending** | Terrain blends into objects that sink into it, removing the hard seam. |
| **Next-Gen Foliage** | UE 5.7 TwoSidedBxDF per-pixel backlit leaf transmission (BC7 `_s.B` leaf/twig separation + BC5 fallback), anti-flicker Alpha-Test, canopy vertex AO fix, world-space autumn color variation, hemisphere `GrassLighting`, and native 256×256 bitwise-wrapped spring-damper 2D vector bend field for grass, shrubs and low branches (replaces legacy Grass Collision). |
| **Extended Materials** | Parallax on objects and terrain, with sun parallax shadows; object parallax needs a height map in the specular texture's alpha. |
| **LOD Blending** | LOD terrain and object brightness and gamma matching, optional terrain vertex-color removal. |
| **Screen Space GI** | Ambient occlusion and indirect lighting. |
| **Skylighting** | Scales ambient light and reflections by how much sky a surface can see, powered by a GPU Occluder Scene. |
| **Light Limit Fix** | Smoke, fire, glow, rain and water receive every nearby light, with portal-strict lights bound to rooms and a clustered light count debug view; physically based inverse-square falloff for lights authored in [light TOML files](features/LightLimitFix/README.md), with converting unauthored lights opt-in. |
| **Dynamic Cubemaps** | Reflections that respond to the surrounding scene. |
| **Image Based Lighting** | Ambient light and fog tint from environment and sky cubemaps; requires Dynamic Cubemaps. |
| **Water Effects** | Physically based Single Layer Water optics, 512×512 GPU FFT ocean waves, D3D11 3D hardware tessellation, 3D Cnoidal shoreline surf, universal WHC2 river flow, FluidFlux clear river surface/optics/foam, 512×512 60 Hz GPU interactive wading ripples, persistent GPU 3D water splashes, and wave-coupled chromatic caustics. *(Optional EasyWaterscape / FluidFlux `.dds` assets excluded; see above.)* |
| **Unified Water** | Distant water matches near water; placed water keeps vanilla distance rendering. |
| **Motion Vector Fixes** | Motion-data corrections for temporal rendering. |
| **Shader Fixes** | Core stock-shader bug fixes (always active as infrastructure, no separate menu page). |
| **Upscaling** | TAA, FSR 3/4, and DLSS. |
| **Frame Generation** | FSR 3/4, DLSS, and supported Multi Frame Generation modes. |
| **HDR Display** | HDR10 output with configurable paper white and peak brightness; needs borderless windowed mode and Windows HDR on at launch. |
| **Performance Overlay** | FPS, frame-time, and latency graphs, plus per-feature GPU timings. |
| **RenderDoc** | In-game frame capture for debugging. |
| **Remote Control** | Drives Community Shaders from AI assistants and scripts through the [DevBench](https://github.com/northaxosky/bethesda-devbench) plugin. |

The menu's **Weather** page, always there, picks and holds the weather, sets the time of day, steps through a review sequence of weathers and hours, and edits per-weather overrides of feature settings.

---

## Feature activation

Every feature starts inactive and is opt-in. Settings live in `Data\F4SE\Plugins\FO4CommunityShaders\FO4CommunityShaders.toml`, created on first launch (in MO2, under Overwrite) and kept across updates. Uncomment a line to change it, or use the in-game menu:

```toml
[features.ScreenSpaceShadows]
load = true
```

Feature loading is evaluated **at startup**—restart the game after enabling or disabling features. Settings for already-loaded features can be adjusted live in-game.

The menu writes only changed values. Reset restores each setting's commented default.

---

## Shader compilation

Shaders compile at startup when they are not already cached, such as on first launch or after an update that changes them. When compilation takes over a second, Continue, Load, and New Game wait behind the main menu's loading spinner until it finishes, and a badge in the corner shows the progress.

Set `background_compilation = true` under `[shader_cache]` to play while shaders compile instead. It applies at the next launch, and shaders not yet compiled render as stock. Loads that bypass the main menu, such as the console `load` command or autoload mods, are never held and render stock shaders until compilation finishes.

---

## In-game Menu

Press `Shift+F2` in game to open the panel; another key can be chosen on its **Panel** page. No other mod is needed.

- Search finds settings by name in English or Chinese, by pinyin, and by config key.
- Click a number to type it, hold `Shift` while dragging for fine steps, and right-click a row to restore its default.
- **Changed** lists every setting that differs from its default.
- `Shift+F3` compares with vanilla, holding `Space` hides the panel, and `F10` shows the performance readout.

Changes save to the TOML file by themselves; the file can also be edited by hand.

---

## Building from source

See [CONTRIBUTING.md](CONTRIBUTING.md) for setup, building, testing, and deployment.

---

## Compatibility notes

- ENB and standalone Cloud Shadows (Asciim0v) are unsupported.
- Conflicting mods turn off the CS features they overlap; Home > Compatibility lists them.
- Native HDR mods (RenoDX, Special K HDR) are unsupported with Upscaling or Frame Generation and untested otherwise.
- Linux/Proton needs a Windows 10 `d3dcompiler_47.dll` in the prefix's `system32` or next to `Fallout4.exe`; Proton's built-in compiler cannot build the shaders.
- **Fallout 4 OG (1.10.163) on Windows**: remove any legacy `d3dcompiler_47.dll` (e.g. `6.3.9600.16384`) left in the game root directory next to `Fallout4.exe` so Windows 10/11 loads its modern system compiler; otherwise feature shaders will fail to compile. On NVIDIA RTX 20/30/40/50-series GPUs, also disable vanilla NVIDIA Weapon Debris (`bNVFlexEnable=0`, `bNVFlexInstanceDebris=0`, `bNVFlexDrawDebris=0` in `Fallout4Prefs.ini`) to avoid OG engine hangs/crashes.
- Upscaling requires a DX12-capable GPU. DLSS requires compatible NVIDIA RTX hardware.
- FSR 4 requires compatible AMD Radeon hardware.
- Upscaling (except TAA) and frame generation require borderless windowed mode.
- ReShade (standard `dxgi.dll` install) works with Upscaling and Frame Generation: effects apply before the UI, appear in generated frames, and get non-reversed depth (`RESHADE_DEPTH_INPUT_IS_REVERSED=0`).
- Upscaling methods can change while playing, and switching may briefly pause rendering; frame generation on/off and its method need a restart.
- Terrain Shadows ships heightmaps for the base-game and DLC worldspaces; other worldspaces need an xLODGen height map export.
- RenderDoc capture requires an installed RenderDoc, found automatically; `dll_path` overrides it.
- Remote Control registers its tools only when the DevBench plugin is installed; it runs no server of its own.

---

## License

Licensed under **GPL-3.0-or-later** with the project [Modding and Linking Exceptions](EXCEPTIONS.md). See [LICENSE](LICENSE) for the full text.

The panel's fonts, `PanelSans` and `PanelSerif`, are cut from Noto Sans SC and Noto Serif SC by `scripts/make-panel-fonts.py` and stay under the [SIL Open Font License 1.1](package/F4SE/Plugins/FO4CommunityShaders/Fonts/OFL.txt).
