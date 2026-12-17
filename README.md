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

<sub>[Overhaul Diff](#-differences-from-upstream-main--与上游主分支差异) · [Missing Assets](#-missing-third-party-assets--未入库版权资产说明) · [Install](#installation) · [Features](#features) · [Activation](#feature-activation) · [Shaders](#shader-compilation) · [In-game Menu](#in-game-menu) · [Building](#building-from-source) · [Compatibility](#compatibility-notes) · [License](#license)</sub>

</div>

> [!WARNING]
> **Overhaul Fork (`overhaul` branch) / 魔改开发分支**
> 本分支基于 [northaxosky/fallout4-community-shaders](https://github.com/northaxosky/fallout4-community-shaders) 二次开发，已同步上游 `main` 至 `cc31b08b`（含全部子模块 `extern/*`）。所有功能仍在持续迭代与测试中。

> [!IMPORTANT]
> ### ⚠️ Missing Third-Party Assets / 未入库版权资产说明（请自行获取）
>
> 出于版权与许可合规要求，本 Git 仓库**仅包含纯源码、着色器源码与配置文件**，**不包含**以下运行期二进制/贴图资产。若需启用对应特性，请用户自行通过合法渠道获取或制作并放置到游戏 `Data\` 对应目录下（**请勿将这些受版权/非兼容许可限制的资产提交入库**）：
>
> | 目标路径（相对 `Data\`） | 包含文件 | 用途与来源说明 |
> |---|---|---|
> | `Shaders\FO4\Atmosphere\UDSClouds\` | `uds_cells_128_rgba8.uvol`<br>`uds_cells_32_r8.uvol`<br>`uds_cloud_profile_64x256_rgba8.uvol`<br>`uds_formation_256x256x128_rg8.uvol` | **体积云体素资产**（Atmosphere 体积云所需）。需从您合法购买/拥有的 Unreal Engine **Ultra Dynamic Sky (UDS)** 插件体积云纹理自行转换提取。 |
> | `Shaders\FO4\Atmosphere\HighClouds\` | `ac_andes.png`, `ac_sheet.png`, `ac_soft.png`, `ac_thin.png`,<br>`as_smooth.png`, `as_striated.png`, `cc_grains.png`, `cc_undulatus.png`,<br>`ci_fibratus.png`, `ci_uncinus.png`, `cs_fibratus.png`, `cs_nebulosus.png` | **高层云平铺贴图**（Atmosphere 高层云所需，R 通道云量、G 通道明暗）。因涉及 CC BY-SA / 第三方衍生贴图许可限制未入库，请自行准备对应平铺云贴图。 |
> | `Shaders\FO4\WetnessEffects\Assets\` | `curtain_mask.uvol`, `curtain_noise_128.uvol`, `glimmer_32.uvol`,<br>`puddle_mask.uvol`, `puddle_rain_ripple.uvol`, `puddle_wind.uvol`,<br>`rain_focus.uvol`, `rain_outfocus.uvol`, `splash_dot.uvol`,<br>`splash_droplets.uvol`, `splash_scale.uvol` | **物理降雨与水洼/涟漪资产**（WetnessEffects / 降雨特效所需）。需从您合法购买/拥有的 Unreal Engine **Easy Rain** 降雨资产包自行转换提取。 |
>
> *English note*: Due to copyright and licensing restrictions, third-party binary/texture assets extracted from commercial Unreal Engine plugins (`Ultra Dynamic Sky`, `Easy Rain`) and non-CC0 `HighClouds` textures are **excluded** from this repository. Please obtain/convert them legally on your own and place them under the `Data\Shaders\...` directories listed above. Without these optional asset packs, the plugin still compiles and runs normally, and all other features work unaffected.

---

## 🔀 Differences from Upstream `main` / 与上游主分支差异

本分支相比上游 `northaxosky/fallout4-community-shaders`（`main @ cc31b08b`）的主要差异如下（`extern/*` 全部子模块与上游保持一致）：

### 1. 五大自研 / 深度重做渲染特性
- **Atmosphere（物理大气、体积云与动态雷暴）**：全新物理天空与大气散射、单层 UDS 体积云与高层云、3D 体积丁达尔光束、物理雾、动态体积云内闪电与 3D 分支闪电；并完整吸收替代了上游原有的独立 `CloudShadows`。
- **PostProcessing（后处理与自动曝光）**：自研自动曝光（平滑低 EV 测光与 6 轴室外曝光底限）、局部曝光（Local Exposure）、半分辨率融合 Bloom、色调映射（ACES / GT7 等）、`ISGamma` 16³ LUT 解耦（`GameLUT=0`）与夜间天气调色拆分。
- **ScreenSpaceReflections（多通道屏幕空间反射）**：全新重写 SSR 管线，包含 Hi-Z 追踪、场景颜色金字塔、时间解析（Temporal Resolve）、双遍空间降噪、水面与延迟表面分离追踪、光滑表面扩展与调试视图。
- **WetnessEffects（物理降雨与延迟湿润表面）**：物理降雨（雨丝/溅射/雨幕）、屋檐遮蔽、延迟湿润干湿自然过渡、积水/水洼、雨滴涟漪与风纹，并与 `Atmosphere`、`DynamicCubemaps`、`SSR` 联动。
- **SubsurfaceScattering / Skin（皮肤渲染重做）**：在上游 SSS 基础上大幅扩展预积分明暗交界、Burley 散射、微观法线与高光抗锯齿、绒毛光泽（Sheen）、耳朵透射、面部区域粗糙度分区及双叶高光。

### 2. 四层物理天气核心（Weather Core）
- 新增 `src/World/Weather/*` 与 6 份天气包配置（原版、`DLCCoast`、`DLCNukaWorld`、`NAC`、`Review`、`Templates`），采用“游戏记录 → 物理天气描述 → 物理渲染 → 艺术覆盖层”的单向数据流架构，移除了上游旧的 `WeatherVariableRegistry`。
- `SkySync`、`IBL`、`DynamicCubemaps`、`Skylighting`、`TerrainShadows`、`ScreenSpaceShadows`、`UnifiedWater` 均已与物理天空反射、天顶遮蔽及天气描述联动。
- 与第三方天气 Mod（如 NAC X）严格解耦：清理第三方 2D 闪电与冲突后处理通过独立伴生 ESP 完成，不混入 CS 本体。

### 3. Feature 整理与菜单大幅精简（29 → 16 主功能页）
- **移除 2 个上游特性**：`CloudShadows`（已并入 `Atmosphere`）与 `CSEditor`（由自研天气覆盖编辑器与审片面板替代）。
- **菜单归并**：精简 DearModdingUI 转发页并移除旧版 `Home`/`Presets`/`Advanced`/`DebugView`/`Wumbo` 多余分页；从属特性合并托管在对应主功能页下（例如 `HairSpecular` 归入 `Skin & Hair`，`GrassCollision` 归入 `Terrain & LOD`，`ShaderFixes` 作为底层基础设施静默运行不占菜单页）。

### 4. 核心管线、槽位重映射与策略差异
- **着色器槽位重映射**：为避免与 `Skin`（`t70-t74`）冲突，将上游 `GBufferViews`（`t69-t72`）与 `HairSpecular`（`t73`）重映射至 `t78-t82`。
- **跳过上游个别不兼容改动**：保留 `DynamicCubemaps` 的 `t39-t41` 与高光可见性接口供 `SSR` 与 `WetnessEffects` 读取；跳过上游 `HDRDisplay` 太阳高亮增益以避免干扰物理天空与后处理曝光。
- **实验特性默认关闭**：同步自上游的 `HairSpecular` 与 `GrassCollision` 默认保持关闭，可在菜单或 TOML 中按需开启。

### 5. Fallout 4 OG（1.10.163）适配加固与诊断增强
- 修复 `F4SEPlugin_Query` 版本号编码及编辑器/非 `1.10.163` 版本拒载保护；
- 扩展冲突扫描器以识别仅导出 `F4SEPlugin_Query` 的老 OG 冲突插件（含独立版 `Fallout4Upscaler`）；
- 为原生 Windows 环境补齐旧版 `d3dcompiler_47.dll`（`< 10.x`，如 OG 目录残留 `6.3.9600.16384`）路径告警；
- 增强启动期运行时信息、CallSite 锚点解析与字节补丁失败诊断日志；
- `StockShaderIdentityOG` 与 `FeatureShaderCompileOG` 离线门禁均已通过验证。

---

## Requirements

| | |
|---|---|
| **Game** | Fallout 4 **1.11.240** (AE), **1.10.984** (NG) or **1.10.163** (OG). |
| **[Fallout 4 Script Extender (F4SE)](https://f4se.silverlock.org/)** | Required. |
| **[Address Library for F4SE](https://www.nexusmods.com/fallout4/mods/47327)** | Required. |
| **[Addictol](https://www.nexusmods.com/fallout4/mods/84214)** | Recommended. All-in-one engine patch (stability, performance, bug fixes) by Dear-Modding-FO4 (includes me), the maintainers of the CommonLibF4 fork this plugin builds on. |
| **[DearModdingUI](https://github.com/Dear-Modding-FO4/DearModdingUI)** | Recommended. Provides the in-game menu, performance overlay, and shader compilation window. Use DearModdingUI plugin 0.2.2 (host ABI 2.2) or a later 2.x release; hosts that lack a feature do not show it, and other ABI majors are logged and ignored, leaving Community Shaders headless. |

---

## Installation

Download a package from [Releases](https://github.com/northaxosky/fallout4-community-shaders/releases) and install it with your mod manager. The **Latest** release is stable; the prerelease is the newest development build. Uninstall by removing the mod.

See the [changelog](CHANGELOG.md) for release history, also available in-game under **General > Changelog**.

Report problems through [Issues](https://github.com/northaxosky/fallout4-community-shaders/issues/new/choose) with `Documents\My Games\Fallout4\F4SE\FO4CommunityShaders.log` attached. For questions, join the [Community Shaders Discord](https://discord.com/invite/nkrQybAsyy) and use its [Fallout 4 channel](https://discord.com/channels/1080142797870485606/1553853859972124712).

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
| **Grass Collision** | Dynamic grass displacement around actors (hosted under **Terrain & LOD**, opt-in). |
| **Extended Materials** | Parallax on objects and terrain, with sun parallax shadows; object parallax needs a height map in the specular texture's alpha. |
| **LOD Blending** | LOD terrain and object brightness and gamma matching, optional terrain vertex-color removal. |
| **Screen Space GI** | Ambient occlusion and indirect lighting. |
| **Skylighting** | Scales ambient light and reflections by how much sky a surface can see, powered by a GPU Occluder Scene. |
| **Light Limit Fix** | Smoke, fire, glow, rain and water receive every nearby light, with portal-strict lights bound to rooms and a clustered light count debug view; physically based inverse-square falloff for lights authored in [light TOML files](features/LightLimitFix/README.md), with converting unauthored lights opt-in. |
| **Dynamic Cubemaps** | Reflections that respond to the surrounding scene. |
| **Image Based Lighting** | Ambient light and fog tint from environment and sky cubemaps; requires Dynamic Cubemaps. |
| **Water Effects** | Water parallax, normal mip bias anti-aliasing, and sunlight caustics on submerged surfaces. |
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

Shaders compile at startup when they are not already cached, such as on first launch or after an update that changes them. When compilation takes over a second, Continue, Load, and New Game wait behind the main menu's loading spinner until it finishes, and DearModdingUI shows a progress window.

Set `background_compilation = true` under `[shader_cache]` to play while shaders compile instead. It applies at the next launch, and shaders not yet compiled render as stock. Loads that bypass the main menu, such as the console `load` command or autoload mods, are never held and render stock shaders until compilation finishes.

---

## In-game Menu

Settings, feature toggles, and the performance overlay use [DearModdingUI](https://github.com/Dear-Modding-FO4/dearmoddingui). Without it, edit the TOML file instead.

---

## Building from source

See [CONTRIBUTING.md](CONTRIBUTING.md) for setup, building, testing, and deployment.

---

## Compatibility notes

- ENB and standalone Cloud Shadows (Asciim0v) are unsupported.
- Conflicting mods turn off the CS features they overlap; Home > Compatibility lists them.
- Native HDR mods (RenoDX, Special K HDR) are unsupported with Upscaling or Frame Generation and untested otherwise.
- Linux/Proton needs a Windows 10 `d3dcompiler_47.dll` in the prefix's `system32` or next to `Fallout4.exe`; Proton's built-in compiler cannot build the shaders.
- **Fallout 4 OG (1.10.163) on Windows**: remove any legacy `d3dcompiler_47.dll` (e.g. `6.3.9600.16384`) left in the game root directory next to `Fallout4.exe` so Windows 10/11 loads its modern system compiler; otherwise feature shaders will fail to compile.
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
