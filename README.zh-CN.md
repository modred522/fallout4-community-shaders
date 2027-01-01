<div align="center">

# Commonwealth Shaders

[English](README.md) | **简体中文**

**面向《辐射 4》的物理渲染大改与 GPU 驱动场景引擎，独立开源 [F4SE](https://f4se.silverlock.org/) 插件。**

基于 [Fallout 4 Community Shaders](https://github.com/northaxosky/fallout4-community-shaders) 与 [Skyrim Community Shaders](https://github.com/community-shaders/skyrim-community-shaders) 打造的独立 GPL-3.0 分支项目。

<br>

[![CI](https://img.shields.io/github/actions/workflow/status/modred522/fallout4-community-shaders/pr.yml?branch=main&style=for-the-badge&label=CI&logo=githubactions&logoColor=white)](https://github.com/modred522/fallout4-community-shaders/actions/workflows/pr.yml)
[![License](https://img.shields.io/badge/license-GPL--3.0--or--later-blue?style=for-the-badge)](LICENSE)

[![Fallout 4](https://img.shields.io/badge/Fallout%204-OG%20%7C%20NG%20%7C%20AE-3a7d44?style=for-the-badge)](https://www.nexusmods.com/fallout4)
[![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C?style=for-the-badge&logo=cplusplus&logoColor=white)](xmake.lua)
[![Platform](https://img.shields.io/badge/platform-Windows%20x64-0078D6?style=for-the-badge&logo=windows&logoColor=white)](#从源码构建)

<sub>[核心架构](#架构与核心系统) · [内置与可选资产](#内置与可选资产包) · [安装指南](#安装方法) · [功能一览](#功能模块) · [模块配置](#模块启用与配置) · [游戏内面板](#游戏内面板) · [源码构建](#从源码构建) · [兼容性说明](#兼容性说明) · [许可与署名](#开源许可与署名)</sub>

</div>

> [!IMPORTANT]
> **独立插件标识（`CommonwealthShaders.dll`）**
> Commonwealth Shaders 采用完全独立的路径与文件名，不与其他着色器模组冲突：主插件 `CommonwealthShaders.dll`、离线网格烘焙器 `CWMeshBaker.exe`、配置目录 `Data\F4SE\Plugins\CommonwealthShaders\`、着色器缓存 `Data\CommonwealthShadersCache\` 与日志文件 `Documents\My Games\Fallout4\F4SE\CommonwealthShaders.log`。
>
> **互斥说明**：请**勿**同时安装官方版 `FO4CommunityShaders.dll` 与 `CommonwealthShaders.dll`——两者挂载同一套《辐射 4》渲染钩子。若同时检测到官方插件，Commonwealth Shaders 会自动跳过全部渲染钩子并在 `CommonwealthShaders.log` 中记录冲突（单模块冲突会在对应模块页与日志中提示）。问题反馈请统一提交至[本仓库 Issues](https://github.com/modred522/fallout4-community-shaders/issues)。

---

## 架构与核心系统

Commonwealth Shaders 在《辐射 4》D3D11 着色器注入基座（`northaxosky/fallout4-community-shaders`）与锁定版本的共享着色器快照（`vendor/community-shaders-shared/`）之上，构建了一套统一、物理一致的渲染大改管线，单 DLL 原生通吃全部版本：

### 1. 物理渲染与大气子系统
- **天空与大气（`Atmosphere`）**：Hillaire 2020 物理大气散射 LUT、单层 3D 体积云（Jendersie & d'Eon 水滴相函数 + 4 阶前向多散射）与高层云属贴图、光空间 Beer Shadow Map 3D 体积丁达尔光束、物理高度雾与视锥体素雾（含室内大空间体积光）、Van Rhijn 夜间气辉、云内体积闪电以及程序化 3D 分叉雷暴闪电。
- **统一 PBR、视差与半透玻璃（`VanillaPBR` & `Translucency`）**：统一金属度-粗糙度多散射 GGX 管线，支持 L0 原版材质自动升级、L1 零 JSON `*_orm.dds` / `*_pbr.dds` 直读、L2 `Data\PBRMaterials\*.json` 覆盖（清漆 `ClearCoat`、绒毛 `Fuzz`、非皮肤次表面 `Subsurface`、地形逐层 PBR / 3D POM 与高度咬合混合），并配套双 Pass 物理半透玻璃与薄纱（`thin` / `solid` / `fabric`）。详见[《统一 PBR、视差与半透材质资产制作规范》](docs/PBR_ASSET_GUIDE.zh-CN.md)。
- **实时全局光照、反射与可选 DXR 1.1 硬件光追（`GlobalIllumination`、`ScreenSpaceReflections`、`RayTracing`）**：3 级级联 DDGI 间接光探针与实心体素防漏光遮蔽、近场光线追踪，多 Pass Hi-Z 屏幕空间反射，以及可选 D3D12 DXR 1.1 硬件光追（太阳/局部软阴影、多反弹 RTGI、GGX 镜面反射与世界空间辐射缓存）。
- **战术光学（`TacticalOptics`）**：物理 Gen 3+ 微光夜视仪（P43 绿磷 / P45 白磷）与 LWIR 长波热成像（白热、黑热、铁红、ENVG-B 融合），无缝接管原版夜视效果。
- **物理降雨与表面潮湿（`WetnessEffects`）**：GPU 实例化双层 3D 雨丝、世界锁定地面/屋顶/水面溅射水花、远景风吹体积雨幕、基于物理多孔模型的延迟表面浸湿（Lagarde 孔隙压暗 + 水膜菲涅尔光泽）、地面积水洼、4 层同心雨点涟漪、微风波纹与全天气屋檐遮蔽。
- **物理海洋、全图河流与 3D 水花（`WaterEffects` & `UnifiedWater`）**：单层水体光学、512×512 全频谱 GPU FFT 海浪与 D3D11 硬件曲面细分及私有深度缓冲、非重复 3D 椭圆余弦海岸碎浪、全图 WHC2 流域路由与 6 级 GPU 多重网格河道流场、3 相流场平流河面/光学/急流白水泡沫、512×512 60 Hz 涉水交互涟漪、色散焦散以及持久化 GPU 3D 急流水花飞溅。
- **重制皮肤、头发与次世代植被**：预积分明暗交界线、Burley 皮肤次表面散射、微孔法线浮雕、高光抗锯齿、面部区域粗糙度与双瓣高光；各向异性头发高光；TwoSidedBxDF 叶片背光透射、半球 `GrassLighting` 以及原生 256×256 弹簧阻尼 2D 矢量草地/灌木弯曲与风场。
- **后期调色与物理相机镜头（`PostProcessing`）**：物理标定自动曝光、Exposure Fusion 局部曝光、融合半分辨率辉光、物理相机炫光与景深（DoF）、ACES / GT7 色调映射、开源创意胶片 LUT、`ISGamma` 调色解耦（默认 `GameLUT = 0`）以及昼夜天气独立调色。

### 2. GPU 驱动场景引擎与高帧率物理修复
- **场景引擎（`SceneEngine` + `CWMeshBaker.exe`）**：支持识别当前排序的离线网格簇/草地/远景地形烘焙工具，配合 GPU 驱动可见性剔除、统一 PBR G-Buffer 合批、远景植被草地与统一远景地形 PBR。
- **高帧率物理与读图解锁（`HighFpsPhysicsFix`）**：内置 Havok 物理步长与引擎计时解耦，解除原版超过 60 FPS 导致的物理加速异常。

### 3. 四层物理天气核心
- 围绕 `src/World/Weather/*` 与 6 份模块化天气包（`Fallout4`、`DLCCoast`、`DLCNukaWorld`、`NAC`、`Review`、`Templates`）构建严格单向物理数据流（`游戏记录 → 物理天气描述 → 物理渲染 → 艺术覆盖`），与第三方天气 Mod 彻底解耦。

### 4. 单 DLL 跨版本支持（AE / OG 已实测，NG 实验性未实测）
- 单一二进制插件已针对《辐射 4》**1.11.240（AE）** 与 **1.10.163（OG）** 完成实机验证及双端离线原版着色器字节一致性与全功能编译验证门禁；**1.10.984（NG）** 已通过 Address Library 接入同一 DLL，但尚未经实机测试（实验性支持）。

---

## 内置与可选资产包

全部核心着色器纹理均由 `scripts/assets/` 下的开源脚本可复现生成，并直接随本仓库与主发布包以 GPL-3.0-or-later / 开放许可分发（完整来源见 [ATTRIBUTION.md](ATTRIBUTION.md)）：

| 资产组 | 相对 `Data\` 路径 | 分发方式 |
|---|---|---|
| **3D 体积云资产** | `Shaders\FO4\Atmosphere\CloudVolumes\`（4 个 DX10 `.dds`） | 仓库与主发布包直接内置（`scripts/assets/generate_cloud_volumes.py`） |
| **降雨、水洼与涟漪贴图** | `Shaders\FO4\WetnessEffects\Assets\`（11 个 DX10 `.dds`） | 仓库与主发布包直接内置（`scripts/assets/generate_rain_assets.py`） |
| **海洋、河流、焦散与水花贴图** | `Shaders\FO4\WaterEffects\Assets\`（12 个 DX10 `.dds`） | 仓库与主发布包直接内置（`scripts/assets/generate_water_luts.py` 与 `scripts/assets/water/`） |
| **创意胶片 LUT 与面板字体** | `F4SE\Plugins\CommonwealthShaders\{PostProcessing\LUTs,Fonts}\` | 仓库与主发布包直接内置（MIT G'MIC LUT；SIL OFL 1.1 Noto Sans/Serif SC 字体子集） |
| **高层云属贴图** *（可选）* | `Shaders\FO4\Atmosphere\HighClouds\`（12 个 `.png` + `CREDITS.md`） | 随官方正式发布包提供（CC0 / CC-BY 4.0 + AI 辅助天顶云图；缺失时自动优雅跳过） |
| **超分与帧生成运行库** *（可选）* | `Shaders\Upscaling\Streamline\`（NVIDIA Streamline/DLSS/Reflex、AMD FidelityFX、可选 DX12 Agility SDK） | 独立可选运行库包（`CommonwealthShaders_UpscalingRuntimes_v*.zip`）或通过 `scripts/fetch-sdks.ps1` 本地拉取（遵循各原厂许可）。**纯主包、DXR 1.1 光追与场景引擎均不依赖此包**：全部 23 个 SM6.6 `.dxil` 着色器已随主包离线预编译（`dxcompiler.dll` 仅开发热重载可选），缺失 `D3D12Core.dll` 时自动无缝回退至 Win10 20H1+ / Win11 系统 `d3d12.dll`。 |

---

## 运行需求

| 项目 | 要求 |
|---|---|
| **游戏版本** | 《辐射 4》**1.11.240（AE）** 或 **1.10.163（OG）**（已实测验证）；**1.10.984（NG）** 实验性支持（尚未实机测试）。 |
| **[Fallout 4 Script Extender (F4SE)](https://f4se.silverlock.org/)** | 必需。 |
| **[Address Library for F4SE](https://www.nexusmods.com/fallout4/mods/47327)** | 必需。 |
| **[Addictol](https://www.nexusmods.com/fallout4/mods/84214)** | 推荐（综合引擎稳定性与缺陷修复）。 |

---

## 安装方法

1. 使用 MO2 或 Vortex 安装主发布包（`CommonwealthShaders_v*.zip`），或按[《贡献与源码构建指南》](CONTRIBUTING.zh-CN.md)自行编译。
2. *（可选）* 若需在游戏内启用 DLSS、FSR 3/4 或帧生成，请一并安装独立可选运行库包 `CommonwealthShaders_UpscalingRuntimes_v*.zip`。
3. 如曾安装官方版 `FO4CommunityShaders.dll`，请先移除或禁用（两者互斥）。
4. 通过 F4SE 启动《辐射 4》，进入游戏后按 **`Shift+F2`** 打开内置配置面板。
5. *（可选）* 针对当前模组排序运行 `Data\F4SE\Plugins\CommonwealthShaders\CWMeshBaker.exe`，为 `SceneEngine` 生成远景网格/草地/地形缓存。

反馈问题请前往[本仓库 Issues](https://github.com/modred522/fallout4-community-shaders/issues)，并附上 `Documents\My Games\Fallout4\F4SE\CommonwealthShaders.log` 与 `Data\F4SE\Plugins\CommonwealthShaders\CommonwealthShaders.toml`。

---

## 功能模块

| 模块 | 核心作用 |
|---|---|
| **Atmosphere（天空与大气）** | 物理天空与大气散射、3D 体积云与高层云属、3D Beer Shadow Map 丁达尔光束、物理高度雾与视锥体素雾、室内体积光及 3D 分叉雷暴闪电。 |
| **Post Processing（后期处理）** | 物理标定自动曝光、局部曝光、融合半分辨率辉光、物理镜头炫光与景深、ACES / GT7 色调映射、开源胶片 LUT、`ISGamma` 解耦与昼夜天气调色。 |
| **Global Illumination（全局光照）** | 实时 3 级 DDGI 间接光弹射，带实心体素墙体防漏光与近场追踪。 |
| **Screen Space Reflections（屏幕空间反射）** | 多 Pass Hi-Z SSR，含颜色金字塔、时序融合、双 Pass 空间降噪与水体/延迟独立路径。 |
| **Wetness Effects（降雨与潮湿）** | 物理多孔材质浸湿、地面积水洼、4 层雨点与微风涟漪、GPU 实例化 3D 雨丝/水花/雨幕以及全天气屋顶遮蔽。 |
| **Water Effects & Unified Water（水体与远景水）** | 单层水体光学、512×512 GPU FFT 海浪与 3D 硬件曲面细分、3D 椭圆余弦海岸碎浪、全图河道流场、3 相河面光学与急流泡沫、60 Hz 涉水涟漪、3D 急流水花、色散焦散与远近水体统一。 |
| **PBR, Parallax & Translucency（PBR、视差与半透）** | 统一金属度-粗糙度多散射 GGX（`VanillaPBR`：L0 / L1 `*_orm.dds` / L2 JSON）、物体与地形 3D 视差（POM）、清漆/绒毛/次表面及双 Pass `thin` / `solid` / `fabric` 玻璃与薄纱。 |
| **Skin, Hair & Foliage（皮肤、头发与植被）** | Burley 皮肤 SSS 与微孔法线、各向异性头发高光、TwoSidedBxDF 叶片背光透射、半球草地光照以及原生 256×256 弹簧阻尼 2D 草灌交互弯曲与风场。 |
| **Scene Engine & High-FPS Physics（场景引擎与高帧物理）** | GPU 驱动网格簇渲染、远景草地与统一远景地形 PBR（`CWMeshBaker.exe`），以及高帧率 Havok 物理步长解锁。 |
| **Ray Tracing（硬件光追，可选）** | 基于 D3D12 DXR 1.1 的太阳与逐灯软阴影、多重反弹 RTGI、GGX 硬件反射与表面锚定辐射缓存（默认 `load = false`）。 |
| **Tactical Optics（战术光学）** | 物理 Gen 3+ 夜视仪（P43/P45）与 LWIR 热成像 / ENVG-B 融合光学，无缝替代原版夜视滤镜。 |
| **Shadows & Terrain（阴影与地形）** | 接触阴影（`ScreenSpaceShadows`）、远距地形高度图阴影（`TerrainShadows`）、物理太阳软阴影（`PhysicalShadows`）、随机防平铺（`TerrainVariation`）、高度接触融合（`TerrainBlending`）与 `LODBlending`。 |
| **Screen Space GI / Skylighting / Cubemaps / IBL** | VB-GTAO + 法线偏移间接光、GPU 遮蔽体天光、实时环境立方体贴图与球谐环境照明。 |
| **Light Limit Fix（光源上限突破）** | 针对烟雾、火焰、降雨、玻璃与水体的集群前向照明及局部阴影，支持自定义[光源 TOML 规则](features/LightLimitFix/README.zh-CN.md)的平方反比物理衰减。 |
| **Sky Sync & Shader Fixes（天体同步与底修）** | 太阳/月亮/光柱与天气核心同步，外加常驻原版着色器缺陷修复。 |
| **Upscaling, Frame Generation & HDR** | TAA、FSR 3/4、DLSS、多帧生成、NVIDIA Reflex / AMD Anti-Lag 2、运动矢量修复与 HDR10 输出（`HDRDisplay`）。 |
| **Diagnostics & Tooling（诊断与工具）** | 实时帧率与分 Pass GPU 耗时统计（`PerformanceOverlay`）、游戏内 RenderDoc 截帧（`RenderDoc`）与可选 [DevBench](https://github.com/northaxosky/bethesda-devbench) 远程控制桥接（`RemoteControl`）。 |

---

## 模块启用与配置

配置文件位于 `Data\F4SE\Plugins\CommonwealthShaders\CommonwealthShaders.toml`（首次启动自动生成，MO2 下位于 Overwrite，更新时保留用户修改）：

```toml
[features.ScreenSpaceShadows]
load = true
```

模块的**加载开关（`load`）仅在启动时生效**——开启或关闭整个模块后需重启游戏；已加载模块的内部参数可在游戏内实时调节并自动保存。

---

## 着色器编译

首次启动或着色器更新时会执行一次性编译，并将缓存写入 `Data\CommonwealthShadersCache\`。编译耗时超过 1 秒时，主菜单的“继续 / 载入 / 新游戏”会在进度提示后就绪。

若希望边游玩边在后台编译，可在 `[shader_cache]` 下设置 `background_compilation = true`（未编完的变体暂以原版着色器渲染，编完自动切入）。

---

## 游戏内面板

在游戏内按 **`Shift+F2`** 即可呼出内置原生面板（可在 **面板设置** 页改键，无需安装任何第三方 UI Mod）：

- 支持按中文名、英文名、拼音首字母或配置键名实时检索设置项；
- 点击数字可直接键盘输入，按住 `Shift` 拖动滑块微调，右键任意行即可恢复默认值；
- **已改动（Changed）** 页集中列出所有偏离默认值的设置；
- 默认全局仅绑定 **`Shift+F2`** 一个热键；对比原版画面与性能统计叠层开关均位于面板内部（面板打开时按住 `Space` 可临时隐去面板查看场景）。

---

## 从源码构建

完整环境要求、共享着色器目录布局、编译（`CommonwealthShaders` 与 `CWMeshBaker`）、测试门禁与发包流程请参阅[《贡献与源码构建指南》](CONTRIBUTING.zh-CN.md)（[English](CONTRIBUTING.md)）。

---

## 兼容性说明

- 不支持并与以下组件互斥：**官方 `FO4CommunityShaders.dll`**、**ENB**、独立版 **Cloud Shadows（Asciim0v）**（检测到时自动跳过全部渲染钩子）。
- 检测到功能重叠的独立插件（`MotionVectorFixes`、`DynamicCubemapF4`、`Upscaling`、OG 版 `Fallout4Upscaler`、`AAAFrameGeneration`、`FO4Isotope`、`RenoDX`、`DrawCallsReducer`、`HighFPSPhysicsFix`）时，会自动避让重叠模块并在对应模块页与 `CommonwealthShaders.log` 中提示原因。
- **NAC X 兼容**：内置 `Weather/NAC.toml` 自动适配 NAC X 天气；对第三方后处理的清理请使用独立伴生 ESP，与本体严格解耦。
- **TrueThroughScope (TTS) / FakeThroughScope (FTS)**：运行时通过私有目录 `F4SE\Plugins\CommonwealthShaders\FO4CommunityShaders.dll` 兼容标记自动激活兼容路径。
- **DX12 Agility SDK 与 `dxcompiler.dll` 均为可选**：全部 SM6.6 `.dxil` 已随主包预编译分发（运行期无需 `dxcompiler.dll`），缺失 `D3D12Core.dll` 时自动回退至 Windows 系统 `d3d12.dll`。
- 原生 HDR 模组（RenoDX、Special K HDR）暂不支持与超分或帧生成同时启用。
- **Linux / Proton**：需在 Wine 前缀的 `system32` 或 `Fallout4.exe` 同目录放置 Windows 10 版 `d3dcompiler_47.dll`。
- **Windows 版 OG（1.10.163）**：请移除 `Fallout4.exe` 同目录可能遗留的旧版 `d3dcompiler_47.dll`（`6.3.9600.16384`）以使用系统新版编译器；使用 NVIDIA RTX 20/30/40/50 系显卡时，务必在 `Fallout4Prefs.ini` 中关闭原版武器碎片（`bNVFlexEnable=0`、`bNVFlexInstanceDebris=0`、`bNVFlexDrawDebris=0`）。
- 除 TAA 外的超分与帧生成均需支持 DX12 的显卡以及无边框窗口模式。
- 标准 `dxgi.dll` 安装方式的 ReShade 可与超分和帧生成共存（请设 `RESHADE_DEPTH_INPUT_IS_REVERSED=0`）。

---

## 开源许可与署名

本项目遵循 **GPL-3.0-or-later** 开源协议并附带项目[模组制作与链接例外条款](EXCEPTIONS.md)。完整许可全文见 [LICENSE](LICENSE)，上游项目署名、第三方依赖许可与内置开源资产来源详见 [ATTRIBUTION.md](ATTRIBUTION.md)。

面板内置字体（`PanelSans` 与 `PanelSerif`）通过 `scripts/make-panel-fonts.py` 自 Noto Sans SC 与 Noto Serif SC 裁剪生成，遵循 [SIL Open Font License 1.1](package/F4SE/Plugins/CommonwealthShaders/Fonts/OFL.txt)。
