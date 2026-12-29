# Commonwealth Shaders — Unified PBR, Parallax & Translucency Asset Authoring Guide

**English** | [简体中文](PBR_ASSET_GUIDE.zh-CN.md)

> Applies to the Commonwealth Shaders unified metallic-roughness PBR pipeline (`VanillaPBR` / **PBR & Parallax**) and dual-pass physical translucency pipeline (`Translucency` / **Glass & Translucency**), natively supported across Fallout 4 **OG 1.10.163**, **NG 1.10.984**, and **AE 1.11.240**.

---

## 1. Architecture Overview: Single Pipeline, Three Asset Entry Levels

All opaque surfaces, 3D parallax occlusion mapping (POM), landscapes, and translucent glass/sheer fabrics flow through **one unified physical multi-scattering GGX pipeline (Metallic-Roughness + Split-Sum IBL)** rather than separate lighting models.

Asset authors can choose from three entry tiers depending on complexity, and all three compose seamlessly:

| Tier | Target Assets | JSON Required? | Trigger Condition | Capabilities |
| :--- | :--- | :--- | :--- | :--- |
| **L0 Vanilla Compatibility** | Vanilla & legacy SpecGloss mods | No | Any standard `.bgsm` / `.bgem` | Automatically normalizes `_d` / `_n` / BC5 `_s` (SpecMask + Gloss) and envmaps into unified PBR; detects dielectric vanilla cubemaps to prevent false metals; decouples dirt roughness on glass |
| **L1 Direct PBR Textures** | Most new PBR assets (objects / terrain / glass) | **No** | `.bgsm` Specular slot, terrain `TXST` Specular slot, or `.bgem` EnvMask slot binds a 3/4-channel `*_orm.dds` or `*_pbr.dds` | Zero-JSON direct read of `Roughness / Metallic / AO` + `A`-channel parallax height (opaque objects & 4-layer terrain) or glass thickness (translucency); enabling `SubsurfaceLighting` on `.bgsm` auto-promotes non-skin SSS |
| **L2 Sidecar JSON Overrides** | Advanced shading models, texture-only terrain replacers, alternate channel packings, or precision glass optics | Yes (`Data\PBRMaterials\**\*.json`) | Path matches `.bgsm`/`.bgem`, material map (`_orm`/`_s`), or diffuse map (`_d`) | Enables `ClearCoat` / `Fuzz` / `Subsurface`; reads glTF/UE/ARM/MRO channel layouts directly; overrides `ior`/`dielectricF0`/multipliers and per-material/per-layer `parallaxScale`; configures `thin`/`solid`/`fabric`/`none` glass optics and dual-pass rendering |

> [!TIP]
> **L1 + L2 Composition**: When a material already binds a valid 3/4-channel `*_orm.dds` or `*_pbr.dds`, you do **not** need to repeat `"packing": "orm"` in JSON just to add ClearCoat, Fuzz, parallax scaling, or glass parameters — L1 ORM unpacking is inherited automatically unless JSON explicitly sets `"packing": "vanilla"`.

---

## 2. Opaque PBR Texture Suite (L1 Zero-JSON Direct Read)

### 2.1 Four Core Textures & DXGI Formats

| Suffix | `.bgsm` Slot | Recommended DXGI Format | Color Space | Channel Semantics & Authoring Notes |
| :--- | :--- | :--- | :--- | :--- |
| `*_d.dds` | `Diffuse` | **`BC7_UNORM_SRGB`** (or `BC1/BC3_UNORM_SRGB`) | **sRGB** | **BaseColor**: real diffuse albedo for dielectrics; **real conductor F0 reflectance color for bare metals** (e.g., iron `0.56`, copper `[0.95, 0.64, 0.54]`, gold `[1.0, 0.77, 0.34]`) — do **not** paint metallic diffuse black as in legacy SpecGloss |
| `*_n.dds` | `Normal` | **`BC5_UNORM`** | Linear | Tangent-space normal, **DirectX Y- (green channel down)** matching vanilla FO4; flip the G channel when exporting from Blender / OpenGL |
| `*_orm.dds` or `*_pbr.dds` | `Smoothness / Specular` (`_s` slot) | **`BC7_UNORM`** (preferred)<br>Compatible: `BC3/BC2/BC1/RGBA8_UNORM` | **Linear (never `_SRGB`)** | See Section 2.2; **never save as 2-channel `BC5_UNORM`** (rejected and falls back to L0); **always generate a full mipmap chain** |
| `*_g.dds` *(optional)* | `Glow` | `BC7_UNORM_SRGB` / `BC1_UNORM_SRGB` | sRGB | Emissive color; identical to vanilla `.bgsm` behavior |

### 2.2 `*_orm.dds` / `*_pbr.dds` Channel Layout

**Default L1 Direct-Read Packing (no JSON required; equivalent to `"packing": "orm"` / `"pbr"` / `"rmo"` / `"rma"`):**

| Channel | Physical Meaning | Valid Range | Authoring Notes |
| :--- | :--- | :--- | :--- |
| **R** | **Roughness** | `0.04` (mirror) – `1.0` (fully matte) | **Not** vanilla Gloss/Smoothness; clamped to minimum `0.04` at runtime |
| **G** | **Metallic** | `0.0` (dielectric) – `1.0` (bare metal) | Real surfaces are largely binary (`0` non-metal, `1` conductor), transitioning only across rust/dust edges |
| **B** | **Material AO** | `0.0` (fully occluded) – `1.0` (unoccluded) | **If no baked AO is present, fill with solid white `255` (`1.0`)**; leaving `0` turns ambient lighting completely black |
| **A** | **Parallax Height** | `0` (deepest recess) – `255` (highest surface) | **If the material does not use parallax, fill Alpha with solid white `255` (`1.0`)** — see Section 3 |

> [!IMPORTANT]
> **Already have `R=AO, G=Roughness, B=Metallic` (ARM/ORM) textures exported from glTF / Substance Painter?** You do **not** need to repack channels — keep the texture as-is and add a minimal one-line L2 JSON (`{"packing": "gltf"}` or `{"packing": "arm"}`), as detailed in Section 4.2.

### 2.3 Recommended `.bgsm` Setup

- Enable `SpecularEnabled = true` and assign `*_orm.dds` or `*_pbr.dds` to `Smoothness / Specular` (once recognized as L1, the shader reads it as PBR rather than SpecGloss).
- **No fake cubemap or `EnvironmentMapping` toggle needed**: the unified PBR pipeline automatically consumes live `DynamicCubemaps`, `ScreenSpaceReflections`, and `ImageBasedLighting`.
- **L1 Zero-JSON Subsurface Shortcut**: For non-skin translucent solids such as wax, jade, resin, or thin plastic, enable `SubsurfaceLighting` in `.bgsm` with `SubsurfaceLightingRolloff` (`0.01 – 1.0`) to promote automatically to `PBR_Subsurface` (`BaseColor` transmission tint, default `wrap = 0.5`).

---

## 3. Unified 3D Parallax Occlusion Mapping (POM)

Parallax mapping is integrated directly into `VanillaPBR` (**PBR & Parallax**). No separate `.ini` or `.toml` registration is required — activation is driven automatically by texture metadata:

### 3.1 Object Parallax Activation Rules

Height maps live in the **Alpha (`A`) channel** of the `.bgsm` material texture (`*_orm.dds`, `*_pbr.dds`, or legacy `*_s.dds`). All three checks must pass (otherwise the shader skips POM at zero GPU cost):

1. **Alpha-capable DXGI format**: `BC7_UNORM` (recommended), `BC3_UNORM`, `BC2_UNORM`, `R8G8B8A8_UNORM`, or `B8G8R8A8_UNORM` (`BC5_UNORM` and `BC1_UNORM` never trigger POM).
2. **Full mipmap chain**: Generated down to coarsest mip dimension **`<= 4` px** (e.g., 1×1 / 2×2 / 4×4). Unmipped textures are skipped safely.
3. **Meaningful height variation**: Coarsest-mip average Alpha must be **`< 254.5 / 255.0`** (i.e., not constant white `255`).
   - **Parallax-enabled maps**: Place height in `A` (`0` = recessed, `255` = surface reference plane); average Alpha falls naturally below `254.5 / 255`, activating POM and parallax soft shadows (`EnableShadows`).
   - **Flat / non-parallax maps**: Fill `A` with uniform `255` (solid white) for zero-cost automatic bypass with zero stretching artifacts.

> [!TIP]
> **Per-material depth tuning or opt-out**: Set `"parallaxScale"` (`0.0 – 4.0`, default `1.0`) in L2 JSON. Use `0.0` to force-disable POM on a specific material, `0.4` for subtle relief, or `1.5 – 2.0` for deep brickwork/bark.

### 3.2 Terrain Parallax & Height Blending

- Landscapes blend up to 4 layers per quad; each layer reads the **Alpha (`A`) channel** of its `TXST` Specular texture (`*_orm.dds`, `*_pbr.dds`, or alpha-enabled `*_s.dds`) under the same three metadata checks.
- One height channel simultaneously drives **3D terrain parallax (`EnableTerrain`)**, **height-based 4-layer blending (`EnableHeightBlending`)**, **parallax soft shadows (`EnableShadows`)**, and **height-interlocked terrain-to-object contact blending (`TerrainBlending`)**.
- Each terrain layer independently supports L0 / L1 / L2 unified PBR and per-layer `parallaxScale` — see **Section 6 (Landscape Authoring Guide)**.

### 3.3 Automatic Exclusions

Object LODs, deferred decals (`Decal` / `DynamicDecal`), and overlay shapes automatically skip object POM to prevent distant or decal clipping.

---

## 4. L2 Sidecar JSON Overrides (`Data\PBRMaterials\`)

### 4.1 Directory Layout, Normalization & Match Priority

Place all sidecar JSON files under **`Data\PBRMaterials\`** (nested subfolders supported; scanned recursively in alphabetical order at plugin load).

**Path normalization (`NormalizePbrAssetKey`)**:
- Lowercased, `\` converted to `/`, duplicate slashes collapsed;
- Leading prefixes stripped: `data/`, `pbrmaterials/`, `materials/`, `textures/`;
- Trailing extensions stripped: `.json`, `.bgsm`, `.bgem`, `.dds`.

**Three-level match priority (first match wins):**

| Priority | Match Target | Asset Path Example | Corresponding JSON Path (recommended first) |
| :--- | :--- | :--- | :--- |
| **1 (Highest — recommended)** | Material file (`.bgsm` / `.bgem`) | `Materials\MyMod\PowerArmor\T60_Paint.bgsm` | `Data\PBRMaterials\MyMod\PowerArmor\T60_Paint.json`<br>(`Data\PBRMaterials\Materials\MyMod\PowerArmor\T60_Paint.json` also works) |
| **2 (Medium)** | Material / mask texture (`_orm` / `_s` / EnvMask) | `Textures\MyMod\Velvet_orm.dds` | `Data\PBRMaterials\MyMod\Velvet_orm.json` |
| **3 (Low)** | Diffuse / base texture (`_d` / BaseTexture) | `Textures\MyMod\NukaBottle_d.dds` | `Data\PBRMaterials\MyMod\NukaBottle_d.json` |

> [!NOTE]
> Because multiple materials can share the same texture, matching by **`.bgsm` / `.bgem` relative path** is the cleanest, zero-side-effect practice.

### 4.2 General & Opaque Surface Keys

The root must be a valid JSON object (`{ ... }`). Omitted keys keep defaults; unknown keys are silently ignored.

| Key | Type | Valid Range / Values | Default | Description |
| :--- | :--- | :--- | :--- | :--- |
| `model` | `string` | `"default"`<br>`"clearcoat"` (`"clear_coat"`)<br>`"fuzz"` (`"cloth"`, `"velvet"`)<br>`"subsurface"` (`"sss"`) | `"default"` | Advanced shading model:<br>• `clearcoat`: dual-layer physical clear coat (car paint, lacquered wood, painted power armor); requires `coatStrength > 0`<br>• `fuzz`: OpenPBR / Zeltner LTC microfiber sheen (velvet, wool, moss, cloth); requires `fuzzWeight > 0`<br>• `subsurface`: non-skin subsurface scattering (jade, marble, wax, translucent plastic); requires `subsurfaceThickness > 0` |
| `packing` | `string` | `"orm"` / `"pbr"` / `"rmo"` / `"rma"`<br>`"gltf"` / `"ue"` / `"arm"` / `"aorm"`<br>`"mro"`<br>`"vanilla"` | Auto<br>(inherits `orm` on L1; else `vanilla`) | RGB channel packing of `_s` / `_orm` / `_pbr`:<br>• `orm` / `pbr` / `rmo` / `rma`: `R=Roughness, G=Metallic, B=AO`<br>• `gltf` / `ue` / `arm` / `aorm`: `R=AO, G=Roughness, B=Metallic` (direct glTF 2.0 / ARM support)<br>• `mro`: `R=Metallic, G=Roughness, B=AO`<br>• `vanilla`: force L0 SpecGloss decoding |
| `roughness` | `number` | `0.04 – 1.0` | Unset | **Absolute override** for base roughness (takes precedence over `roughnessScale`) |
| `roughnessScale` | `number` | `0.05 – 4.0` | `1.0` | Multiplier applied to sampled roughness |
| `metallic` | `number` | `0.0 – 1.0` | Unset | **Absolute override** for metallic (takes precedence over `metallicScale`) |
| `metallicScale` | `number` | `0.0 – 4.0` | `1.0` | Multiplier applied to sampled metallic |
| `dielectricF0` | `number` | `0.0 – 0.16` | `0.04` | Normal-incidence dielectric reflectance $F_0$ (water `0.02`, common plastics `0.04`, glass `0.043`, ruby/sapphire `0.08`, diamond `0.16`) |
| `ior` | `number` | `1.0 – 2.5` | `1.5` | Physical index of refraction (shared across opaque and translucent paths). If `dielectricF0` is omitted, derives $F_0 = \min(((n-1)/(n+1))^2, 0.16)$ |
| `coatStrength` | `number` | `0.0 – 1.0` | `0.0` | Clear coat coverage weight (`model = "clearcoat"` only; energy-conserving polyurethane $F_0 = 0.04$ top layer) |
| `coatRoughness` | `number` | `0.04 – 1.0` | `0.08` | Clear coat roughness (glossy fresh paint `0.05 – 0.08`, worn/scratched lacquer `0.15 – 0.30`) |
| `fuzzWeight` | `number` | `0.0 – 1.0` | `0.0` | Fuzz sheen weight (`model = "fuzz"` only) |
| `fuzzRoughness` | `number` | `0.05 – 1.0` | `0.5` | Fuzz scattering lobe width (velvet `0.25 – 0.45`, burlap/felt `0.6 – 0.9`) |
| `fuzzColor` | `[r, g, b]` | `0.0 – 1.0` per channel | `[1, 1, 1]` | Linear RGB grazing sheen color (e.g., burgundy velvet `[0.95, 0.72, 0.75]`) |
| `subsurfaceThickness` | `number` | `0.0 – 1.0` | `0.0` | Subsurface transmission strength (`model = "subsurface"` only) |
| `subsurfaceWrap` | `number` | `0.05 – 1.0` | `0.5` | Diffuse wrap softness across the terminator |
| `subsurfaceColor` | `[r, g, b]` | `0.0 – 1.0` per channel | `[1, 1, 1]` | Linear RGB subsurface transmission tint (e.g., warm wax `[1.0, 0.78, 0.52]`, jade `[0.25, 0.85, 0.45]`) |
| `aoStrength` | `number` | `0.0 – 2.0` | `1.0` | Material AO influence (`0.0` ignores B-channel AO, `1.0` standard) |
| `parallaxScale` | `number` | `0.0 – 4.0` | `1.0` | Object & per-layer terrain POM depth multiplier (`0.0` disables POM for that material/layer) |

---

## 5. Glass, Translucency & Sheer Fabric Guide (`Translucency`)

### 5.1 Why Glass Must Use `.bgem` (Effect Shader)

In Fallout 4, `.bgsm` (Lighting Shader) renders into the deferred G-Buffer (opaque or hard AlphaTest cutouts only) and cannot blend physically over the background. **All real glass, bottles, cups, clear plastics, lenses, helmet visors, and sheer curtains must use `.bgem` (`BSEffectShaderProperty`) with standard alpha blending (`SrcAlpha / InvSrcAlpha`).**

> [!NOTE]
> `Translucency` pairs with `VanillaPBR`, `DynamicCubemaps`, and `LightLimitFix` for live reflections and clustered forward lighting (all enabled by default in the main release).

### 5.2 L1 Texture Slot Semantics for Translucent Materials (`.bgem` + `*_orm.dds`)

The translucent pipeline models a **transmissive glass body + surface dirt/paint substrate** using the same L0/L1/L2 entry system and unified BRDF:

| `.bgem` Slot | Texture & Format | Channel Semantics |
| :--- | :--- | :--- |
| `Base Texture` | `*_d.dds` (`BC7_UNORM_SRGB`) | **RGB** = surface dust, grime, paint, water stains, paper labels, or gold leaf color;<br>**A** = substrate coverage (`0` = clean transparent glass, `1` = fully opaque paint/label) |
| `Normal Texture` | `*_n.dds` (`BC5_UNORM`) | Tangent-space normal (DirectX Y-) driving reflections, frosted roughness AA, and refraction offset |
| `Environment Mapping Mask` | `*_orm.dds` or `*_pbr.dds` (`BC7_UNORM`, linear) | **R** = glass/surface roughness (`0.04` crystal-clear; higher values automatically trigger frosted background blur);<br>**G** = substrate metallic (e.g., gold trim/foil decals over glass);<br>**B** = substrate AO;<br>**A** = **relative body thickness & presence mask** (`0.0` = clipped cutout, `1.0` = nominal thickness driving Beer-Lambert tint; fill `255` if uniform) |
| `.bgem` `BaseColor` | Material property | Default L1 transmission color when `transmittanceColor` is not specified in JSON |
| `.bgem` `TwoSided` flag | Material property | Controls automatic dual-pass rendering for `thin` / `fabric` unless overridden by `twoSided` in JSON |

> [!IMPORTANT]
> **Hollow Single-Shell Glass Vessels (bottles, tumblers, test tubes, lampshades)**:
> The pipeline natively runs **automatic dual-pass rendering (Pass 1 `CullFront` inner/back walls → Pass 2 `CullBack` outer/front walls)** with `ZWrite = 0` on all translucent glass, eliminating vanilla FO4 self-occlusion artifacts. Author a clean single-shell mesh and enable `TwoSided` in `.bgem` (or `"twoSided": true` in JSON) for physically accurate front-and-back reflections and absorption.

### 5.3 Translucent-Specific L2 Sidecar JSON Keys

These keys can be combined freely with Section 4.2 surface keys in the **same `.json`** file:

| Key | Type | Valid Range / Values | Default | Description |
| :--- | :--- | :--- | :--- | :--- |
| `translucent` | `string` | `"thin"`<br>`"solid"`<br>`"fabric"`<br>`"none"` | Auto-inferred from `.bgem` blend mode (standard Alpha Blend → `thin`) | Optical transmission model:<br>• `"thin"`: thin-walled medium (windows, bottles, cups, visors; energy-conserving multi-bounce thin transmission; roughness `> 0.1` automatically blurs the background)<br>• `"solid"`: solid refractive volume (crystal spheres, thick lenses, gems, ice; spherical refraction + thickness absorption + Pass 2 internal TIR)<br>• `"fabric"`: sheer cloth (curtains, gauze, nets; view-angle-dependent fiber coverage)<br>• `"none"`: **opt out of Translucency** and keep vanilla Effect Shader (for flames, holograms, light beams, steam) |
| `transmittanceColor` | `[r, g, b]` | `0.0 – 1.0` per channel | Auto (from `.bgem` BaseColor or environment) | Normal-incidence **linear RGB transmission color** (e.g., clear glass `[0.96, 0.98, 0.97]`, green bottle `[0.22, 0.62, 0.25]`, amber vial `[0.78, 0.42, 0.12]`) |
| `ior` | `number` | `1.0 – 2.5` | `1.5` | Index of refraction (governs Fresnel reflectance, `solid` refraction angle, and TIR critical angle) |
| `dispersion` | `number` | `0.0 – 2.0` | `0.0` | Chromatic dispersion (`20 / Abbe number` per glTF `KHR_materials_dispersion`; `solid` only — crown glass `0.33`, flint/crystal `0.55`, diamond `0.45`) |
| `thickness` | `number` | `0.01 – 1000.0` (**cm**) | Auto (mesh bounding sphere diameter) | Physical thickness in centimeters (`solid` only), controlling refraction offset and Beer-Lambert absorption depth |
| `twoSided` | `bool` | `true` / `false` | Auto | • `thin` / `fabric`: `true` forces `CullFront → CullBack` dual pass; `false` forces single-pass `CullBack`; omitted follows `.bgem` `TwoSided`<br>• `solid`: `true` (default) enables Pass 2 internal reflection + TIR ring; `false` renders outer refraction only |
| `filmOpacity` | `number` | `0.0 – 4.0` | `1.0` | Multiplier on surface dirt/paint opacity (`0.0` turns dusty vanilla panes crystal-clear; `> 1.0` boosts painted/dirty coverage) |
| `filmRoughness` | `number` | `0.04 – 1.0` | Auto (L0 dirt defaults to matte `0.72` or `_s.G` mapped `[0.25, 0.92]`) | Independent roughness for surface dirt/paint, **fully decoupled from clean-glass `roughness`** (e.g., glossy `roughness: 0.05` glass with matte `filmRoughness: 0.80` dust/labels) |

---

## 6. Landscape (`LANDSCAPE`) Per-Layer PBR, Parallax & Contact Blending

Fallout 4 landscapes do **not** use `.bgsm` files — each ground layer is defined by an ESP **`LTEX` → `TXST`** record binding `Diffuse`, `Normal`, and `Specular` textures, with up to 4 layers blended per terrain quad.

Commonwealth Shaders evaluates each terrain layer independently (`FO4PBR::EvaluateTerrainLayer`) into a unified Metallic-Roughness surface **before** physical weight blending, seamlessly matching `LAND_LOD_BLEND` transitions. Vanilla L0 layers and new L1/L2 PBR layers can coexist on the same quad with zero cross-contamination.

### 6.1 Two Integration Paths (ESP vs. Texture-Only)

| Approach | Best For | Specular Filename & Format | JSON Required? | Matching Rule |
| :--- | :--- | :--- | :--- | :--- |
| **Method A: L1 Zero-JSON Direct Read** | Landscape overhauls with an ESP editing `TXST` records | Point `TXST` Specular slot to **`*_orm.dds`** or **`*_pbr.dds`** in **linear `BC7_UNORM`** (3/4 channels) | **No** | Suffix & channel format detected automatically (`R=Roughness, G=Metallic, B=AO, A=Height`) |
| **Method B: Texture Replacer + L2 JSON (Zero ESP Conflicts)** | Drop-in vanilla `*_s.dds` replacers without an ESP, or reusing glTF/Substance **ARM** maps directly | Keep vanilla `*_s.dds` path (e.g., `Textures\Landscape\Ground\SanctuaryDirt01_s.dds`) saved as **linear `BC7_UNORM`** | **1 minimal JSON** in `Data\PBRMaterials\` | Match priority: **1. Specular texture path (`*_s` / `*_orm`) → 2. Diffuse texture path (`*_d`)** |

> [!TIP]
> **Zero-ESP Texture Replacer Example (glTF / Substance `ARM` terrain maps)**:
> Replace vanilla `Data\Textures\Landscape\Ground\SanctuaryDirt01_d.dds`, `_n.dds`, and `_s.dds` (saved as linear `BC7_UNORM`: `R=AO, G=Roughness, B=Metallic, A=Height`) and add `Data\PBRMaterials\Landscape\Ground\SanctuaryDirt01_s.json`:
> ```json
> {
>   "packing": "gltf",
>   "parallaxScale": 1.0
> }
> ```
> (`"ue"`, `"arm"`, and `"aorm"` are aliases of `"gltf"`; use `"packing": "orm"` for `R=Roughness, G=Metallic, B=AO`. Zero ESP edits needed.)

### 6.2 Landscape Texture Set & Format Contracts

| `TXST` Slot | Filename | Recommended DXGI Format | Color Space | Semantics & Physical Calibration |
| :--- | :--- | :--- | :--- | :--- |
| `Diffuse` | `*_d.dds` | **`BC7_UNORM_SRGB`** (or `BC1_UNORM_SRGB`) | **sRGB** | **Physical BaseColor**: dry soil/gravel/grass/rock should sit around **sRGB `55 – 170` (linear `0.04 – 0.40`)**; avoid uncalibrated bright scans that blow out in sunlight or crushed blacks |
| `Normal` | `*_n.dds` | **`BC5_UNORM`** | Linear | Tangent-space normal, **DirectX Y- (green down)**; flip G when exporting from Blender / OpenGL |
| `Specular` | L1: `*_orm.dds` / `*_pbr.dds`<br>L2: `*_s.dds` | **`BC7_UNORM`** (4-channel linear; **never `BC5_UNORM`, `BC1_UNORM`, or `_SRGB`**) | **Linear** | • **L1 / `"packing": "orm"`**: `R=Roughness`, `G=Metallic`, `B=MaterialAO`, `A=Height`<br>• **L2 `"packing": "gltf"` / `"arm"`**: `R=MaterialAO`, `G=Roughness`, `B=Metallic`, `A=Height`<br>• Fill AO with `255` if unbaked; natural soil/rock/grass/sand/asphalt must keep **`Metallic = 0`** |

### 6.3 Landscape Alpha (`A`) Height Map Contract (Three Systems, One Channel)

The **Alpha (`A`) channel** of each landscape `BC7_UNORM` map simultaneously drives:
1. **3D Terrain Parallax (`EnableTerrain`)** and **parallax soft shadows (`EnableShadows`)**;
2. **Height-based 4-layer blending (`EnableHeightBlending`)**: cobbles and stones emerge above recessed dirt, sand, and fallen leaves;
3. **Height-contrast terrain contact blending (`TerrainBlending`)**: rocks, walls, foundations, and road slabs interlock grain-by-grain against real terrain height (layers without height maps fall back automatically to luminance + normal proxy height).

**Four Export Requirements:**
1. **Alpha-capable format**: `BC7_UNORM` (recommended), `BC3_UNORM`, `BC2_UNORM`, or `R8G8B8A8_UNORM`;
2. **Complete mipmap chain**: Generated down to coarsest mip **`<= 4` px** (e.g., 12 mips to `1×1` for 2048²);
3. **Value range**: `0` (black) = deepest crevice, `255` (white) = highest stone crest; stretch usable height across **`[15 .. 240]`** with mean around **`110 – 150` (`0.43 – 0.59`)** so it cleanly passes `< 254.5 / 255` activation while providing crisp blending contrast;
4. **Flat surfaces where POM is unwanted (smooth asphalt, poured concrete)**:
   - **Recommended**: Keep subtle micro-grain height in `A` and set `"parallaxScale": 0.0` in L2 JSON (disables POM while keeping crisp grain interlock for `TerrainBlending`);
   - Or fill `A` with uniform `255` (`1.0`) for zero-cost POM skip and automatic proxy-height fallback.

### 6.4 Landscape Physical Calibration & Best Practices

- **Keep dry roughness realistic (do not fight `WetnessEffects`)**:
  - Dry dirt / mud / grass / leaf litter: `Roughness = 0.80 – 0.96`
  - Dry rock / gravel / rough concrete: `Roughness = 0.65 – 0.85`
  - Rain sheen and standing puddles are computed physically by `WetnessEffects` during wet weather — never bake wet glossiness into dry ground roughness.
- **Per-layer advanced shading models (optional via L2 JSON)**:
  - All Section 4.2 surface keys work per terrain layer (e.g., `"model": "fuzz"` on moss, `"model": "clearcoat"` on thin ice/wet silt, per-layer `"parallaxScale"`). When an advanced layer's weight is `>= 0.45`, the dominant advanced layer drives that pixel's shading class.
- **Seamless tiling**: Vanilla FO4 terrain tiles roughly every `3.5 – 4 m`. Remove strong low-frequency light/dark blotches or diagonal streaks so textures pair cleanly with `TerrainVariation`.
- **Distant LOD color alignment**: `LAND_LOD_BLEND` blends near 4-layer PBR smoothly into `LOD_LANDSCAPE`. If a landscape overhaul dramatically changes overall ground hue (e.g., desert to green grass), regenerate distant terrain diffuse LODs with **xLODGen / FO4LODGen**.
- **In-game verification**: Inspect `pbr_l1_landscape_layers` / `pbr_l2_landscape_layers` telemetry and use `Shift+F2` debug views (`pbr-roughness`, `pbr-ao`, `pbr-model`, `pbr-f0`) to verify all 4 layers decode cleanly.

---

## 7. Specialized Pipeline Exclusions (Do Not Target with PBR JSON)

The following material classes are shaded by dedicated pipelines and skipped by the PBR registry:

- **Character Skin** (`Face` / `SkinTint`): handled by `Skin` (Burley SSS + micro-normals).
- **Character Hair** (`HairTint`): handled by `HairSpecular`.
- **Character Eyes** (`EyeReflect`): handled by the built-in corneal model ($F_0 = 0.027$, `roughness = 0.10`).
- **Foliage Leaves & Grass** (`Grass`, `TREE_ANIM + AlphaTest`, two-sided backlit foliage): handled by `Foliage`.
  - *Foliage texture note*: leaves/grass store `LeafTranslucencyMask` in `B` and `1.0` in `A` of a `BC7_UNORM` `_s.dds`; bark with parallax stores `B = 0`, `A = Height` and uses Section 3 object POM.
- **Deferred Decals** (`Decal` / `DynamicDecal`): handled directly by deferred decal PBR encoding.
- **Pip-Boy & UI Screens** (`PipboyScreen` / `MenuScreen`).

---

## 8. Copy-Paste JSON Templates

### 8.1 Car Paint / Painted Power Armor (`ClearCoat`)

`Data\PBRMaterials\Armor\PowerArmor\T60_HotRod.json` *(inherits L1 `*_orm.dds` automatically)*

```json
{
  "model": "clearcoat",
  "coatStrength": 1.0,
  "coatRoughness": 0.06
}
```

### 8.2 Velvet / Wool / Moss (`Fuzz`)

`Data\PBRMaterials\Clothes\VelvetDress.json`

```json
{
  "model": "fuzz",
  "fuzzWeight": 0.85,
  "fuzzRoughness": 0.35,
  "fuzzColor": [0.92, 0.72, 0.75]
}
```

### 8.3 Jade / Candle Wax / Milky Plastic (Non-Skin `Subsurface`)

`Data\PBRMaterials\Props\CandleWax.json`

```json
{
  "model": "subsurface",
  "roughness": 0.38,
  "subsurfaceThickness": 0.75,
  "subsurfaceWrap": 0.65,
  "subsurfaceColor": [1.0, 0.76, 0.45]
}
```

### 8.4 Direct glTF / Blender / Substance `ARM` Texture (Zero Repacking)

`Data\PBRMaterials\MyMod\SciFiCrate.json` *(`R=AO, G=Roughness, B=Metallic, A=Height`)*

```json
{
  "packing": "gltf",
  "aoStrength": 1.0,
  "parallaxScale": 1.2
}
```

### 8.5 Disable POM on a Specific Alpha Material (or Scale Depth)

`Data\PBRMaterials\Architecture\PaintedWood.json`

```json
{
  "parallaxScale": 0.0
}
```

### 8.6 Hollow Single-Shell Green Beer Bottle (`thin` + Matte Paper Label)

`Data\PBRMaterials\Props\BeerBottleGreen.json` *(uses `.bgem`)*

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

### 8.7 Solid Dispersive Crystal Sphere / Thick Lens (`solid` + Internal TIR)

`Data\PBRMaterials\Props\CrystalLens.json` *(uses `.bgem`)*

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

### 8.8 Sheer Curtain (`fabric`)

`Data\PBRMaterials\SetDressing\SheerCurtain.json` *(uses `.bgem`)*

```json
{
  "translucent": "fabric",
  "roughness": 0.85,
  "twoSided": true,
  "filmOpacity": 1.0
}
```

### 8.9 Opt an Effect `.bgem` Out of Glass Shading (`none`)

`Data\PBRMaterials\Effects\HologramBeam.json`

```json
{
  "translucent": "none"
}
```

### 8.10 Zero-ESP Terrain Texture Replacer (`gltf` ARM + Parallax Height)

`Data\PBRMaterials\Landscape\Ground\SanctuaryDirt01_s.json` *(for linear `BC7_UNORM` `SanctuaryDirt01_s.dds`)*

```json
{
  "packing": "gltf",
  "aoStrength": 1.0,
  "parallaxScale": 1.2
}
```

### 8.11 Smooth Asphalt Road (Disable POM, Keep Height Map for Curb Interlock)

`Data\PBRMaterials\Landscape\Ground\Asphalt01_s.json`

```json
{
  "packing": "orm",
  "parallaxScale": 0.0
}
```

---

## 9. In-Game Verification & Troubleshooting Checklist

1. **Check JSON load logs** in `Documents\My Games\Fallout4\F4SE\CommonwealthShaders.log`:
   - Success: `Unified PBR: loaded N sidecar JSON material overrides from Data\PBRMaterials`
   - Parse/range error: `PBR sidecar JSON skipped (<path>): <reason>`
   - *Note*: The JSON registry is scanned at startup; restart Fallout 4 after adding or editing JSON files.
2. **In-game panel debugging (`Shift+F2`)**:
   - Under **Materials**, toggle **Split-Screen** comparison (vanilla left vs. unified PBR right).
   - Inspect per-channel diagnostic views:
     * **PBR views**:
       - `pbr-basecolor`: verify linear albedo (bare metals should appear bright metallic, not black)
       - `pbr-roughness`: white = rough, black = smooth (inverted output usually means a legacy Gloss map was supplied)
       - `pbr-metallic`: confirm clean conductor/dielectric separation
       - `pbr-ao`: completely black surface means the `*_orm.dds` **B channel was left `0` instead of `255`**
       - `pbr-model`: verify active shading class (`DefaultLit` / `ClearCoat` / `Fuzz` / `Subsurface`)
       - `pbr-f0` / `pbr-ibl`: verify custom `ior`/`dielectricF0` and live environment reflections
     * **Translucency views**:
       - `translucency-model`: blue = Thin, green = Coat, red = Opaque, yellow = Solid, purple = Fabric
       - `translucency-source`: blue = L0 Vanilla, green = L1 ORM, yellow = L2 Sidecar JSON
3. **Common Issues**:
   - **`*_orm.dds` is ignored**: verify DXGI format — 2-channel `BC5_UNORM` is rejected; re-export as 3/4-channel linear `BC7_UNORM`.
   - **Object looks pitch-black in ambient light**: B channel (AO) in `*_orm.dds` is `0`; fill with `255`.
   - **Washed-out metals & wrong roughness**: `*_orm.dds` was saved as `BC7_UNORM_SRGB`; re-export as linear `BC7_UNORM`.
   - **Parallax does not activate**: ensure an alpha-capable format, full mipmap chain (`<= 4×4` coarsest mip), and coarsest-mip Alpha average `< 254.5 / 255`.
   - **Single-shell bottle/cup missing back wall**: confirm the material is `.bgem` (not `.bgsm`) with `TwoSided` enabled or `"twoSided": true` in JSON.
