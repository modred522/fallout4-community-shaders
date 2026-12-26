# FO4 Community Shaders — 统一 PBR、视差与半透材质资产制作规范

> 适用范围：FO4 Community Shaders 统一金属度-粗糙度 PBR 管线（`VanillaPBR` / **PBR & Parallax**）与次世代半透玻璃管线（`Translucency` / **Glass & Translucency**），原生通吃 OG 1.10.163 / NG 1.10.984 / AE 1.11.240。

---

## 1. 架构总览：单一管线、三层资产入口

本项目的材质系统已彻底替代旧版 `VanillaPBR` 补丁与独立 `ExtendedMaterials` 模块，所有不透明表面、3D 视差（POM）与半透/玻璃/薄纱均汇入**同一套物理多散射 GGX（Metallic-Roughness + Split-Sum IBL）管线**，不存在两套割裂的光照模型。

资产作者可按精细程度自由选择以下三层入口，且三层可无缝叠加：

| 层级 | 适用对象 | 是否需要 JSON | 触发条件 | 能力范围 |
| :--- | :--- | :--- | :--- | :--- |
| **L0 原版兼容层** | 原版与传统 SpecGloss Mod | 不需要 | 任意常规 `.bgsm` / `.bgem` | 自动将 `_d` / `_n` / BC5 `_s`（SpecMask+Gloss）与 Envmap 规范化为统一 PBR；自动识别原版绝缘体立方体贴图防误判金属；玻璃自动解耦污垢哑光粗糙度 |
| **L1 真 PBR 直读层** | 绝大多数新做 PBR 资产（物体 / 地形 / 半透） | **不需要** | `.bgsm` Specular 槽、地形 `TXST` Specular 槽或 `.bgem` EnvMask 槽使用 3/4 通道 `*_orm.dds` 或 `*_pbr.dds` | 零 JSON 直读 `Roughness / Metallic / AO` + `A` 通道视差高度（不透明物体与地形 4 层）或玻璃厚度（半透）；`.bgsm` 开 `SubsurfaceLighting` 时自动升级次表面模型 |
| **L2 Sidecar JSON 层** | 特殊材质、纯贴图替换地形、非标准通道排列或精细玻璃光学 | 需要（`Data\PBRMaterials\**\*.json`） | 路径匹配 `.bgsm`/`.bgem`、材质贴图（`_orm`/`_s`）或漫反射贴图（`_d`） | 启用 `ClearCoat` / `Fuzz` / `Subsurface`；直接读取 glTF/UE/ARM/MRO 通道排列；覆盖 `ior`/`dielectricF0`/乘数/逐材质与逐地形层 `parallaxScale`；定义 `thin`/`solid`/`fabric`/`none` 玻璃光学与双 Pass |

> [!TIP]
> **L1 + L2 自动组合规则**：当材质已经绑定合法的 3/4 通道 `*_orm.dds` / `*_pbr.dds` 时，如果只想额外加清漆、绒毛、视差倍率或玻璃参数，**JSON 中无需重复填写 `"packing": "orm"`**——系统会自动继承 L1 ORM 解包，除非 JSON 显式写 `"packing": "vanilla"` 强制回退。

---

## 2. 不透明 PBR 贴图套件规范（L1 零 JSON 直读）

### 2.1 四张核心贴图与 DXGI 格式

| 贴图后缀 | `.bgsm` 槽位 | 推荐 DXGI 格式 | 色彩空间 | 通道语义与制作要求 |
| :--- | :--- | :--- | :--- | :--- |
| `*_d.dds` | `Diffuse` | **`BC7_UNORM_SRGB`**（或 `BC1/BC3_UNORM_SRGB`） | **sRGB** | **BaseColor**：绝缘体填真实漫反射反照率；**金属导体直接填真实金属 F0 反射率色**（如铁 `0.56`、铜 `[0.95,0.64,0.54]`、金 `[1.0,0.77,0.34]`），切勿像原版 SpecGloss 那样把金属漫反射涂黑 |
| `*_n.dds` | `Normal` | **`BC5_UNORM`** | 线性 | 切线空间法线，**DirectX Y-（绿通道朝下）**，与原版 FO4 完全一致；若从 Blender / OpenGL 导出务必翻转 G 通道 |
| `*_orm.dds` 或 `*_pbr.dds` | `Smoothness / Specular`（`_s` 槽） | **`BC7_UNORM`**（首选）<br>兼容：`BC3/BC2/BC1/RGBA8_UNORM` | **线性（严禁 `_SRGB`）** | 见下表 2.2；**严禁保存为 2 通道 `BC5_UNORM`**（系统会自动拒收并回退 L0）；**务必生成完整 Mipmap 链** |
| `*_g.dds`（可选） | `Glow` | `BC7_UNORM_SRGB` / `BC1_UNORM_SRGB` | sRGB | 自发光颜色，行为与原版 `.bgsm` 完全一致 |

### 2.2 `*_orm.dds` / `*_pbr.dds` 通道布局

**L1 默认直读布局（无需 JSON，对应 JSON `"packing": "orm"` / `"pbr"` / `"rmo"` / `"rma"`）：**

| 通道 | 物理含义 | 有效范围 | 制作注意 |
| :--- | :--- | :--- | :--- |
| **R** | **Roughness（粗糙度）** | `0.04`（镜面）～ `1.0`（全哑光） | **不是**原版 Gloss/Smoothness；运行时自动钳制下限 `0.04` |
| **G** | **Metallic（金属度）** | `0.0`（绝缘体）～ `1.0`（纯金属） | 真实材质基本是二值的（非金属 `0`、裸金属 `1`），仅锈蚀/灰尘边缘保留过渡 |
| **B** | **Material AO（材质微遮蔽）** | `0.0`（全黑遮蔽）～ `1.0`（无遮蔽） | **若没有烘焙 AO，务必填纯白 `255`（`1.0`）**；填 `0` 会导致物体完全失去环境光发黑！ |
| **A** | **Parallax Height（3D 视差高度图）** | `0`（最深凹陷）～ `255`（最高凸起） | **若该材质不需要视差，务必将 Alpha 填满纯白 `255`（`1.0`）**，见第 3 节 |

> [!IMPORTANT]
> **如果你手里已有 UE / glTF / Substance Painter 导出的 `R=AO, G=Roughness, B=Metallic`（ARM/ORM）贴图，不必重新打包贴图通道！** 只需保留原图并配一个极简 L2 JSON（仅一行 `{"packing": "gltf"}` 或 `{"packing": "ue"}`）即可直接正确读取（详见第 4.2 节）。

### 2.3 `.bgsm` 推荐配置

- 开启 `SpecularEnabled = true`，将 `Smoothness / Specular` 槽指向 `*_orm.dds` 或 `*_pbr.dds`（即使贴图路径填在该槽位，L1 识别后会自动接管，不再按 SpecGloss 解析）。
- **无需在 `.bgsm` 勾选 `EnvironmentMapping` 或挂假 cubemap**：统一 PBR 管线会自动使用实时 `DynamicCubemaps` + `ScreenSpaceReflections` + `ImageBasedLighting`。
- **L1 零 JSON 次表面快捷方式**：若该材质是蜡、玉、树胶、薄塑料等非皮肤次表面物体，可在 `.bgsm` 启用 `SubsurfaceLighting` 并设置 `SubsurfaceLightingRolloff`（`0.01 ～ 1.0`），在无需 JSON 的情况下自动升级为 `PBR_Subsurface`（以 `BaseColor` 为透射色、默认 `wrap = 0.5`）。

---

## 3. 统一 3D 视差映射（Parallax / POM）规范

原独立 `ExtendedMaterials` 已并入 `VanillaPBR`（面板内名称 **PBR & Parallax**），无需任何额外 `.ini` / `.toml` 登记，纯靠贴图自身元数据自动触发：

### 3.1 物体视差（Object Parallax）触发条件

高度图直接存储在 `.bgsm` 材质贴图（`*_orm.dds`、`*_pbr.dds` 或传统 `*_s.dds`）的 **Alpha (`A`) 通道**，系统同时校验以下三条（全部满足自动开启，不满足自动 0 开销跳过）：

1. **DXGI 格式支持 Alpha**：`BC7_UNORM`（推荐）、`BC3_UNORM`、`BC2_UNORM`、`R8G8B8A8_UNORM` 或 `B8G8R8A8_UNORM`（`BC5_UNORM` 与 `BC1_UNORM` 不会触发）。
2. **完整 Mipmap 链**：贴图必须包含完整 Mipmap，使最粗一级 Mip 边长 **`<= 4` 像素**（如 2048 贴图完整生成至 1×1 / 2×2 / 4×4）。未生成 Mipmap 的贴图将被安全跳过。
3. **有效高度变化**：最粗一级 Mip 的 Alpha 平均值必须 **`< 254.5 / 255.0`**（即并非全白 `255`）。
   - **有视差贴图**：将高度图放入 `A` 通道（`0` = 凹陷、`255` = 基准最高面），整体均值自然低于 `254.5 / 255`，自动激活 POM 与视差软阴影（`EnableShadows`）。
   - **无视差贴图**：将 `A` 通道统一填 `255`（纯白），系统自动零开销跳过，绝不会产生错误拉伸。

> [!TIP]
> **逐材质调节视差深度或单独禁用**：通过 L2 JSON 设置 `"parallaxScale"`（范围 `0.0 ～ 4.0`，默认 `1.0`）。设为 `0.0` 可强行关闭该材质的 POM；设为 `0.4` 可收敛浅浮雕深度；设为 `1.5 ～ 2.0` 可增强深砖缝/树皮凹凸。

### 3.2 地形视差（Terrain Parallax & Height Blending）

- 地形最多 4 层地表混合，每层读取对应地形 `TXST` Specular 槽贴图（`*_orm.dds`、`*_pbr.dds` 或带 Alpha 的 `*_s.dds`）的 **Alpha (`A`) 通道** 作为高度图（同样须满足带 Alpha 格式 + 完整 Mipmap 链至 `<= 4×4` + 最粗 Mip 均值 `< 254.5 / 255`）。
- 同一张高度图会同时驱动 **地形 3D 视差（`EnableTerrain`）**、**4 层基于高度的自然层间混合（`EnableHeightBlending`）**、**视差软阴影（`EnableShadows`）** 以及 **次世代岩石/石墙地形接触融合（`TerrainBlending` 的 UE5 `MF_HeightLerp`）**。
- 地形已全面支持**逐层独立 L0 / L1 / L2 统一 PBR 与逐层 `parallaxScale`**，完整制作规范见 **第 6 节（地形材质 `LANDSCAPE` 专项规范）**。

### 3.3 自动排除范围

Object LOD、延迟贴花（`Decal` / `DynamicDecal`）以及叠加面片（OverlayShape）自动跳过物体 POM，防止远景与贴花穿帮。

---

## 4. L2 Sidecar JSON 覆盖规范（`Data\PBRMaterials\`）

### 4.1 目录位置、命名与路径匹配优先级

所有 Sidecar JSON 文件统一放在 **`Data\PBRMaterials\`** 目录（支持任意层级子目录，游戏启动加载插件时递归按字母顺序扫描所有 `.json`）。

**路径归一化规则**（`NormalizePbrAssetKey`）：
- 全小写、`\` 统一转为 `/`、合并重复斜杠；
- 自动剥离前缀：`data/`、`pbrmaterials/`、`materials/`、`textures/`；
- 自动剥离后缀：`.json`、`.bgsm`、`.bgem`、`.dds`。

**三级匹配优先级（按以下顺序命中即停）：**

| 优先级 | 匹配目标 | 资产原路径示例 | 对应 JSON 放置路径（任选其一，推荐第一种） |
| :--- | :--- | :--- | :--- |
| **1（最高，强烈推荐）** | 材质文件路径（`.bgsm` / `.bgem`） | `Materials\MyMod\PowerArmor\T60_Paint.bgsm` | `Data\PBRMaterials\MyMod\PowerArmor\T60_Paint.json`<br>（放 `Data\PBRMaterials\Materials\MyMod\PowerArmor\T60_Paint.json` 同样生效） |
| **2（中）** | 材质/遮罩贴图路径（`_orm` / `_s` / EnvMask） | `Textures\MyMod\Velvet_orm.dds` | `Data\PBRMaterials\MyMod\Velvet_orm.json` |
| **3（低）** | 漫反射/基础贴图路径（`_d` / BaseTexture） | `Textures\MyMod\NukaBottle_d.dds` | `Data\PBRMaterials\MyMod\NukaBottle_d.json` |

> [!NOTE]
> 同名贴图可能被多个材质共用，**最规范、最零副作用的做法是按 `.bgsm` / `.bgem` 相对路径建立同名 `.json`**。

### 4.2 通用与不透明表层字段（Surface Keys）

JSON 根节点必须是一个合法的 JSON 对象（`{ ... }`）；不写某个键即保持默认值，未知键会被静默忽略。

| 字段名 | 类型 | 取值范围 / 可选值 | 默认值 | 说明 |
| :--- | :--- | :--- | :--- | :--- |
| `model` | `string` | `"default"`<br>`"clearcoat"` (`"clear_coat"`)<br>`"fuzz"` (`"cloth"`, `"velvet"`)<br>`"subsurface"` (`"sss"`) | `"default"` | 高级 PBR 着色模型：<br>• `clearcoat`：双层物理清漆（汽车烤漆、涂装动力甲、亮漆木器），需配合 `coatStrength > 0`<br>• `fuzz`：OpenPBR / Zeltner LTC 绒毛高光（天鹅绒、毛呢、苔藓、布料），需配合 `fuzzWeight > 0`<br>• `subsurface`：非皮肤次表面散射（玉石、大理石、蜡烛、果冻、半透塑料），需配合 `subsurfaceThickness > 0` |
| `packing` | `string` | `"orm"` / `"pbr"` / `"rmo"` / `"rma"`<br>`"gltf"` / `"ue"` / `"arm"` / `"aorm"`<br>`"mro"`<br>`"vanilla"` | 自动<br>（L1 继承 `orm`；否则 `vanilla`） | 指定 `_s` / `_orm` / `_pbr` 贴图 RGB 通道排列：<br>• `orm` / `pbr` / `rmo` / `rma`：`R=Roughness, G=Metallic, B=AO`<br>• `gltf` / `ue` / `"arm"` / `"aorm"`：`R=AO, G=Roughness, B=Metallic`（直接兼容 UE / glTF 2.0 贴图）<br>• `mro`：`R=Metallic, G=Roughness, B=AO`<br>• `vanilla`：强制按原版 L0 SpecGloss 解析 |
| `roughness` | `number` | `0.04 ～ 1.0` | 未覆盖 | **绝对覆盖**基础层粗糙度（若同时写 `roughness` 与 `roughnessScale`，优先使用 `roughness`） |
| `roughnessScale` | `number` | `0.05 ～ 4.0` | `1.0` | 粗糙度乘数（在贴图采样结果基础上缩放） |
| `metallic` | `number` | `0.0 ～ 1.0` | 未覆盖 | **绝对覆盖**金属度（优先于 `metallicScale`） |
| `metallicScale` | `number` | `0.0 ～ 4.0` | `1.0` | 金属度乘数 |
| `dielectricF0` | `number` | `0.0 ～ 0.16` | `0.04` | 绝缘体垂直反射率 $F_0$（水 `0.02`、塑料/常见绝缘体 `0.04`、玻璃 `0.043`、红宝石/蓝宝石 `0.08`、钻石 `0.16`） |
| `ior` | `number` | `1.0 ～ 2.5` | `1.5` | 物理折射率；不透明与半透通用。若未显式指定 `dielectricF0`，会自动按 $F_0 = \min(((n-1)/(n+1))^2, 0.16)$ 计算反射率 |
| `coatStrength` | `number` | `0.0 ～ 1.0` | `0.0` | 清漆层覆盖权重（仅 `model = "clearcoat"` 生效；清漆自身为聚氨酯 $F_0 = 0.04$ 双层能量守恒） |
| `coatRoughness` | `number` | `0.04 ～ 1.0` | `0.08` | 清漆层粗糙度（越低越像镜面新漆，划痕老漆可取 `0.15 ～ 0.30`） |
| `fuzzWeight` | `number` | `0.0 ～ 1.0` | `0.0` | 绒毛层强度（仅 `model = "fuzz"` 生效） |
| `fuzzRoughness` | `number` | `0.05 ～ 1.0` | `0.5` | 绒毛散射宽度（丝绒 `0.25 ～ 0.45`，粗麻/毛毡 `0.6 ～ 0.9`） |
| `fuzzColor` | `[r, g, b]` | 每通道 `0.0 ～ 1.0` | `[1, 1, 1]` | 绒毛边缘高光线性 RGB 颜色（如酒红丝绒可配淡粉白边缘光 `[0.95, 0.72, 0.75]`） |
| `subsurfaceThickness` | `number` | `0.0 ～ 1.0` | `0.0` | 次表面散射/透射权重（仅 `model = "subsurface"` 生效；值越大透光感越强） |
| `subsurfaceWrap` | `number` | `0.05 ～ 1.0` | `0.5` | 次表面光照包绕度（控制漫反射向背光面渗透的柔和程度） |
| `subsurfaceColor` | `[r, g, b]` | 每通道 `0.0 ～ 1.0` | `[1, 1, 1]` | 次表面透射线性 RGB 颜色（如暖白蜡 `[1.0, 0.78, 0.52]`、翡翠 `[0.25, 0.85, 0.45]`） |
| `aoStrength` | `number` | `0.0 ～ 2.0` | `1.0` | Material AO 影响强度（`0.0` 忽略贴图 B 通道 AO，`1.0` 标准应用） |
| `parallaxScale` | `number` | `0.0 ～ 4.0` | `1.0` | 物体与地形（逐层）3D 视差深度倍率（`0.0` 单独禁用该材质/地形层的视差） |

---

## 5. 半透、玻璃与薄纱资产规范（`Translucency`）

### 5.1 为什么玻璃必须使用 `.bgem`（Effect Shader）

Fallout 4 引擎中，`.bgsm`（Lighting Shader）除贴花外均走延迟 G-Buffer，只支持完全不透明或 AlphaTest 硬切镂空，**无法做物理半透明与背景透射**。因此**所有真实玻璃、酒瓶、水杯、透明塑料、透镜、头盔面罩与透光薄纱都必须使用 `.bgem`（`BSEffectShaderProperty`）并开启常规 Alpha 混合（`SrcAlpha / InvSrcAlpha`）**。

> [!NOTE]
> `Translucency` 默认与 `VanillaPBR` 联动启用，且依赖 `DynamicCubemaps` 与 `LightLimitFix` 提供实时环境反射与集群光源照明（整合包已全部默认开启）。

### 5.2 半透材质的 L1 贴图槽位语义（`.bgem` + `*_orm.dds`）

半透管线采用**“透明本体 + 表面污垢/漆膜（Substrate）”**物理双层模型，使用与不透明材质完全相同的三层入口与 BRDF 光照：

| `.bgem` 槽位 | 贴图文件与格式 | 通道语义 |
| :--- | :--- | :--- |
| `Base Texture` | `*_d.dds`（`BC7_UNORM_SRGB`） | **RGB** = 玻璃表面的污垢、灰尘、水渍、彩绘、标签或金箔颜色；<br>**A** = 表面污垢/漆膜覆盖率（`0` = 洁净透明玻璃，`1` = 完全遮挡背景的不透明漆膜/标签） |
| `Normal Texture` | `*_n.dds`（`BC5_UNORM`） | 玻璃/表层切线法线（DirectX Y-），同时驱动高光反射、磨砂粗糙度方差抗锯齿与折射偏移 |
| `Environment Mapping Mask` | `*_orm.dds` 或 `*_pbr.dds`（`BC7_UNORM`，线性） | **R** = 表面/玻璃粗糙度（`0.04` 光学清透玻璃，越大越磨砂并自动触发背景模糊）；<br>**G** = 表层漆膜金属度（如玻璃上的金边/金属商标，对污垢层生效）；<br>**B** = 表层 AO；<br>**A** = **玻璃本体相对厚度 & 存在掩码**（`0.0` = 裁剪空洞，`1.0` = 标准厚度；厚度变化会按 Beer-Lambert 定律改变透射色深浅，无变化请填 `255`） |
| `.bgem` `BaseColor` | 材质属性 | 当 JSON 未指定 `transmittanceColor` 时，作为 L1 玻璃本体的默认透射色 |
| `.bgem` `TwoSided` 标志 | 材质属性 | 对 `thin` / `fabric` 默认决定是否启用双 Pass 渲染（见 5.3 节 `twoSided`） |

> [!IMPORTANT]
> **关于单壳空心玻璃容器（酒瓶、水杯、试管、灯罩）**：
> 本管线已内置**自动双 Pass 渲染（Pass 1 `CullFront` 先画内壁/背壁 → Pass 2 `CullBack` 再画外壁/正壁）**，并对所有半透玻璃自动禁写深度（`ZWrite = 0`），彻底根治原版 FO4 玻璃自遮挡或只画一层的问题。建模时只需做一个干净的封闭单壳网格并在 `.bgem` 勾选 `TwoSided`（或在 JSON 显式写 `"twoSided": true`），即可获得准确的前后双壁双层反射与吸收！

### 5.3 半透专属 L2 Sidecar JSON 字段（Translucent Body Keys）

这些键可与第 4.2 节的表层键（如 `roughness`、`packing`、`model: "clearcoat"` 等）自由写在**同一个 `.json`** 文件中：

| 字段名 | 类型 | 取值范围 / 可选值 | 默认值 | 说明 |
| :--- | :--- | :--- | :--- | :--- |
| `translucent` | `string` | `"thin"`<br>`"solid"`<br>`"fabric"`<br>`"none"` | 按 `.bgem` 混合模式自动推断（常规 Alpha Blend → `thin`） | 指定透射光学模型：<br>• `"thin"`：薄壁介质（窗玻璃、瓶子、杯子、面罩，UE 5.7 ThinTranslucent 多次内反射能量守恒；粗糙度 `> 0.1` 自动启用磨砂背景模糊）<br>• `"solid"`：实心折射体（水晶球、厚透镜、实心宝石、冰块，HDRP 球体折射 + 厚度吸收 + Pass 2 内壁全内反射 TIR）<br>• `"fabric"`：透光织物（窗帘、蚊帐、破纱，按视线夹角动态改变纤维遮挡率）<br>• `"none"`：**强制退出 Translucency**，保留游戏原版 Effect Shader（用于火焰、全息、光束、水雾等特效 `.bgem`） |
| `transmittanceColor` | `[r, g, b]` | 每通道 `0.0 ～ 1.0` | 自动（取 `.bgem` BaseColor 或环境推导） | 玻璃/介质在垂直入射时的**透射颜色（线性 RGB）**。如透明清玻璃 `[0.96, 0.98, 0.97]`、绿啤酒瓶 `[0.22, 0.62, 0.25]`、琥珀药瓶 `[0.78, 0.42, 0.12]` |
| `ior` | `number` | `1.0 ～ 2.5` | `1.5` | 折射率（控制菲涅尔反射强度、`solid` 折射弯折角与全内反射临界角） |
| `dispersion` | `number` | `0.0 ～ 2.0` | `0.0` | 色散系数（遵循 glTF `KHR_materials_dispersion`：`20 / 阿贝数`，仅 `solid` 生效；如冕牌玻璃 `0.33`、水晶/火石玻璃 `0.55`、钻石 `0.45`） |
| `thickness` | `number` | `0.01 ～ 1000.0`（单位：**cm**） | 自动（网格包围球直径） | 实心折射体的物理厚度（厘米），仅 `solid` 生效；控制折射偏移距离与 Beer-Lambert 颜色吸收深度 |
| `twoSided` | `bool` | `true` / `false` | 自动 | • `thin` / `fabric`：`true` 强制拆分 `CullFront → CullBack` 双 Pass；`false` 强制单 Pass `CullBack`；不填时若 `.bgem` 勾选 `TwoSided`（`CULL_NONE`）自动双 Pass，否则单 Pass<br>• `solid`：`true`（默认）启用 Pass 2 内壁反射 + TIR 亮环；`false` 仅渲染外壁折射 |
| `filmOpacity` | `number` | `0.0 ～ 4.0` | `1.0` | 表面污垢/彩漆膜不透明度倍率。设 `0.0` 可将原版灰蒙蒙的脏玻璃秒变纯净透明玻璃；`> 1.0` 强化彩绘/污渍遮盖 |
| `filmRoughness` | `number` | `0.04 ～ 1.0` | 自动（L0 污垢自动哑光 `0.72` 或 `_s.G` 映射 `[0.25, 0.92]`） | 独立指定表面污垢/漆膜的粗糙度，**与洁净玻璃自身粗糙度（`roughness`）完全解耦**——例如让洁净玻璃保持 `roughness: 0.05` 镜面反光，而上面的尘土/水垢保持 `filmRoughness: 0.80` 哑光质感 |

---

## 6. 地形材质（`LANDSCAPE`）逐层 PBR、视差与边缘融合规范

Fallout 4 的地表地形与普通静态模型不同——**地形不使用 `.bgsm` 文件**，每个地表图层由 ESP 中的 **`LTEX` → `TXST`** 记录定义（绑定 `Diffuse` / `Normal` / `Specular` 三张贴图），每个地形块（Quad）运行时最多混合 4 个图层。

CS 的地形管线（Phase P3 + Phase TB1）采用**逐层先解码再物理混合**架构：C++ 在 `ObserveShaderGeometry(kDeferredPrepass)` 阶段读取 `BSLightingShaderMaterialLandscape` 全部 4 层贴图并独立判定 L0 / L1 / L2，着色器逐层调用 `FO4PBR::EvaluateTerrainLayer` 转为统一 Metallic-Roughness 表面后再按层权重混合，并无缝衔接 `LAND_LOD_BLEND` 远近过渡。**同一块地形上可任意混用原版 L0 图层与新做 L1/L2 PBR 图层，零互相污染。**

### 6.1 两种接入方式（按是否制作 ESP 自由选择）

| 接入方式 | 适用场景 | Specular 贴图命名与格式 | 是否需要 JSON | 触发机制 |
| :--- | :--- | :--- | :--- | :--- |
| **方式 A：L1 零 JSON 直读** | 带 ESP 修改 `TXST` 记录的新地形 / 完整地表重制 Mod | `TXST` Specular 槽指向 **`*_orm.dds`** 或 **`*_pbr.dds`**，**线性 `BC7_UNORM`**（3/4 通道） | **不需要** | 自动识别后缀与通道数，直读 `R=Roughness, G=Metallic, B=AO, A=Height` |
| **方式 B：纯贴图替换 + L2 JSON（零 ESP 冲突）** | 直接替换原版 `*_s.dds` 不想做 ESP，或直接复用 UE / Fab Quixel / glTF 的 **ARM** 通道排列 | 保留原版路径与 `*_s.dds` 文件名（例如 `Textures\Landscape\Ground\SanctuaryDirt01_s.dds`），重压为**线性 `BC7_UNORM`** | **需要 1 份极简 JSON**（置于 `Data\PBRMaterials\`） | 匹配优先级：**1. Specular 贴图路径（`*_s` / `*_orm`）→ 2. Diffuse 贴图路径（`*_d`）**（因地形无 `.bgsm`） |

> [!TIP]
> **纯贴图替换零 ESP 范例（直接对接 UE / Fab Quixel `ARM` 导出的地形资产）**：
> 替换原版 `Data\Textures\Landscape\Ground\SanctuaryDirt01_d.dds` / `_n.dds` / `_s.dds`（其中 `_s.dds` 存为线性 `BC7_UNORM`：`R=AO, G=Roughness, B=Metallic, A=Height`），仅需新增 1 份 `Data\PBRMaterials\Landscape\Ground\SanctuaryDirt01_s.json`：
> ```json
> {
>   "packing": "gltf",
>   "parallaxScale": 1.0
> }
> ```
> （`"ue"` / `"arm"` / `"aorm"` 与 `"gltf"` 完全等效；若贴图按 `R=Roughness, G=Metallic, B=AO` 打包则写 `"packing": "orm"`；**完全无需修改任何 ESP！**）

### 6.2 地形贴图三件套与 DXGI / 通道硬契约

| `TXST` 槽位 | 命名 | 推荐 DXGI 格式 | 色彩空间 | 通道语义与物理标定要求 |
| :--- | :--- | :--- | :--- | :--- |
| `Diffuse` | `*_d.dds` | **`BC7_UNORM_SRGB`**（或 `BC1_UNORM_SRGB`） | **sRGB** | **物理 BaseColor**：自然干燥地表（泥土/砂砾/草皮/岩石）建议落在 **sRGB `55 ～ 170`（线性 `0.04 ～ 0.40`）**；切勿直接导入未降曝光的高亮扫描图（晴天过曝发白）或死黑贴图 |
| `Normal` | `*_n.dds` | **`BC5_UNORM`** | 线性 | 切线空间法线，**DirectX Y-（绿通道朝下）**；从 Blender / OpenGL 导出务必翻转 G 通道 |
| `Specular` | L1：`*_orm.dds` / `*_pbr.dds`<br>L2 替换：`*_s.dds` | **`BC7_UNORM`**（强制 4 通道线性，**严禁 `BC5_UNORM`、`BC1_UNORM` 或 `_SRGB`**） | **线性** | • **L1 / `"packing": "orm"`**：`R=Roughness`, `G=Metallic`, `B=MaterialAO`, `A=Height`<br>• **L2 `"packing": "gltf"` / `"ue"` / `"arm"`**：`R=MaterialAO`, `G=Roughness`, `B=Metallic`, `A=Height`<br>• **无烘焙 AO 时务必将 AO 通道填白 `255`**；天然土/石/草/砂/沥青的 **`Metallic` 必须严格为 `0`** |

### 6.3 地形 `A` 通道高度图「一图三用」契约（POM + 层间高度混合 + TB1 岩石接触融合）

同一张地形 `BC7_UNORM` 材质贴图的 **Alpha (`A`) 通道**同时驱动三套次世代系统：
1. **地形 3D 视差（`EnableTerrain`）与视差软阴影（`EnableShadows`）**；
2. **4 层地表高度混合（`EnableHeightBlending`）**：鹅卵石、石块、砖块凸起先露出，泥土、细沙、落叶优先填满低洼缝隙；
3. **次世代地形边缘融合（`TerrainBlending` Phase TB1，UE5 `MF_HeightLerp`）**：当大岩石、石墙、地基、碎裂路板插入地表时，自动读取该层真实 `A` 通道高度驱动颗粒级咬合（无真高度图的层自动回退感知亮度 + 法线代理高度）。

**导出自动化校验 4 条铁律（缺一不可）：**

1. **格式带 Alpha**：`BC7_UNORM`（推荐）、`BC3_UNORM`、`BC2_UNORM` 或 `R8G8B8A8_UNORM`；
2. **完整 Mipmap 链**：必须完整生成至最粗 Mip 边长 **`<= 4` 像素**（如 2048 贴图须含 12 级 Mip 至 `1×1`；未生成完整 Mip 会触发 `HeightScaleOf` 安全门禁直接归零）；
3. **高度值语义与动态范围**：`0`（黑）= 最深凹陷/缝隙，`255`（白）= 最高凸起/石顶；**建议将有效高度拉伸至 `[15 .. 240]`、全图均值落在 `110 ～ 150`（`0.43 ～ 0.59`）**，既严格满足最粗 Mip Alpha 均值 `< 254.5 / 255.0` 的激活门禁，又为层间混合与 TB1 `HeightLerp` 提供饱满的颗粒层次；
4. **不需要 POM 的平坦地表（如光滑柏油路 / 室内平整水泥）**：
   - **最佳做法**：仍在 `A` 通道保留微颗粒高度图，同时在 L2 JSON 中写 `"parallaxScale": 0.0`（单独关闭该层 POM，同时保留 TB1 接缝的真实颗粒咬合）；
   - 若确实没有高度图，将 `A` 通道统一填纯白 `255`（`1.0`）——系统会自动 0 开销跳过该层 POM，且 TB1 会自动检测并优雅回退到代理高度，绝不会出现硬边或断层。

### 6.4 地形制作物理标定与防踩坑清单

- **干燥粗糙度严禁偏低（避免与雨湿系统冲突）**：
  - 干土 / 泥路 / 草地 / 落叶：`Roughness = 0.80 ～ 0.96`
  - 干岩石 / 砾石 / 粗糙混凝土：`Roughness = 0.65 ～ 0.85`
  - 潮湿反光与水洼由 `WetnessEffects` 在雨天实时物理覆盖，**切勿把湿滑反光烤死在干态地形粗糙度里**。
- **地形高级模型（L2 JSON 可选）**：
  - 全部第 4.2 节表层字段均支持逐地形层生效（如苔藓地表可配 `"model": "fuzz"`、薄冰/淤泥表面可配 `"model": "clearcoat"`，逐层 `"parallaxScale"` 控制 `0.0 ～ 4.0` 视差深度）；
  - 同一地形块若存在高级模型层，当该层权重 `>= 0.45` 时由最大权重高级层主导该像素的 `materialClass`。
- **无缝平铺与低频去重**：FO4 地形默认约每瓦 `3.5 ～ 4 m` 平铺一次，制作时务必去除明显大块亮暗斑点或单向斜纹，以便与 CS 内置 `TerrainVariation` 协同消除重复感。
- **远景 LOD 对齐（`LAND_LOD_BLEND` & `LOD_LANDSCAPE`）**：
  - 近景到远景的混合带（`LAND_LOD_BLEND`）会自动平滑插值 4 层 PBR 与远景 LOD PBR；
  - 远景地形网格（`LOD_LANDSCAPE`）仍读取游戏烘焙的远景地形图集（`Textures\Terrain\<Worldspace>\...`），若新地形包大幅改变了整体色调（例如荒漠改绿地），请同步用 **xLODGen / FO4LODGen** 重烘对应 Worldspace 的地形漫反射 LOD 图集以消除远近色差。
- **地形遥测与调试核验**：
  - `VanillaPBR` 遥测提供 `pbr_l1_landscape_layers` 与 `pbr_l2_landscape_layers` 计数器；
  - 实机按 `Shift+F2` 开启 `pbr-roughness` / `pbr-ao` / `pbr-model` / `pbr-f0` 调试视图即可逐层核验 4 层地表是否正确解码，无 `BC5` 误压、通道颠倒或 AO 漏白。

---

## 7. 专用管线排除范围（请勿对以下材质配置 PBR JSON）

以下材质类型由专门的次世代子系统独立渲染，PBR 注册表会严格跳过，避免互相覆盖：

- **角色皮肤**（`Face` / `SkinTint`）：由 `Skin`（Burley SSS + 微孔法线）管线处理。
- **角色头发**（`HairTint`）：由 `HairSpecular` 管线处理。
- **角色眼球**（`EyeReflect`）：由内置专用角膜模型处理（$F_0 = 0.027$、`roughness = 0.10`）。
- **植被叶片与草地**（`Grass`、`TREE_ANIM + AlphaTest`、双面背光叶片）：由 `Foliage`（F1–F3）管线处理。
  - *高精植被贴图契约提示*：树叶/草地使用 `BC7_UNORM` 的 `_s.dds`（`B = LeafTranslucencyMask` 叶肉透光掩码、`A = 1.0`）；树干树皮若带视差高度图则使用 `BC7_UNORM` 的 `_s.dds`（`B = 0`、`A = Height`，走第 3 节统一物体 POM）。
- **延迟贴花**（`Decal` / `DynamicDecal`）：由引擎延迟贴花 PBR 编码直接处理。
- **哔哔小子与菜单界面**（`PipboyScreen` / `MenuScreen`）。

---

## 8. 常用场景 JSON 模板（即拷即用）

### 8.1 汽车烤漆 / 涂装动力甲（ClearCoat 双层清漆）

路径示例：`Data\PBRMaterials\Armor\PowerArmor\T60_HotRod.json`（搭配 `*_orm.dds` 自动继承 L1 ORM）

```json
{
  "model": "clearcoat",
  "coatStrength": 1.0,
  "coatRoughness": 0.06
}
```

### 8.2 丝绒 / 毛呢 / 苔藓布料（Fuzz 绒面边缘光）

路径示例：`Data\PBRMaterials\Clothes\VelvetDress.json`

```json
{
  "model": "fuzz",
  "fuzzWeight": 0.85,
  "fuzzRoughness": 0.35,
  "fuzzColor": [0.92, 0.72, 0.75]
}
```

### 8.3 玉石 / 蜡烛 / 牛奶塑料（非皮肤 Subsurface）

路径示例：`Data\PBRMaterials\Props\CandleWax.json`

```json
{
  "model": "subsurface",
  "roughness": 0.38,
  "subsurfaceThickness": 0.75,
  "subsurfaceWrap": 0.65,
  "subsurfaceColor": [1.0, 0.76, 0.45]
}
```

### 8.4 直接复用 UE / glTF / Blender 导出的 `ARM` 贴图（零重打包）

路径示例：`Data\PBRMaterials\MyMod\SciFiCrate.json`（贴图通道为 `R=AO, G=Roughness, B=Metallic, A=Height`）

```json
{
  "packing": "gltf",
  "aoStrength": 1.0,
  "parallaxScale": 1.2
}
```

### 8.5 单独关闭某个带 Alpha 贴图的视差，或微调深度

路径示例：`Data\PBRMaterials\Architecture\PaintedWood.json`

```json
{
  "parallaxScale": 0.0
}
```

### 8.6 单壳空心绿色啤酒瓶（Thin 双壁透明 + 哑光纸标签）

路径示例：`Data\PBRMaterials\Props\BeerBottleGreen.json`（材质为 `.bgem`）

```json
{
  "translucent": "thin",
  "ior": 1.52,
  "roughness": 0.05,
  "transmittanceColor": [0.22, 0.62, 0.25],
  "twoSided": true,
  "filmOpacity": 1.0,
  "filmRoughness": 0.78
}
```

### 8.7 实心色散水晶球 / 厚玻璃透镜（Solid 折射 + TIR 内反射）

路径示例：`Data\PBRMaterials\Props\CrystalLens.json`（材质为 `.bgem`）

```json
{
  "translucent": "solid",
  "ior": 1.65,
  "dispersion": 0.55,
  "thickness": 8.0,
  "roughness": 0.04,
  "transmittanceColor": [0.94, 0.97, 1.0],
  "twoSided": true,
  "filmOpacity": 0.15
}
```

### 8.8 透光薄纱窗帘（Fabric 织物透射）

路径示例：`Data\PBRMaterials\SetDressing\SheerCurtain.json`（材质为 `.bgem`）

```json
{
  "translucent": "fabric",
  "roughness": 0.85,
  "twoSided": true,
  "filmOpacity": 1.0
}
```

### 8.9 强制某特效 `.bgem` 退出玻璃渲染（保持原版特效）

路径示例：`Data\PBRMaterials\Effects\HologramBeam.json`

```json
{
  "translucent": "none"
}
```

### 8.10 地形纯贴图替换（直接复用 UE / Fab Quixel `ARM` + 视差高度图，零 ESP）

路径示例：`Data\PBRMaterials\Landscape\Ground\SanctuaryDirt01_s.json`（对应 `Textures\Landscape\Ground\SanctuaryDirt01_s.dds` 为线性 `BC7_UNORM`：`R=AO, G=Roughness, B=Metallic, A=Height`）

```json
{
  "packing": "gltf",
  "aoStrength": 1.0,
  "parallaxScale": 1.2
}
```

### 8.11 地形光滑柏油路（关闭 POM，保留真实高度图驱动 TB1 路缘咬合）

路径示例：`Data\PBRMaterials\Landscape\Ground\Asphalt01_s.json`

```json
{
  "packing": "orm",
  "parallaxScale": 0.0
}
```

---

## 9. 游戏内验收与排错清单

1. **检查 JSON 加载日志**：启动游戏后查看 `Documents\My Games\Fallout4\F4SE\FO4CommunityShaders.log`：
   - 正常：`Unified PBR: loaded N sidecar JSON material overrides from Data\PBRMaterials`
   - 语法或取值错误：`PBR sidecar JSON skipped (<文件路径>): <具体原因>`
   - *注*：JSON 注册表在游戏启动加载插件时扫描，新增或修改 JSON 后需重启游戏生效。
2. **游戏内面板调试（按 `Shift+F2`）**：
   - 在 **「地形与材质 (Materials)」** 页可开启 `PBR & Parallax` 的**实时分屏对比（Split-Screen）**，左原版 / 右统一 PBR 直接核对质感与视差效果。
   - 开发者调试视图（可逐通道直观排错）：
     * **PBR 视图**：
       - `pbr-basecolor`：检查线性 BaseColor 是否过黑或过曝（金属导体应呈真实金属亮色，而非黑块）
       - `pbr-roughness`：核对是否反了（白=粗糙，黑=光滑；若整张反相通常是误放了原版 Gloss 贴图）
       - `pbr-metallic`：核对金属/非金属分区是否干净
       - `pbr-ao`：若整块死黑，说明 `*_orm.dds` 的 **B 通道忘记填白（默认填了 0）**
       - `pbr-model`：验证高级着色模型是否命中（DefaultLit / ClearCoat / Fuzz / Subsurface）
       - `pbr-f0` / `pbr-ibl`：检查自定义 `ior`/`dielectricF0` 与环境反射
     * **半透视图**：
       - `translucency-model`：蓝 = Thin、绿 = Coat、红 = Opaque、黄 = Solid、紫 = Fabric
       - `translucency-source`：蓝 = L0 原版、绿 = L1 ORM 贴图、黄 = L2 Sidecar JSON
3. **常见踩坑速查**：
   - **贴图明明叫 `*_orm.dds` 却没有生效**：检查 DDS 压缩格式，是不是误存成了 2 通道 `BC5_UNORM`（必须改存 3/4 通道 `BC7_UNORM`）。
   - **物体整体发黑像没环境光**：`*_orm.dds` 的 B 通道（AO）为空/全黑，填白 `255` 即可。
   - **金属表面偏灰且粗糙度异常**：`*_orm.dds` 误存成了 `BC7_UNORM_SRGB`，重新导出为线性 `BC7_UNORM`。
   - **视差没效果**：检查 `_orm.dds`/`_s.dds` 是否为带 Alpha 的格式、是否生成了完整 Mipmap 链（至 `<= 4×4`），以及 Alpha 均值是否 `< 254.5 / 255`。
   - **单壳玻璃杯/酒瓶只看得到一面或边缘消失**：确认材质为 `.bgem`（非 `.bgsm`），并在 `.bgem` 开启 `TwoSided` 或 JSON 中设置 `"twoSided": true`。
