# Post Processing

Ported slices: Histogram Auto Exposure, COD Bloom, Color Grading (LUT generator and tone mappers). `bloom.cs.hlsl` and
`ColorGrading/` are consumed unchanged through `xmake\shared.lua`; the histogram is an FO4 copy (see below).

| Kind | Upstream | FO4 | Why |
|---|---|---|---|
| Forced | The pipeline owns the tonemap draw (`Main_HDRTonemapBlendCinematic_Render`) and composites in its own passes | The passes run at the start of the imagespace chain on `kMain`; ISHDR's tonemap (`POSTPROCESS`, `FO4/PostProcessing/Tonemap.hlsli`) exposes, adds the bloom and samples the grading LUT in place of the native exposure, bloom and Hable curve | The FO4 tonemap attachment is not reverse engineered; ISHDR is already reconstructed |
| Forced | Composite and ColorGrading are separate passes after the chain | ISHDR applies upstream Composite's exposure and bloom tent and Apply.hlsli's log LUT lookup inline (same constants), then the vanilla gamma and LUT pass follows | One fullscreen pass, no extra targets |
| Forced | Adaptation range, bloom threshold and Purkinje are in EV100 of physical scene luminance | Limits and threshold are log2 of FO4 scene luminance; Purkinje is off | FO4 radiance has no physical unit; Linear Lighting is N/A |
| Divergence | Game cinematic (saturation, brightness, contrast) blends at 0 by default, tint at 0 | All three, tint and fade apply in full by default (`GameCinematic`, `GameTint`, `GameFade`) | FO4 imagespace modifiers (VATS, low health, fades) drive these values; weathers keep neutral values when NAC X Neutral PostFX or vanilla imagespaces are neutral |
| Forced | Bloom runs as raster passes with ROP accumulation | The compute form (`CS_Threshold`, `CS_Downsample`, `CS_Upsample` in the shared `bloom.cs.hlsl`) | The shared compute entry points need no raster state or blend objects |
| Divergence | GT7, 0 EV compensation, bloom mix 0.01, each set by hand | A `Look` fixes the curve and bloom mix and sets a base exposure the user's compensation adds to: ACES (default) and GT7 at -0.5 EV, AgX at -1 EV, ENB-style (Reinhard with a far white point, contrast and saturation 0.8, 60-90 % metering) at +1 EV, bloom mix 0.004; Custom unlocks them | In-game A/B (2026-11-29): GT7 clipped a third of bright SDR skies, AgX sat a stop brighter, and FO4's low-range radiance turned upstream's bloom mix into a veil |
| Forced | Tone mapper parameters are editable per curve | Each curve uses upstream's default parameters | Settings UI scope of the first port |
| Forced | HDR Display drives the LUT's HDR output and AutoHDR | With HDR active, ISHDR keeps the native HDR curve on the feature's exposure and bloom | FO4's HDR container expects the native linear paper-white output |
| Divergence | The histogram average keeps 10-90 % of the weight (constants) | `FO4/PostProcessing/HistogramCS.hlsl` reads the range from the constant buffer's padding (`MeteringLow`, `MeteringHigh`) | ENB-style highlight metering (about 60-90 %) keeps bright skies from blowing out |
| Extension | One exposure set | Night (game hour, ENB time-of-day ramps) and interior exposure offsets and darkest adaptation | ENB presets tune day, night and interiors apart |
| Extension | Upstream LUT stage grades scene-linear light | An optional creative LUT (ENB/ReShade strip image or Adobe .cube from `PostProcessing\LUTs`) grades the display-encoded image after the tone mapper | Lets presets reuse ENB and ReShade looks; no LUT ships |
| Forced | Purkinje fades in below EV100 1.5 and is full at -1 | Fade-in and full levels are log2 of the FO4 adapted luminance (-4 and -7); applied in ISHDR before the game cinematic; off by default as upstream | FO4 radiance has no physical unit |
| Extension | No night tint | An ENB-style night tint colors the darker tones at night (game hour), leaving bright lamps; the creative LUT keeps a share of its strength at night | ENB presets tint moonlight and soften their LUT at night |
| Pending | Local Exposure, Physical Glare, lens flares, DoF, motion blur, vignette, border, cinematic camera, OpenDRT settings UI | Not ported | Later slices |
