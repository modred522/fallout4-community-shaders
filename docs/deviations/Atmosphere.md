# Sky & Atmosphere

FO4-original replacement for upstream's Physical Sky, Exponential Height Fog and Atmosphere and Fog: one pipeline for
the sky, aerial perspective, height fog, froxel volumetric lighting and (later) volumetric clouds, scheduled for a
DX11 frame budget. Built on Hillaire 2020 for the atmosphere; upstream's code is a reference, not a source.

## Phases

| Phase | Content | Status |
|---|---|---|
| P0 | Frame scheduler (every frame / interval / on change / sliced), per-pass GPU timing, FO4SharedData block, light unit calibration | Done |
| P1 | Transmittance, multiple-scattering and per-light sky-view LUTs; sky shader consumer (dome, sun, moon, stars, relit 2D clouds) | Done |
| P2 | Far-field aerial perspective volume and analytic height fog in every native fog consumer (6 DFComposite families, Effect, DistantTree, Water, the sky and clouds) | Done |
| P3 | Near-field froxel volumetric lighting: sun/moon through the transmittance LUT and the Volumetric Shadows VSM, sky ambient, wind-driven noise, temporal reprojection, optional checkerboard injection, quality presets, adaptive tile size, GFSDK godrays turned down (240x135x64 at 4K: 0.15 ms) | Done |
| P4 | Local lights in the froxel volume (Light Limit Fix clusters, local shadows, shadow casters included), interior fog from the cell's lighting, the stock fog color for covered weathers (0.11 ms inject in the Third Rail) | Done |
| P5 | Volumetric cloud framework: cloud shadow map, crepuscular rays in the far field, cloud provider interface, budget slot | Pending |

## Design against upstream

| Kind | Upstream | FO4 | Why |
|---|---|---|---|
| Extension | Physical Sky keeps its own aerial perspective LUT, SkyTail and AccumShadow; Atmosphere and Fog adds a three-cascade froxel atlas (to 40 km); Exponential Height Fog keeps standalone volumes | One near-field froxel volume (to the shadow distance) plus a 32^3 far-field volume and analytic fog | Fog and atmosphere were maintained up to three times and differed by feature combination; far froxels hold nearly uniform media |
| Extension | Transmittance and multiple-scattering LUTs dispatch every frame | Rebuilt only when the medium changes, at most every 4th frame during weather transitions (`FrameScheduler`) | They depend on the medium only; the sky-view LUT (0.017 ms at 4K, resolution independent) stays per frame |
| Extension | One sky-view LUT relative to the sun | A slice per light (sun, moon), azimuth mapped as sqrt(azimuth / pi) for density near the light | The moon breaks the sun's symmetry; the aerosol peak needs resolution near the light |
| Extension | Post-water composite through a pattern-scanned hook | Consumers sample the shared LUTs and volumes in their own shaders | FO4 draws the sky after the deferred composite and has no post-water boundary |
| Extension | Physical units with Linear Lighting; sun illuminance set by hand | FO4 light units: the game's directional light divided by this model's transmittance gives the top-of-atmosphere illuminance (sun and moon, smoothed), and radiance is scaled by pi because FO4 lights carry no 1/pi (`DFLight.hlsl` diffuse = color x NdotL) | The sky's brightness follows the weather's authored sunlight and moonlight |
| Extension | Weather presets by worldspace whitelist | Aerosol density from the distance at which the weather's fog reaches half (near, far and power from FNAM), NAC clear = 1, blended through transitions | NAC keeps the fog far distance at 600000 in every weather and sets density through the fog power |
| Extension | Sun disc and clouds relit physically | Sun, moon and glare keep the authored brightness with the transmittance's hue; clouds blend their authored color toward the atmosphere's light (`CloudRelight`); `AuthoredBlend` brings back the weather's sky colors | Keeps NAC and vanilla art direction available |
| Divergence | Henyey-Greenstein aerosol phase | Cornette-Shanks | Closer to measured aerosol phase functions (Hillaire 2020 also uses it) |
| Extension | Sun elevation from the sky's sun | Inside the climate's sunrise and sunset windows the sky's sun is raised (never lowered) toward a mapping of the window onto -6 to +6 degrees (`TwilightLift` caps it) | FO4 lights the climate window (5:00-9:00 for NAC) as dawn while the disc is still 9 degrees under the horizon at 6:00 |
| Extension | Sky brightness from physical illuminance only | The sky's mean luminance follows the game's ambient (DALC on an up-facing surface times pi times 0.65) by `AuthoredBrightness` (0.8) of the log ratio | The user keeps NAC's sunlight and ambient; a sky darker than them made auto exposure lift the scene 1.5-3 times and dimmed the sky-cube ambient. Calibrated at a clear NAC noon with exposure locked |
| Extension | One clear-sky model for every weather | Cloudy, rainy and snowy weathers (DATA flags) and grey authored skies (saturation) keep their authored dome; sun, moon, glare and clouds stay physically tinted | A clear-sky model cannot light cloud cover or precipitation until volumetric clouds and fog exist (P2, P5) |
| Divergence | Single-scattering planet shadow is a hard test | Soft over about a degree (sun disc, refraction, forward scattering) | A hard test drew the terminator as a line across twilight skies |
| Divergence | Sky-view steps t = ((i + 0.3) / N)^2, 30 steps | t = (i / N)^1.5, 48 steps (0.026 ms at 4K) | Twilight rays toward the horizon run about 1000 km; the quadratic spacing left 70 km gaps that switched the lit stretch on in bands |
| Forced | Stock sky dither | The physical dome and glare go undithered | The 8-pixel dither, upscaled, showed as a grid over the smooth physical sky; the scene target is FP16 |
| Extension | Exponential Height Fog: authored density, falloff and colors per scene | The weather's FO4 fog becomes an exponential height fog: extinction least-squares fitted to the stock curve over 30 m to 3 km (interiors 1 m to 60 m), height profile from the near height mid and range and the high density scale, the maximum opacity kept; lit by the sun and moon (transmittance LUT, Henyey-Greenstein g 0.5) and the sky's ambient | NAC's fog lives in the stock curve's power (0.08 to 0.32); low powers are an immediate veil and interior powers a late wall, which a single matched point overshot |
| Extension | Aerial perspective from a 32^3 LUT built with the view | Built at PreDeferredComposite from the substrate's camera (0.015 ms), consumers sample it by screen UV and distance; the ambient (0.005 ms) is a 64-direction reduction of the sky-view LUT plus the ground | FO4 sets the frame's camera after PreWaterUpdate |
| Extension | One fog color source | Covered weathers (authored sky share) take the weather's authored fog color and a desaturated haze, so the fog matches the authored sky they keep | The clear-sky model's blue ambient turned NAC fog and rain blue |
| Divergence | Native fog math stays and adds | The native result is replaced where the feature produced (DFComposite cost unchanged, 1.51 ms) | One fog model, no double fog |
| Extension | Froxel shadows from the shadow map with PCF taps per froxel | One tap of Volumetric Shadows' blurred variance map (cascades 0-1) | Soft shafts at one sample; the VSM already exists for the lighting lobes |
| Extension | Atmosphere and Fog's three cascaded grids to 40 km | One grid to the volumetric range (250 m, quadratic slices), the analytic fog beyond it composited in front of the surface | Shadows only exist within the cascades; beyond them the medium is uniform and the analytic integral is exact |
| Extension | Volumetric fog replaces nothing in the screen-space godrays | Sky Sync's godray hook scales the NVIDIA godrays by `NativeGodrays` (0) while the froxels run | Avoids doubled shafts |
| Extension | Screen volumes sampled by every view | Consumers check the pixel's ray against the main camera's ray through its UV and use the analytic fog in other views (sky reflection cube, water reflections) | The volumes follow the main camera |
| Extension | Volumetric lights from the scene's light list per froxel | Light Limit Fix's clusters by (UV, view depth), each light's color at the point with its cone and local shadow; shadow casters without a local shadow count unshadowed (the forward filter skips them) | Interior lamps are mostly shadow casters |
| Extension | One fog color per scene | Covered weathers and interiors take the stock fog color each native site computes (scales, height and time blends included); the froxel volume carries the physical share and the local lights | The weather's raw fog color rendered NAC's night fog too bright |
| Forced | Per-frame work at PreWaterUpdate only | Also at PreDeferredPrePass, once a frame | Interiors run no water update |
