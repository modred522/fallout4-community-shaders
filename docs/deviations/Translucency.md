# Translucency

FO4-original extension, off by default: the translucent half of the unified PBR pipeline (`VanillaPBR`, `FO4/PBR.hlsli`).
Upstream's Extended Translucency edits lit alpha-blended `Lighting` geometry. FO4 gives such a shape an empty pass list
unless it is a decal, so its glass is `Effect` geometry with an environment cube, and those draws run
`FO4/Translucency/TranslucentForward.hlsl` instead of the stock pixel shader. The stock shader's bytes stay as they are.

A surface is a clear body with a substrate on it. The substrate is the opaque pipeline's `FO4PBR::Surface`, comes through
the same three entries and is lit by the same functions.

| Entry | Input |
|---|---|
| L0 | Vanilla `.bgem` textures, read as a film on clean glass |
| L1 | `*_orm.dds` / `*_pbr.dds` in the environment mask slot: roughness, metallic, AO, and the body's thickness in alpha. The color texture is the paint or dirt, its alpha the cover; the material's base color is the glass |
| L2 | `Data\PBRMaterials\<material path>.json` over either, with the opaque keys and `translucent` (`thin`, `solid`, `fabric`, `none`), `transmittanceColor`, `ior`, `dispersion`, `thickness` in centimeters |

| Kind | Stock FO4 | This feature | Why |
|---|---|---|---|
| Divergence | The reflection is multiplied by the texture alpha, so clean glass reflects nothing | The film keeps the share of the alpha that its own brightness earned beside the painted reflection, and all of its light; the glass reflects by Fresnel wherever the surface exists | Artists raised the alpha to make the painted reflection visible |
| Divergence | Authored cube times an authored strength of 0 to 30 | Screen-traced reflections of the picture before the glass, then the live cube, at the reflectance of the index of refraction | UE 5.7 traces in its translucent base pass too (`ForwardLightingCommon.ush`); it reads last frame's color, which repeats the glass's own reflections |
| Divergence | A cube painted copper or bronze colors a bottle's reflection | The cube's hue is the color of the glass (saturation above 0.4 to 0.7, an estimate from the cubes of the game's glass) | Live reflections replace the painted ones and would lose it |
| N/A | The smoothness channel of an object's own specular map | Not read for glass, as in stock | Nothing in the game shows it, and 18 materials carry values there that would frost their glass |
| Divergence | One alpha blend for all channels | Dual-source blend: added light and a per-channel transmittance | A colored film passes its own color |
| Divergence | | `thin`: two interfaces and every bounce between them, with the path length of the refracted ray | UE 5.7 `ThinTranslucentCommon.ush` and `PathTracingFresnel.ush` |
| Divergence | | `solid`: a refraction sphere as thick as the body, absorption, dispersion by `KHR_materials_dispersion` | HDRP `RefractionModelSphere` |
| Divergence | | `fabric`: threads whose cover grows with the view angle | The shared library's Extended Translucency |
| Divergence | Straight view through | Frosted glass blurs by the variance of UE's rough refraction (`Substrate.ush`) times the distance behind it. Each cone tap finds its own depth, so what touches the glass stays sharp and what stands in front of it does not smear | Glass behind glass is missing from the blurred picture |
| Divergence | The nearest four lights without shadows | Sun with shadows, clustered lights with voxel shadows, DDGI, the aerial fog | One lighting for every surface; without Light Limit Fix glass keeps its stock look |
| Fix | Effect variants with a view falloff turn the vertex normal twice by the object's rotation | The normal is the cross product of the tangents, which every variant turns once | The falloff and the reflection of a rotated pane peaked in its middle. On 99.8 percent of the game's glass the product is the authored normal |
| Divergence | The authored view falloff | Kept, except where it grows towards grazing angles: Fresnel and the path length replace it | That falloff imitates the same effect |
| N/A | Multiplied tints, membranes, Pip-Boy and UI screens, sky, weather, eye and particle distortion variants | Stock | Not glass surfaces |
