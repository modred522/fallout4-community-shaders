#pragma once

#include "Settings/SettingsSchema.h"

#include <array>
#include <cstdint>
#include <string_view>

namespace cs::features::atmosphere
{
	// The aerosol as the weather's description gives it (W3.3 step 5): single-scattering albedo, asymmetry and
	// Angstrom exponent, for the sky's Mie scattering (the scattering at 550 nm stays the medium's) and the world's haze.
	struct Aerosol
	{
		float albedo = 0.9f;
		float asymmetry = 0.8f;
		float angstrom = 0.0f;
	};

	struct Settings
	{
		// Sky.
		float skyBrightness = 1.0f;
		float starBrightness = 1.0f;
		// The sun and moon the sky draws itself outdoors. The disc's angular diameter (degrees; the real sun
		// 0.53) and its mean luminance over a white surface lit by the same sunlight: physically pi over its solid angle,
		// about 46,000 at 0.53 degrees, which bloom, local exposure and the anti-aliasing cannot carry.
		float sunDiameter = 0.53f;
		float sunDiscBrightness = 2000.0f;
		// Atmosphere.
		float haze = 1.0f;
		bool weatherHaze = true;
		float ozone = 1.0f;
		float groundAlbedo = 0.3f;
		float multipleScattering = 1.0f;
		// Night.
		float moonBrightness = 1.0f;
		// The moon's disc the sky draws: its mean luminance over a white surface lit by its own light. The game's
		// moon is drawn about six times wider than the real one, where physically its disc would sit about 1300 times above
		// that surface, far past the tone curve, so its texture would be lost. Under NAC's moonlight 30 matches the weather's
		// moon, 50 sits a little brighter with the maria intact and 80 starts to wash them out (2026-12-02, w03b_moon).
		float moonDiscBrightness = 50.0f;
		float nightAirglow = 0.002f;
		// Estimate (night_overhaul sign-off 2026-12-18; Kyba et al. 2011; Jechow et al. 2019): upward nocturnal diffuse
		// skyglow flux (FO4 radiance units, 60% of 0.002 clear-sky airglow) reflected back by cloud-deck reflectance
		// (1 - T_sky), keeping overcast/rain nights darker than clear full moon while preventing black crush.
		float nightCloudSkyglow = 0.0012f;
		// Sun illuminance (FO4 light units) until the sun light has been measured once.
		float sunIlluminance = 3.0f;
		// Fog: the weather's fog as a physical height fog lit by the sun, moon and sky, with the atmosphere's haze.
		bool fog = true;
		float fogDensity = 1.0f;
		// Volumetric light: the fog near the camera as froxels lit through the sun's shadows.
		bool volumetric = true;
		float volumetricRange = 250.0f;  // m
		// 0 low (24-pixel tiles, 48 slices), 1 high (16, 64), 2 ultra (12, 96).
		std::uint32_t volumetricQuality = 1;
		float volumetricHistory = 0.9f;
		float volumetricNoise = 0.35f;
		float volumetricNoiseSize = 40.0f;  // m
		bool volumetricCheckerboard = false;
		bool volumetricAdaptive = true;
		float volumetricBudget = 1.0f;  // ms
		float nativeGodrays = 0.0f;
		// Local lights in the froxel volume (Light Limit Fix clusters, with local shadows), and interiors.
		bool volumetricLocalLights = true;
		float localLightScattering = 1.0f;
		bool volumetricInteriors = true;
		// Exterior-to-Interior weather & diurnal time sync (Phase 3, signed off 2026-12-24 interior_phase6):
		// drives daylight XEMI windows/beams/bounce lights and kUseSkyLighting skylights from the real exterior
		// physical atmosphere, cloud deck, weather tint, and thunderstorm lightning (0% interference underground).
		bool syncExteriorWeatherIndoors = true;
		// Interior Overhaul Phase 5 (signed off 2026-12-24 interior_phase6): 50 m room-scale Froxel range,
		// GI voxel anti-wall-leak occlusion for unshadowed local lights, drifting suspended dust, DDGI low-frequency
		// air bounce replacing flat XCLL white veil, and shadow-cut synced skylight volumetric godrays.
		bool interiorVolumetricOverhaul = true;
		float interiorVolumetricRange = 50.0f;  // m (estimate: 5x near slice density vs 250 m outdoor range)
		float interiorDustNoise = 0.65f;        // estimate: room-scale 3D suspended dust density modulation
		float interiorDustSize = 6.5f;          // m (estimate: 5-8 m room-scale 3D dust cell size)
		float interiorDustPhaseG = 0.62f;       // estimate: forward-scattering indoor dust HG asymmetry (0.58-0.72)
		float interiorFogVeilKeep = 0.18f;      // estimate: share of legacy XCLL flat fog color kept for subtle tint
		float interiorAirBounce = 0.55f;        // estimate: DDGI low-frequency indirect air scattering weight
		// Cloud shadows in the fog and the aerial perspective (crepuscular rays), from the volumetric Beer Shadow Map or 2D cloud provider.
		bool cloudShadows = true;
		float cloudShadowStrength = 1.0f;
		float interiorFogDensity = 1.0f;
		// Volumetric clouds: single-layer 3D UDS low clouds beneath photographic middle/high sheets, driven by the weather description.
		bool volumetricClouds = true;
		float cloudCoverage = 1.0f;  // scale of the weather's coverage
		// Primary ray-march steps: 48 (2026-12-01, from 64), about 0.3 ms less at 4K with no visible change at 1:1.
		std::uint32_t cloudSteps = 48;
		// Scale of the sky light on the clouds: 0.8 (2026-12-01, from 1) with the sky light's occlusion and the ground light.
		float cloudAmbient = 0.8f;
		// Art scale of the light scattered many times inside the clouds over the light model's (1). A weather variable.
		float cloudMultipleScattering = 1.0f;
		float cloudNoiseBlur = 1.0f;     // scale of the noise filter's footprint (1: one pixel)
		float cloudDistance = 60.0f;     // km
		bool cloudReplaceLayers = true;  // the volumetric clouds replace the weather's 2D layers and their shadows
		bool cloudFreeze = false;        // development: the clouds hold still (the same clouds in every capture)
		std::uint32_t cloudCapture = 0;  // development: each new value writes the next 16 frames of the clouds' history to disk
		// UDS 3D volumetric low-cloud morphology and dynamics (Ultra_Dynamic_Sky.uasset defaults; all linearly blendable across
		// weather transitions with zero horizontal UV zoom).
		float cloudErosion = 1.2f;          // UDS 3D Erosion Intensity (3DCells_128 r^3 erosion multiplier)
		float cloudWisps = 0.24f;           // UDS High Frequency Noise Amount (3D_Cells_32 2-octave billow wisps)
		float cloudFloorVariation = 1.0f;   // multiplier on UDS Floor Variation (0.1..0.8 * 0.8)
		float cloudMacroVariation = 0.16f;  // UDS Macro Variation gain (large-scale coverage wave)
		float cloudEvolution = 1.0f;        // multiplier on UDS FormationVolume Z-evolution and 3DCells vertical convection roll
		// The high cloud layers (photographic textures, Data/Shaders/FO4/Atmosphere/HighClouds).
		std::uint32_t cloudMidTexture = 1;  // which altocumulus photograph (1, soft rows: the user's pick on 2026-11-30)
		float cloudHighShading = 0.6f;      // how much of the photographs' own shading lies over the lighting
		// The middle and high clouds are drawn by genus (weather framework W3.6; FO4/Atmosphere/CloudTraceCS.hlsl HighLayer):
		// every genus the description names, each with its texture and its optical depth from the description; the sheets
		// pass the light to what lies below them and the high sheet scatters as ice (the default since W3's switch-over).
		std::uint32_t cloudAltostratusTexture = 0;   // 0 a smooth sheet, 1 striated and thin
		std::uint32_t cloudCirrusTexture = 0;        // 0 the photograph (fibratus), 1 hooked (uncinus)
		std::uint32_t cloudCirrostratusTexture = 0;  // 0 an even veil (nebulosus), 1 fibrous (fibratus)
		std::uint32_t cloudCirrocumulusTexture = 0;  // 0 even grains, 1 grains in rows (undulatus)
		float cloudAccumulation = 0.9f;              // the history's share where a texel is traced again (0.9: about twenty frames)
		std::uint32_t cloudResolution = 0;           // the clouds' history: 0 half the screen's resolution (traced at a quarter), 1 full (traced at half)
		float cloudLightErosion = 1.0f;              // > 0: near light samples read 3DCells_128 erosion so cloud billows shade one another
		std::uint32_t cloudLightSamples = 6;         // samples toward the light per step, at geometric distances
		float cloudLightStep = 0.05f;                // km to the first of them
		float cloudSkyDirection = 1.0f;              // the sky light on a surface facing back along the view (L1 harmonics) over the sphere's mean
		// How far the diffused light deep in a cloud turns to the sky light's colour: an art parameter (physically 0; W3.3 step 6).
		// 0 since W3's switch-over (review item 9, 2026-12-06): the cloud deck's own light makes decks grey; 0.5 had been set
		// to make them as grey as NAC's (2026-12-01).
		float cloudDeepTint = 0.0f;
		std::uint32_t cloudDebugView = 0;  // development views: 1 the optical depth toward the light, 2 the light alone, 3 the sky light alone, 4 the opacity, 5 single scattering, 6 multiple scattering
		float cloudAmbientAO = 0.5f;       // how much 3D-eroded cloud solidity dims the sky light (1: Nubis 2022's sqrt(1 - field))
		// Storm & wind dynamics (W6.1 CloudLightning signed off default-on 2026-12-14 w6_1_thunderstorm_video_v2;
		// Stage A CloudLightningBolts signed off default-on 2026-12-14 w6_a_lightning_bolts_v4; WindGusts stays default-off).
		bool cloudLightning = true;       // 3D thunderstorm lightning illuminating volumetric clouds, cloud cube / water reflections and near-field froxels
		bool cloudLightningBolts = true;  // 3D procedural branching CG / cloud-underside IC lightning bolts synced to the unified strike state
		float lightningIntensity = 1.0f;  // art multiplier on the physical ~25,000 K lightning plasma illuminance (weather variable)
		bool windGusts = false;           // atmospheric boundary-layer gusts (Wieringa 1973 / WMO) modulating cloud & fog drift
		float windGustStrength = 1.0f;    // art multiplier on wind gust amplitude and storm convection surge (weather variable)
		// Quality.
		std::uint32_t skyViewSteps = 48;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "SkyBrightness", "Sky brightness", &Settings::skyBrightness, settings::Range{ 0.05f, 8.0f }, settings::Range{ 0.1f, 4.0f } }.Help("Scale of the physical sky's radiance."),
			settings::Field{ "StarBrightness", "Star brightness", &Settings::starBrightness, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the stars after atmospheric extinction."),
			settings::Field{ "SunDiameter", "Sun diameter", &Settings::sunDiameter, settings::Range{ 0.1f, 5.0f }, settings::Range{ 0.2f, 3.0f } }.Help("Angular diameter of the sun's disc the sky draws (Fix: the sky draws the sun and moon); the real sun is 0.53 degrees."),
			settings::Field{ "SunDiscBrightness", "Sun disc brightness", &Settings::sunDiscBrightness, settings::Range{ 1.0f, 100000.0f }, settings::Range{ 10.0f, 50000.0f } }.Help("The drawn disc's mean luminance over a white surface lit by the same sunlight, before the atmosphere dims and reddens it along the view. Physically it is pi over the disc's solid angle (about 46,000 at 0.53 degrees); lower keeps bloom and local exposure in range."),
			settings::Field{ "Haze", "Haze", &Settings::haze, settings::Range{ 0.0f, 20.0f }, settings::Range{ 0.1f, 10.0f } }.Help("Aerosol density multiplier: whiter, brighter skies and redder sunsets."),
			settings::Field{ "WeatherHaze", "Haze from weather", &Settings::weatherHaze }.Help("Scales the aerosol density by one over the weather's visibility, the weather description's (its record's fog distance against the climate's clear sky's), so a clear day keeps the base haze in any game and foggier weathers add to it."),
			settings::Field{ "Ozone", "Ozone", &Settings::ozone, settings::Range{ 0.0f, 5.0f }, settings::Range{ 0.0f, 3.0f } }.Help("Ozone absorption scale; it keeps the twilight sky blue."),
			settings::Field{ "GroundAlbedo", "Ground albedo", &Settings::groundAlbedo, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("The ground's albedo, one for the whole model: in the sky's multiple scattering, between the ground and a cloud deck's base, and lighting the volumetric clouds' bases from below (the sunlit ground's reflection; weather framework W3.7 merged Cloud ground light into it)."),
			settings::Field{ "MultipleScattering", "Multiple scattering", &Settings::multipleScattering, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the higher scattering orders."),
			settings::Field{ "MoonBrightness", "Moon sky brightness", &Settings::moonBrightness, {}, settings::Range{ 0.0f, 10.0f } }.Help("Scale of the moonlit sky (the sky's moon: the climate's clear night as the full moon, times its phase; weather framework W3.5)."),
			settings::Field{ "MoonDiscBrightness", "Moon disc brightness", &Settings::moonDiscBrightness, settings::Range{ 0.0f, 10000.0f }, settings::Range{ 1.0f, 2000.0f } }.Help("The moon's mean luminance (its phase texture, without the glow the texture paints around it) over a white surface lit by the sky's moon (Fix: the sky draws the sun and moon). Physically about 1300 at the game's moon size, which would wash its texture out; under NAC's moonlight 30 matched the weather's moon and 50 sat a little brighter with the maria intact (measured before W3.5 took the moon from the clear night)."),
			settings::Field{ "NightAirglow", "Night airglow", &Settings::nightAirglow, {}, settings::Range{ 0.0f, 0.05f } }.Help("Faint spherical 90 km Van Rhijn sky radiance that keeps moonless nights from going black."),
			settings::Field{ "NightCloudSkyglow", "Night cloud-base skyglow", &Settings::nightCloudSkyglow, settings::Range{ 0.0f, 0.05f }, settings::Range{ 0.0f, 0.02f } }.Help("Upward nocturnal diffuse skyglow flux reflected back by overcast/rain cloud decks (Kyba et al. 2011; 0.0012 estimate)."),
			settings::Field{ "SunIlluminance", "Fallback sun illuminance", &Settings::sunIlluminance, {}, settings::Range{ 0.1f, 20.0f } }.Help("Sun illuminance used until the climate's sun has been read (the first frames after a load)."),
			settings::Field{ "Fog", "Physical fog", &Settings::fog }.Help("Replaces the stock distance fog with the atmosphere's haze and a height fog shaped by the weather and lit by the sun, moon and sky."),
			settings::Field{ "FogDensity", "Fog density", &Settings::fogDensity, settings::Range{ 0.0f, 20.0f }, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the weather's fog density: the haze near the ground, its near veil and the fog layer; the weathers that keep their authored sky (radiation storms, dust) scale the game's own fog by it too."),
			settings::Field{ "Volumetric", "Volumetric light", &Settings::volumetric }.Help("Fog near the camera as a froxel volume lit through the sun's cascades: light shafts through trees and buildings."),
			settings::Field{ "VolumetricRange", "Volumetric range", &Settings::volumetricRange, {}, settings::Range{ 50.0f, 800.0f } }.Help("Metres the froxel volume reaches; the analytic fog takes over beyond."),
			settings::Field{ "VolumetricQuality", "Volumetric quality", &Settings::volumetricQuality, {}, settings::Range{ 0u, 2u } }.Help("0 low (24-pixel tiles, 48 slices), 1 high (16, 64), 2 ultra (12, 96)."),
			settings::Field{ "VolumetricHistory", "Temporal accumulation", &Settings::volumetricHistory, {}, settings::Range{ 0.0f, 0.97f } }.Help("Share of the reprojected previous frame in each froxel; higher is smoother and slower to react."),
			settings::Field{ "VolumetricNoise", "Fog detail", &Settings::volumetricNoise, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Strength of the wind-driven noise that breaks the fog up."),
			settings::Field{ "VolumetricNoiseSize", "Fog detail size", &Settings::volumetricNoiseSize, {}, settings::Range{ 5.0f, 200.0f } }.Help("Metres per noise cell."),
			settings::Field{ "VolumetricCheckerboard", "Half-rate injection", &Settings::volumetricCheckerboard }.Help("Lights half the froxels each frame in a checkerboard and reprojects the rest: about half the injection cost."),
			settings::Field{ "VolumetricAdaptive", "Adaptive quality", &Settings::volumetricAdaptive }.Help("Coarsens the froxel tiles while the volume exceeds its budget and refines them when it has room."),
			settings::Field{ "VolumetricBudget", "Volumetric budget", &Settings::volumetricBudget, {}, settings::Range{ 0.25f, 4.0f } }.Help("GPU milliseconds the adaptive quality aims for."),
			settings::Field{ "NativeGodrays", "Native godrays", &Settings::nativeGodrays, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Scale of the game's NVIDIA godrays while the volumetric light runs (needs Sky Sync); 0 avoids doubled shafts. The weathers that keep their authored sky (radiation storms, dust) keep their authored godrays."),
			settings::Field{ "VolumetricLocalLights", "Local lights in fog", &Settings::volumetricLocalLights }.Help("Lamps, fires and spotlights scatter in the volumetric fog, shadowed by their local shadow maps (needs Light Limit Fix)."),
			settings::Field{ "LocalLightScattering", "Local light scattering", &Settings::localLightScattering, settings::Range{ 0.0f, 16.0f }, settings::Range{ 0.0f, 8.0f } }.Help("Scale of the local lights' scattering in the fog."),
			settings::Field{ "CloudShadows", "Volumetric cloud shadows", &Settings::cloudShadows }.Help("Volumetric clouds cast shadows onto the ground, water, volumetric fog, distant haze and sky (crepuscular rays via the light-space Beer Shadow Map and surface occlusion cube)."),
			settings::Field{ "CloudShadowStrength", "Cloud shadow strength", &Settings::cloudShadowStrength, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Strength of the volumetric cloud shadows across ground surfaces, water and air."),
			settings::Field{ "VolumetricInteriors", "Interior fog", &Settings::volumetricInteriors }.Help("Interiors get the volumetric fog from their lighting's fog, lit by local lights."),
			settings::Field{ "SyncExteriorWeatherIndoors", "Sync exterior weather indoors", &Settings::syncExteriorWeatherIndoors }.Help("Synchronizes daylight interior windows, beams, bounce lights, and skylight halls with real exterior weather, time of day, and thunderstorm lightning (zero effect on sealed underground interiors)."),
			settings::Field{ "InteriorVolumetricOverhaul", "Cinematic interior volumetrics", &Settings::interiorVolumetricOverhaul }.Help("Enables 50 m room-scale interior froxels with anti-wall-leak voxel/shadow occlusion, drifting room dust, DDGI indirect air glow, and synced skylight volumetric godrays."),
			settings::Field{ "InteriorVolumetricRange", "Interior volumetric range", &Settings::interiorVolumetricRange, {}, settings::Range{ 20.0f, 120.0f } }.Help("Metres the interior froxel volume reaches (default 50 m for crisp near-field light cones)."),
			settings::Field{ "InteriorDustNoise", "Interior dust detail", &Settings::interiorDustNoise, settings::Range{ 0.0f, 1.5f }, settings::Range{ 0.0f, 1.2f } }.Help("Strength of room-scale 3D drifting dust noise inside interior volumetric fog."),
			settings::Field{ "InteriorDustSize", "Interior dust cell size", &Settings::interiorDustSize, {}, settings::Range{ 2.0f, 20.0f } }.Help("Physical metres per 3D dust noise cell in interiors (5-8 m recommended)."),
			settings::Field{ "InteriorDustPhaseG", "Interior dust forward scatter", &Settings::interiorDustPhaseG, settings::Range{ 0.15f, 0.85f }, settings::Range{ 0.2f, 0.8f } }.Help("Henyey-Greenstein anisotropy g for suspended indoor dust (0.58-0.72 gives crisp shafts without bulb washout)."),
			settings::Field{ "InteriorFogVeilKeep", "Legacy interior fog veil", &Settings::interiorFogVeilKeep, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Share of flat vanilla XCLL fog veil retained alongside physical local-light, DDGI, and skylight scattering."),
			settings::Field{ "InteriorAirBounce", "Interior DDGI air scattering", &Settings::interiorAirBounce, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 1.5f } }.Help("Scale of colored low-frequency DDGI indirect bounce scattering inside indoor air."),
			settings::Field{ "InteriorFogDensity", "Interior fog density", &Settings::interiorFogDensity, {}, settings::Range{ 0.0f, 8.0f } }.Help("Scale of the interior fog's density."),
			settings::Field{ "VolumetricClouds", "Volumetric clouds", &Settings::volumetricClouds }.Help("Ray-marched 3D volumetric low clouds beneath photographic middle and high cloud sheets, their coverage, height and wind following the weather description; radiation storms, dust and other tinted skies keep their 2D clouds."),
			settings::Field{ "CloudCoverage", "Cloud coverage", &Settings::cloudCoverage, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the weather's cloud coverage."),
			settings::Field{ "CloudSteps", "Cloud ray-march steps", &Settings::cloudSteps, {}, settings::Range{ 16u, 256u } }.Help("Controls perspective step growth through the volumetric cloud layer."),
			settings::Field{ "CloudAmbient", "Cloud sky light", &Settings::cloudAmbient, settings::Range{ 0.0f, 8.0f }, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the upper-hemisphere sky light on the clouds."),
			settings::Field{ "CloudMultipleScattering", "Cloud multiple scattering (art)", &Settings::cloudMultipleScattering, settings::Range{ 0.0f, 4.0f }, settings::Range{ 0.0f, 2.0f } }.Help("Art scale of the light scattered many times inside the clouds (1: the physical 4-octave model): brighter, softer clouds above 1. A weather variable, so a weather or template can set its own."),
			settings::Field{ "CloudNoiseBlur", "Cloud noise blur", &Settings::cloudNoiseBlur, {}, settings::Range{ 0.25f, 16.0f } }.Help("Width the cloud volumes are filtered over, in pixels: higher is softer and steadier, lower is sharper and noisier."),
			settings::Field{ "CloudDistance", "Cloud distance", &Settings::cloudDistance, {}, settings::Range{ 10.0f, 200.0f } }.Help("Kilometres to the farthest traced cloud; they fade out before it."),
			settings::Field{ "CloudErosion", "Cloud 3D erosion", &Settings::cloudErosion, settings::Range{ 0.05f, 3.0f }, settings::Range{ 0.1f, 2.0f } }.Help("Strength of the 3DCells_128 billow erosion (UDS 3D Erosion Intensity, default 1.2): lower keeps denser, smoother stratiform sheets; higher carves broken, billowing cumulus."),
			settings::Field{ "CloudWisps", "Cloud fine wisps", &Settings::cloudWisps, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 0.6f } }.Help("Strength of the distance-adaptive 3D_Cells_32 high-frequency wisps (UDS High Frequency Noise Amount, default 0.24): lower for smooth overcast/stratus, higher for fluffy convective edges."),
			settings::Field{ "CloudFloorVariation", "Cloud base unevenness", &Settings::cloudFloorVariation, settings::Range{ 0.0f, 4.0f }, settings::Range{ 0.0f, 2.5f } }.Help("Multiplier on UDS Floor Variation (default 1.0): 0 gives flat condensation bases, higher creates uneven, hanging storm/scud cloud bases."),
			settings::Field{ "CloudMacroVariation", "Cloud macro variation", &Settings::cloudMacroVariation, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 0.5f } }.Help("Large-scale coverage wave amplitude (UDS Macro Variation, default 0.16): higher creates alternating thick cloud banks and clearer sky breaks."),
			settings::Field{ "CloudEvolution", "Cloud 3D evolution speed", &Settings::cloudEvolution, settings::Range{ 0.0f, 10.0f }, settings::Range{ 0.0f, 3.0f } }.Help("Multiplier on UDS 3D shape evolution (FormationVolume Z-drift) and vertical billow convection roll (default 1.0): lower for calm clear skies, higher for churning storms."),
			settings::Field{ "CloudMidTexture", "Altocumulus photograph", &Settings::cloudMidTexture, settings::Range{ 0u, 3u }, settings::Range{ 0u, 3u } }.Help("Which photograph the altocumulus layer takes: 0 Andes, 1 soft rows, 2 sheet, 3 thin."),
			settings::Field{ "CloudHighShading", "High cloud photo shading", &Settings::cloudHighShading, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("How much of the photographs' own light and shade the high layers keep over the game's lighting."),
			settings::Field{ "CloudAltostratusTexture", "Altostratus texture", &Settings::cloudAltostratusTexture, settings::Range{ 0u, 1u }, settings::Range{ 0u, 1u } }.Help("0 a smooth grey sheet with faint waves, 1 a thinner sheet striated along the wind, blue where it is thinnest."),
			settings::Field{ "CloudCirrusTexture", "Cirrus texture", &Settings::cloudCirrusTexture, settings::Range{ 0u, 1u }, settings::Range{ 0u, 1u } }.Help("0 fibratus strands, 1 hooked strands (uncinus)."),
			settings::Field{ "CloudCirrostratusTexture", "Cirrostratus texture", &Settings::cloudCirrostratusTexture, settings::Range{ 0u, 1u }, settings::Range{ 0u, 1u } }.Help("0 an even veil (nebulosus), 1 a fibrous veil (fibratus)."),
			settings::Field{ "CloudCirrocumulusTexture", "Cirrocumulus texture", &Settings::cloudCirrocumulusTexture, settings::Range{ 0u, 1u }, settings::Range{ 0u, 1u } }.Help("0 even small grains, 1 grains in rows (undulatus)."),
			settings::Field{ "CloudAccumulation", "Cloud temporal accumulation", &Settings::cloudAccumulation, {}, settings::Range{ 0.0f, 0.95f } }.Help("How much of the previous frames each traced texel keeps: higher averages away more of the march's noise (grain), too high smears moving clouds."),
			settings::Field{ "CloudLightErosion", "Cloud light sample erosion", &Settings::cloudLightErosion, {}, settings::Range{ 0.0f, 1.0f } }.Help("When above 0, near shadow samples within a billow's scale sample the 3D cell erosion so lobes shade one another while distant samples use mean erosion; 0 uses mean erosion past the first sample."),
			settings::Field{ "CloudLightSamples", "Cloud light samples", &Settings::cloudLightSamples, {}, settings::Range{ 3u, 12u } }.Help("Density samples toward the light at each step, at geometric distances across the shadow reach."),
			settings::Field{ "CloudLightStep", "Cloud light first step", &Settings::cloudLightStep, {}, settings::Range{ 0.01f, 0.2f } }.Help("Kilometres to the first density sample toward the light; subsequent steps grow geometrically out to 3.2 km."),
			settings::Field{ "CloudSkyDirection", "Cloud sky light direction", &Settings::cloudSkyDirection, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much the sky light follows the part of the sky a cloud's visible face looks at (it faces back toward you on average): clouds toward a low sun take the bluer sky behind you in their shadows, clouds with the sun behind you the bright sky around it; 0 takes the upper hemisphere's mean."),
			settings::Field{ "CloudDeepTint", "Cloud deep light colour", &Settings::cloudDeepTint, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("How far the light diffused deep inside a cloud takes the colour of the sky light around it instead of the sun's: thick decks and the bases of large clouds go the grey of an overcast instead of the sun's warmth. 0 keeps the sun's colour throughout. An art parameter, not physics (weather framework W3.3 step 6): light scattered many times keeps the colour of the light that went in, the sun's and the sky's by their strength (the sky's comes in apart, as the clouds' sky light, and at noon the sun's diffused light outshines it tenfold), so physically this is 0 (the default since W3's switch-over; 0.5 had been set to make decks as grey as NAC's). A weather variable, so a weather or template can set its own."),
			settings::Field{ "CloudDebugView", "Cloud debug view", &Settings::cloudDebugView, {}, settings::Range{ 0u, 6u } }.Help("Development aid: 1 the optical depth toward the light (red within 2, green within 10, blue within 50), 2 the light alone (direct: single plus multiple scattering), 3 the sky light alone (indirect), 4 the opacity alone (an even grey cloud: the outline's sharpness), 5 the single scattering alone, 6 the multiple scattering alone; 0 off."),
			settings::Field{ "CloudAmbientAO", "Cloud sky light occlusion", &Settings::cloudAmbientAO, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("How much 3D-eroded cloud solidity dims the sky light inside a cloud (1: sqrt(1 - solidity), Nubis 2022): darker cores and underside crevices; 0 dims it by height only."),
			settings::Field{ "CloudResolution", "Cloud resolution", &Settings::cloudResolution, {}, settings::Range{ 0u, 1u } }.Help("0: the clouds accumulate at half the screen's resolution (traced at a quarter); 1: at the full resolution (traced at half), sharper and about four times the trace's cost."),
			settings::Field{ "CloudFreeze", "Freeze the clouds", &Settings::cloudFreeze }.Help("Development aid: the clouds stop drifting with the wind and stay the same between captures."),
			settings::Field{ "CloudCapture", "Capture cloud frames", &Settings::cloudCapture, {}, settings::Range{ 0u, 999999u } }.Help("Development aid: each new value copies the next 16 consecutive frames of the clouds' history, its opacity and the trace to Documents/My Games/Fallout4/F4SE/FO4CommunityShaders/captures/clouds/<value> as raw half floats, with a manifest (the motion tests read them); 0 off."),
			settings::Field{ "CloudReplaceLayers", "Replace the 2D clouds", &Settings::cloudReplaceLayers }.Help("Where the volumetric clouds draw, the weather's 2D cloud layers fade out and surfaces take the volumetric clouds' shadows."),
			settings::Field{ "CloudLightning", "Thunderstorm cloud lightning", &Settings::cloudLightning }.Help("Synced 1:1 with the game's lightning strikes: optically broadened multi-stroke ~25,000 K plasma discharges inside the thunderclouds illuminate the volumetric clouds (zero-lag separate glow channel), cloud cube / water reflections and near-field froxels."),
			settings::Field{ "CloudLightningBolts", "Procedural 3D lightning bolts", &Settings::cloudLightningBolts }.Help("Draws 3D fractal branching cloud-to-ground (CG) and horizontal cloud-underside (IC) lightning channels anchored to the same strike state, with terrain/cloud depth occlusion, stepped-leader onset, fast-cooling branches and atmospheric APSF halo (needs Thunderstorm cloud lightning)."),
			settings::Field{ "LightningIntensity", "Lightning intensity", &Settings::lightningIntensity, settings::Range{ 0.0f, 4.0f }, settings::Range{ 0.0f, 4.0f } }.Help("Art multiplier on the lightning plasma luminous intensity across volumetric clouds and near-field fog (default 1.0; base 0.24 E_sun km^2 is an estimate within Turman 1978 / Guo & Krider 1982 strong-stroke measurements). A weather variable."),
			settings::Field{ "WindGusts", "Wind gusts", &Settings::windGusts }.Help("Mean-preserving atmospheric boundary-layer gusts (Wieringa 1973 / WMO open-terrain turbulence) modulating volumetric cloud advection, storm convection roll and near-field fog drift."),
			settings::Field{ "WindGustStrength", "Wind gust strength", &Settings::windGustStrength, settings::Range{ 0.0f, 3.0f }, settings::Range{ 0.0f, 3.0f } }.Help("Art multiplier on boundary-layer wind gust amplitude and convective cloud roll surge (default 1.0). A weather variable."),
			settings::Field{ "SkyViewSteps", "Sky-view steps", &Settings::skyViewSteps, {}, settings::Range{ 8u, 64u } }.Help("Ray-march steps of the per-frame sky-view LUT.") }
	};

	// The settings a weather (or "@template") may override, the "atmosphere" block (the Weather page, step 3; the list the
	// user reviewed on 2026-12-03 in SkinTests/refs/weather_overrides_list.md): looks that change with the weather and
	// blend smoothly through a transition. Not quality or cost, development, interiors, calibration, what would move the sun
	// or rescale the noise in a transition, nor what the clouds block already sets per weather.
	inline constexpr std::array<std::string_view, 25> kWeatherVariables{
		// Sky, sun and atmosphere.
		"SkyBrightness", "Haze", "GroundAlbedo",
		// Fog and volumetric light.
		"FogDensity",
		"VolumetricNoise", "NativeGodrays", "LocalLightScattering", "CloudShadowStrength",
		// UDS low-cloud 3D morphology and dynamics (linearly blendable across transitions, zero UV zoom).
		"CloudErosion", "CloudWisps", "CloudFloorVariation", "CloudMacroVariation", "CloudEvolution",
		// Middle and high cloud genus texture choices.
		"CloudMidTexture", "CloudAltostratusTexture", "CloudCirrusTexture", "CloudCirrostratusTexture", "CloudCirrocumulusTexture",
		// Cloud brightness, occlusion and colour.
		"CloudAmbient", "CloudAmbientAO", "CloudMultipleScattering", "CloudDeepTint", "CloudHighShading",
		// Storm and wind dynamics (W6.1).
		"LightningIntensity", "WindGustStrength"
	};

	// The weather variables' kinds (weather framework W3.7, weather::VariableKind; SkinTests/refs/w3_design.md section 十三).
	// Art: named scales and looks, each acting in one place (UE's SkyAtmosphere Art Direction): the sky's radiance (its
	// SkyLuminanceFactor), the haze and fog amounts over the description's visibility (its
	// AerialPespectiveViewDistanceScale), the sky's light on the clouds and their multiple scattering, their deep light's
	// colour, the high cloud photos' own shading, the clouds' shadows in the air, the game's godrays, the fog's noise and
	// the lamps' scattering in it (a light's VolumetricScatteringIntensity). The rest are the physical model's own
	// parameters: ground albedo, UDS 3D cloud morphology/dynamics, cloud interior AO, and the upper cloud textures.
	inline constexpr std::array<std::string_view, 13> kWeatherArtVariables{
		"SkyBrightness", "Haze", "FogDensity", "CloudAmbient", "CloudMultipleScattering", "CloudDeepTint", "CloudHighShading", "CloudShadowStrength",
		"NativeGodrays", "VolumetricNoise", "LocalLightScattering", "LightningIntensity", "WindGustStrength"
	};

	// Composes the user's global Atmosphere sliders on top of per-weather overrides evaluated against neutral defaults.
	// Strictly bit-for-bit identical when a_user matches defaults, while guaranteeing FogDensity, Haze, CloudAmbient,
	// CloudErosion, VolumetricNoise, etc. remain 100% live-adjustable outdoors across every weather pack.
	inline Settings ComposeWeatherAndUserSettings(const Settings& a_user, const Settings& a_weatherOnly)
	{
		constexpr Settings kNeutral{};
		Settings out = a_user;
		auto scale = [](float a_weather, float a_userVal, float a_neutral, float a_lo, float a_hi) {
			return std::clamp(a_weather * (a_userVal / a_neutral), a_lo, a_hi);
		};
		auto add = [](float a_weather, float a_userVal, float a_neutral, float a_lo, float a_hi) {
			return std::clamp(a_weather + (a_userVal - a_neutral), a_lo, a_hi);
		};
		auto pick = [](std::uint32_t a_weather, std::uint32_t a_userVal, std::uint32_t a_neutral) {
			return (a_userVal != a_neutral) ? a_userVal : a_weather;
		};

		out.skyBrightness = scale(a_weatherOnly.skyBrightness, a_user.skyBrightness, kNeutral.skyBrightness, 0.05f, 8.0f);
		out.haze = scale(a_weatherOnly.haze, a_user.haze, kNeutral.haze, 0.0f, 20.0f);
		out.groundAlbedo = scale(a_weatherOnly.groundAlbedo, a_user.groundAlbedo, kNeutral.groundAlbedo, 0.0f, 1.0f);
		out.fogDensity = scale(a_weatherOnly.fogDensity, a_user.fogDensity, kNeutral.fogDensity, 0.0f, 20.0f);
		out.volumetricNoise = scale(a_weatherOnly.volumetricNoise, a_user.volumetricNoise, kNeutral.volumetricNoise, 0.0f, 2.0f);
		out.nativeGodrays = add(a_weatherOnly.nativeGodrays, a_user.nativeGodrays, kNeutral.nativeGodrays, 0.0f, 1.0f);
		out.localLightScattering = scale(a_weatherOnly.localLightScattering, a_user.localLightScattering, kNeutral.localLightScattering, 0.0f, 16.0f);
		out.cloudShadowStrength = scale(a_weatherOnly.cloudShadowStrength, a_user.cloudShadowStrength, kNeutral.cloudShadowStrength, 0.0f, 1.0f);
		out.cloudErosion = scale(a_weatherOnly.cloudErosion, a_user.cloudErosion, kNeutral.cloudErosion, 0.05f, 3.0f);
		out.cloudWisps = scale(a_weatherOnly.cloudWisps, a_user.cloudWisps, kNeutral.cloudWisps, 0.0f, 1.0f);
		out.cloudFloorVariation = scale(a_weatherOnly.cloudFloorVariation, a_user.cloudFloorVariation, kNeutral.cloudFloorVariation, 0.0f, 4.0f);
		out.cloudMacroVariation = scale(a_weatherOnly.cloudMacroVariation, a_user.cloudMacroVariation, kNeutral.cloudMacroVariation, 0.0f, 1.0f);
		out.cloudEvolution = scale(a_weatherOnly.cloudEvolution, a_user.cloudEvolution, kNeutral.cloudEvolution, 0.0f, 10.0f);
		out.cloudMidTexture = pick(a_weatherOnly.cloudMidTexture, a_user.cloudMidTexture, kNeutral.cloudMidTexture);
		out.cloudAltostratusTexture = pick(a_weatherOnly.cloudAltostratusTexture, a_user.cloudAltostratusTexture, kNeutral.cloudAltostratusTexture);
		out.cloudCirrusTexture = pick(a_weatherOnly.cloudCirrusTexture, a_user.cloudCirrusTexture, kNeutral.cloudCirrusTexture);
		out.cloudCirrostratusTexture = pick(a_weatherOnly.cloudCirrostratusTexture, a_user.cloudCirrostratusTexture, kNeutral.cloudCirrostratusTexture);
		out.cloudCirrocumulusTexture = pick(a_weatherOnly.cloudCirrocumulusTexture, a_user.cloudCirrocumulusTexture, kNeutral.cloudCirrocumulusTexture);
		out.cloudAmbient = scale(a_weatherOnly.cloudAmbient, a_user.cloudAmbient, kNeutral.cloudAmbient, 0.0f, 8.0f);
		out.cloudAmbientAO = scale(a_weatherOnly.cloudAmbientAO, a_user.cloudAmbientAO, kNeutral.cloudAmbientAO, 0.0f, 1.0f);
		out.cloudMultipleScattering = scale(a_weatherOnly.cloudMultipleScattering, a_user.cloudMultipleScattering, kNeutral.cloudMultipleScattering, 0.0f, 4.0f);
		out.cloudDeepTint = add(a_weatherOnly.cloudDeepTint, a_user.cloudDeepTint, kNeutral.cloudDeepTint, 0.0f, 1.0f);
		out.cloudHighShading = scale(a_weatherOnly.cloudHighShading, a_user.cloudHighShading, kNeutral.cloudHighShading, 0.0f, 1.0f);
		out.lightningIntensity = scale(a_weatherOnly.lightningIntensity, a_user.lightningIntensity, kNeutral.lightningIntensity, 0.0f, 4.0f);
		out.windGustStrength = scale(a_weatherOnly.windGustStrength, a_user.windGustStrength, kNeutral.windGustStrength, 0.0f, 3.0f);
		return out;
	}
}
