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
		float sunGlare = 1.0f;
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
		// Cloud shadows in the fog and the aerial perspective (crepuscular rays), from the active cloud provider.
		bool cloudShadows = true;
		float cloudShadowStrength = 1.0f;
		float interiorFogDensity = 1.0f;
		// Volumetric clouds (P6): a 2.5D layer whose coverage and type follow the weather.
		bool volumetricClouds = true;
		float cloudCoverage = 1.0f;   // scale of the weather's coverage
		float cloudShapeSize = 9.0f;  // km per shape noise tile
		// The edge noise: a 0.85 km tile eroding 0.55 (2026-12-01, from 0.7 and 0.4): smaller lobes, closer to the 4K
		// references, and fewer, more broken clouds on fair days, which the user had found too cloudy.
		float cloudDetailSize = 0.85f;  // km per detail noise tile
		float cloudDetail = 0.55f;      // edge erosion
		// Primary ray-march steps: 48 (2026-12-01, from 64), about 0.3 ms less at 4K with no visible change at 1:1.
		std::uint32_t cloudSteps = 48;
		// Scale of the sky light on the clouds: 0.8 (2026-12-01, from 1) with the sky occlusion and the ground light.
		float cloudAmbient = 0.8f;
		// Art scale of the light scattered many times inside the clouds over diffusion theory's (1; weather framework W3's
		// switch-over: the theory replaced the old lit-face fluence of 3.8 applied everywhere).
		float cloudMultipleScattering = 1.0f;
		float cloudNoiseBlur = 1.0f;     // scale of the noise filter's footprint (1: one pixel)
		float cloudLayerPull = 0.25f;    // pull of the game's 2D layer coverage
		float cloudDistance = 60.0f;     // km
		bool cloudReplaceLayers = true;  // the volumetric clouds replace the weather's 2D layers and their shadows
		bool cloudFreeze = false;        // development: the clouds hold still (the same clouds in every capture)
		std::uint32_t cloudCapture = 0;  // development: each new value writes the next 16 frames of the clouds' history to disk
		// Cloud bodies (C1-C2b, T1): distinct clouds from a cell map with clear sky between, flat bases and domed tops,
		// against the smooth coverage field whose noise peaks scatter crumbs over the whole sky. On by default since
		// 2026-12-01 (the user's pick of the second lighting review, which was shot with them).
		float cloudBodies = 1.0f;
		float cloudBodyFill = 0.6f;          // the coverage inside a body (fair weather; cloudier skies fill more)
		bool cloudShapeNoise = false;        // W4.A1: the cumulus cut from HDRP's Perlin-Worley noise (false: HZD's construction)
		bool cloudCoverageFraction = false;  // W4.A2: the low coverage is the cloud fraction from above; density at full
		bool cloudEdgeErosion = false;       // W4.A4: erosion subtracted in the noise's units, density pow 0.27 (Nubis 2022)
		bool cloudNoiseOutline = false;      // W4 restart R2: the outline from the 3D noise alone, the coverage constant (HDRP)
		bool cloudDensityCurve = false;      // W4 restart R3: HDRP Cloudy's density curve as the cumulus profile, scaling the coverage
		bool cloudHdrpReplica = false;       // W4 restart R1: Unity HDRP's cloud density as it ships (Cloudy preset)
		float cloudBodyTop = 1.0f;           // scale of the cloud tops
		float cloudFragments = 1.0f;         // the fragments between the bodies (1: the fair-weather smooth field)
		float cloudTypeProfiles = 1.0f;      // the cloud types' own profiles and shaping (0: the cumulus and stratocumulus ones alone)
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
		float cloudCurl = 0.0f;                      // km the detail noise's samples are swirled by (HZD's curl distortion)
		float cloudPenetration = 0.0f;               // light carried deep into the clouds (Nubis 2017's attenuation clamp; 0.7 there)
		// The second lighting review's defaults (2026-12-01, the user's pick): the sky light follows the cloud above and the
		// face toward the eye, the ground lights the bases.
		float cloudSkyOcclusion = 1.0f;       // the sky light dimmed by the cloud above a point (Nubis Cubed, HDRP); 0: by height only
		float cloudPowder = 0.0f;             // the diffused light building up below a lit surface (HZD's powder effect)
		float cloudDetailFine = 0.35f;        // a finer octave of the edge noise (a third of its tile) mixed in
		float cloudLightErosion = 1.0f;       // the light sees the drawn cloud: mean erosion on its cheap samples, the edge noise on its near ones
		std::uint32_t cloudLightSamples = 6;  // samples toward the light per step, at doubling distances
		float cloudLightStep = 0.05f;         // km to the first of them
		float cloudSkyDirection = 1.0f;       // the sky light on a surface facing back along the view (L1 harmonics) over the sphere's mean
		float cloudEdgeSharpness = 1.0f;      // how much narrower the edge's ramp is inside the solid bodies (1: the user's pick, 2026-12-01)
		// How far the diffused light deep in a cloud turns to the sky light's colour: an art parameter (physically 0; W3.3 step 6).
		// 0 since W3's switch-over (review item 9, 2026-12-06): the cloud deck's own light makes decks grey; 0.5 had been set
		// to make them as grey as NAC's (2026-12-01).
		float cloudDeepTint = 0.0f;
		std::uint32_t cloudDebugView = 0;  // development views: 1 the optical depth toward the light, 2 the light alone, 3 the sky light alone, 4 the opacity
		// The W0 review's cloud shape kept for later (2026-12-02): from the parked WIP (1981995c), decided with the weather
		// profiles' largest cloud sizes (W5). The other W0 fixes are part of the model.
		bool fixCloudCellSize = false;  // a cloud's size averaged over the weather map's cells, not the strongest cell's
		// Weather framework W4's review switches (SkinTests/refs/w4_design.md), off until the user signs them off.
		bool convectionFromSun = false;    // W4.2: the cumulus' growth over the day follows the climate's sun
		bool stratocumulusCells = false;   // W4.3: a deck is made of stratocumulus elements
		bool precipitationClouds = false;  // W4.4: precipitation blurs a deck's base and hangs ragged fragments under it
		// Quality.
		std::uint32_t skyViewSteps = 48;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "SkyBrightness", "Sky brightness", &Settings::skyBrightness, {}, settings::Range{ 0.1f, 4.0f } }.Help("Scale of the physical sky's radiance."),
			settings::Field{ "SunGlare", "Sun glare", &Settings::sunGlare, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the weather's sun glare billboard; the physical sky already holds the aureole."),
			settings::Field{ "StarBrightness", "Star brightness", &Settings::starBrightness, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the stars after atmospheric extinction."),
			settings::Field{ "SunDiameter", "Sun diameter", &Settings::sunDiameter, settings::Range{ 0.1f, 5.0f }, settings::Range{ 0.2f, 3.0f } }.Help("Angular diameter of the sun's disc the sky draws (Fix: the sky draws the sun and moon); the real sun is 0.53 degrees."),
			settings::Field{ "SunDiscBrightness", "Sun disc brightness", &Settings::sunDiscBrightness, settings::Range{ 1.0f, 100000.0f }, settings::Range{ 10.0f, 50000.0f } }.Help("The drawn disc's mean luminance over a white surface lit by the same sunlight, before the atmosphere dims and reddens it along the view. Physically it is pi over the disc's solid angle (about 46,000 at 0.53 degrees); lower keeps bloom and local exposure in range."),
			settings::Field{ "Haze", "Haze", &Settings::haze, {}, settings::Range{ 0.1f, 10.0f } }.Help("Aerosol density multiplier: whiter, brighter skies and redder sunsets."),
			settings::Field{ "WeatherHaze", "Haze from weather", &Settings::weatherHaze }.Help("Scales the aerosol density by one over the weather's visibility, the weather description's (its record's fog distance against the climate's clear sky's), so a clear day keeps the base haze in any game and foggier weathers add to it."),
			settings::Field{ "Ozone", "Ozone", &Settings::ozone, {}, settings::Range{ 0.0f, 3.0f } }.Help("Ozone absorption scale; it keeps the twilight sky blue."),
			settings::Field{ "GroundAlbedo", "Ground albedo", &Settings::groundAlbedo, {}, settings::Range{ 0.0f, 1.0f } }.Help("The ground's albedo, one for the whole model: in the sky's multiple scattering, between the ground and a cloud deck's base, and lighting the volumetric clouds' bases from below (the sunlit ground's reflection; weather framework W3.7 merged Cloud ground light into it)."),
			settings::Field{ "MultipleScattering", "Multiple scattering", &Settings::multipleScattering, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the higher scattering orders."),
			settings::Field{ "MoonBrightness", "Moon sky brightness", &Settings::moonBrightness, {}, settings::Range{ 0.0f, 10.0f } }.Help("Scale of the moonlit sky (the sky's moon: the climate's clear night as the full moon, times its phase; weather framework W3.5)."),
			settings::Field{ "MoonDiscBrightness", "Moon disc brightness", &Settings::moonDiscBrightness, settings::Range{ 0.0f, 10000.0f }, settings::Range{ 1.0f, 2000.0f } }.Help("The moon's mean luminance (its phase texture, without the glow the texture paints around it) over a white surface lit by the sky's moon (Fix: the sky draws the sun and moon). Physically about 1300 at the game's moon size, which would wash its texture out; under NAC's moonlight 30 matched the weather's moon and 50 sat a little brighter with the maria intact (measured before W3.5 took the moon from the clear night)."),
			settings::Field{ "NightAirglow", "Night airglow", &Settings::nightAirglow, {}, settings::Range{ 0.0f, 0.05f } }.Help("Faint sky radiance that keeps moonless nights from going black."),
			settings::Field{ "SunIlluminance", "Fallback sun illuminance", &Settings::sunIlluminance, {}, settings::Range{ 0.1f, 20.0f } }.Help("Sun illuminance used until the climate's sun has been read (the first frames after a load)."),
			settings::Field{ "Fog", "Physical fog", &Settings::fog }.Help("Replaces the stock distance fog with the atmosphere's haze and a height fog shaped by the weather and lit by the sun, moon and sky."),
			settings::Field{ "FogDensity", "Fog density", &Settings::fogDensity, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the weather's fog density: the haze near the ground, its near veil and the fog layer; the weathers that keep their authored sky (radiation storms, dust) scale the game's own fog by it too."),
			settings::Field{ "Volumetric", "Volumetric light", &Settings::volumetric }.Help("Fog near the camera as a froxel volume lit through the sun's cascades: light shafts through trees and buildings."),
			settings::Field{ "VolumetricRange", "Volumetric range", &Settings::volumetricRange, {}, settings::Range{ 50.0f, 800.0f } }.Help("Metres the froxel volume reaches; the analytic fog takes over beyond."),
			settings::Field{ "VolumetricQuality", "Volumetric quality", &Settings::volumetricQuality, {}, settings::Range{ 0u, 2u } }.Help("0 low (24-pixel tiles, 48 slices), 1 high (16, 64), 2 ultra (12, 96)."),
			settings::Field{ "VolumetricHistory", "Temporal accumulation", &Settings::volumetricHistory, {}, settings::Range{ 0.0f, 0.97f } }.Help("Share of the reprojected previous frame in each froxel; higher is smoother and slower to react."),
			settings::Field{ "VolumetricNoise", "Fog detail", &Settings::volumetricNoise, {}, settings::Range{ 0.0f, 1.0f } }.Help("Strength of the wind-driven noise that breaks the fog up."),
			settings::Field{ "VolumetricNoiseSize", "Fog detail size", &Settings::volumetricNoiseSize, {}, settings::Range{ 5.0f, 200.0f } }.Help("Metres per noise cell."),
			settings::Field{ "VolumetricCheckerboard", "Half-rate injection", &Settings::volumetricCheckerboard }.Help("Lights half the froxels each frame in a checkerboard and reprojects the rest: about half the injection cost."),
			settings::Field{ "VolumetricAdaptive", "Adaptive quality", &Settings::volumetricAdaptive }.Help("Coarsens the froxel tiles while the volume exceeds its budget and refines them when it has room."),
			settings::Field{ "VolumetricBudget", "Volumetric budget", &Settings::volumetricBudget, {}, settings::Range{ 0.25f, 4.0f } }.Help("GPU milliseconds the adaptive quality aims for."),
			settings::Field{ "NativeGodrays", "Native godrays", &Settings::nativeGodrays, {}, settings::Range{ 0.0f, 1.0f } }.Help("Scale of the game's NVIDIA godrays while the volumetric light runs (needs Sky Sync); 0 avoids doubled shafts. The weathers that keep their authored sky (radiation storms, dust) keep their authored godrays."),
			settings::Field{ "VolumetricLocalLights", "Local lights in fog", &Settings::volumetricLocalLights }.Help("Lamps, fires and spotlights scatter in the volumetric fog, shadowed by their local shadow maps (needs Light Limit Fix)."),
			settings::Field{ "LocalLightScattering", "Local light scattering", &Settings::localLightScattering, {}, settings::Range{ 0.0f, 8.0f } }.Help("Scale of the local lights' scattering in the fog."),
			settings::Field{ "CloudShadows", "Cloud shadows in the air", &Settings::cloudShadows }.Help("The clouds shadow the volumetric fog and the distant haze: crepuscular rays through cloud gaps (the volumetric clouds' own shadows; the 2D layers' need Cloud Shadows)."),
			settings::Field{ "CloudShadowStrength", "Cloud shadow strength", &Settings::cloudShadowStrength, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much of the clouds' opacity shadows the air."),
			settings::Field{ "VolumetricInteriors", "Interior fog", &Settings::volumetricInteriors }.Help("Interiors get the volumetric fog from their lighting's fog, lit by local lights."),
			settings::Field{ "InteriorFogDensity", "Interior fog density", &Settings::interiorFogDensity, {}, settings::Range{ 0.0f, 8.0f } }.Help("Scale of the interior fog's density."),
			settings::Field{ "VolumetricClouds", "Volumetric clouds", &Settings::volumetricClouds }.Help("Ray-marched 3D clouds over the sky, their coverage, type and height following the weather's class (rain and snow too); radiation storms, dust and other tinted skies keep their 2D clouds."),
			settings::Field{ "CloudCoverage", "Cloud coverage", &Settings::cloudCoverage, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the weather's cloud coverage."),
			settings::Field{ "CloudShapeSize", "Cloud shape size", &Settings::cloudShapeSize, {}, settings::Range{ 1.0f, 40.0f } }.Help("Kilometres per tile of the shape noise."),
			settings::Field{ "CloudDetailSize", "Cloud detail size", &Settings::cloudDetailSize, {}, settings::Range{ 0.1f, 4.0f } }.Help("Kilometres per tile of the edge noise."),
			settings::Field{ "CloudDetail", "Cloud edge erosion", &Settings::cloudDetail, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much the edge noise eats into the clouds."),
			settings::Field{ "CloudSteps", "Cloud ray-march steps", &Settings::cloudSteps, {}, settings::Range{ 16u, 256u } }.Help("Primary steps through the cloud layer along the horizon; steep rays, which cross it in a few kilometres, take down to half."),
			settings::Field{ "CloudAmbient", "Cloud sky light", &Settings::cloudAmbient, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the sky's light on the clouds."),
			settings::Field{ "CloudMultipleScattering", "Cloud multiple scattering", &Settings::cloudMultipleScattering, {}, settings::Range{ 0.0f, 2.0f } }.Help("Art scale of the light scattered many times inside the clouds, over diffusion theory's (1): brighter, softer cloud bodies above 1. The theory is the cloud deck's two-stream solution taken along the light through each point: brightest where much cloud lies beyond a point to send the light back (4 times the sunlight just under a thick cloud's lit face), twice the light the cloud passes at its base, flowing on along the light, so a base seen from below shines as a deck's does (the CIE overcast zenith) and a thin wisp stays dim; the middle and high sheets take it as slabs seen at their middle (weather framework W3.3 and W3.6)."),
			settings::Field{ "CloudNoiseBlur", "Cloud noise blur", &Settings::cloudNoiseBlur, {}, settings::Range{ 0.25f, 16.0f } }.Help("Width the cloud noise is filtered over, in pixels: higher is softer and steadier, lower is sharper and noisier."),
			settings::Field{ "CloudLayerPull", "Follow the game's clouds", &Settings::cloudLayerPull, {}, settings::Range{ 0.0f, 1.0f } }.Help("How far the coverage follows the share of sky the weather's own 2D cloud layers cover (needs Cloud Shadows; only while the 2D layers stay)."),
			settings::Field{ "CloudDistance", "Cloud distance", &Settings::cloudDistance, {}, settings::Range{ 10.0f, 200.0f } }.Help("Kilometres to the farthest traced cloud; they fade out before it."),
			settings::Field{ "CloudBodies", "Cloud bodies", &Settings::cloudBodies, {}, settings::Range{ 0.0f, 1.0f } }.Help("Distinct clouds of varied size in groups, with clear sky between, flat bases and domed tops (1); 0 keeps the smooth coverage field."),
			settings::Field{ "CloudBodyFill", "Cloud body fill", &Settings::cloudBodyFill, {}, settings::Range{ 0.2f, 0.8f } }.Help("How solid the clouds are inside: lower leaves more of the shape noise's billows and gaps, higher rounder, smoother clouds."),
			settings::Field{ "CloudShapeNoise", "Cloud shape noise (HDRP)", &Settings::cloudShapeNoise }.Help("Weather framework W4.A1 (review): the cumulus are cut from HDRP's Perlin-Worley noise (Unity HDRP WorleyEvaluator.compute: the absolute value of an unnormalised Perlin fBm with a gain of 2^-0.85, a squared-distance Worley fBm, no second remap) instead of HZD's construction. Its values spread from about 0.54 to 0.91 (5th to 95th percentile) against 0.77 to 0.89, so the coverage's threshold falls inside the noise and the clouds take its rounded billows; inside today's narrow noise a threshold filled the cloud whole and the clouds took the cells' or the field's outline. The fragments and the deck keep today's noise. Off changes nothing."),
			settings::Field{ "CloudCoverageFraction", "Cloud coverage as cloud fraction", &Settings::cloudCoverageFraction }.Help("Weather framework W4.A2 (review), with Cloud shape noise (HDRP) on the smooth field (Cloud bodies 0): the low clouds' coverage becomes the cloud fraction seen from straight above, through a table measured offline on a replica of the trace (SkinTests/coverage_calib_a2.py, at the cloudy template's 2.6 km layer), and the density no longer drops with the coverage, so the low clouds' density is the extinction at full density, as the description defines it. Before, the coverage set the threshold and also scaled the density (HZD's), so the erosion ate most of a thin field and a third of the clouds were faint veils; HDRP's presets set the sky's coverage through the threshold alone. The table is measured, not physical: other layer depths and cloud forms give a somewhat different fraction. Off changes nothing."),
			settings::Field{ "CloudEdgeErosion", "Cloud edge erosion (Nubis)", &Settings::cloudEdgeErosion }.Help("Weather framework W4.A4 (review), with Cloud shape noise (HDRP) and Cloud coverage as cloud fraction on the smooth field: the edge noise is subtracted from the shape in the noise's own units and the density rises to near its full value just inside the eroded surface, as Nubis Evolved does (SIGGRAPH 2022, envelope model: pow(saturate(noise - (1 - profile)), 0.27)). Crisp edges and full cores, and the edge noise carves as deep at every coverage. The coverage-as-fraction switch alone normalised the shape by the coverage, which steepened its ramp, so the same erosion cut a quarter as deep and the clouds went smooth. The coverage table is measured again for this density (SkinTests/coverage_calib_a2.py --edge). Off changes nothing."),
			settings::Field{ "CloudNoiseOutline", "Cloud outline from the noise (HDRP)", &Settings::cloudNoiseOutline }.Help("Weather framework W4 restart R2 (review), with Cloud shape noise (HDRP), Cloud coverage as cloud fraction and Cloud edge erosion on the smooth field: the clouds' outline comes from the 3D shape noise alone, as in HDRP's simple mode (a constant coverage, the clouds the noise's peaks). The weather map's smooth field (5 km cells, +-0.35 around the coverage) drew km-scale masses the noise only carved. The noise is sheared upward by x / 3 + y / 7 as HDRP's AnimateShapeNoisePosition does, so its 9 km tile does not repeat visibly. Its own coverage table (SkinTests/coverage_calib_r2.py). Off changes nothing."),
			settings::Field{ "CloudDensityCurve", "Cloud density curve (HDRP)", &Settings::cloudDensityCurve }.Help("Weather framework W4 restart R3 (review), with Cloud outline from the noise (HDRP): the cumulus' vertical profile is HDRP's Cloudy density curve (keys 0, 0.15 and 1 at 0, 1 and 0.1, flat tangents), applied as HDRP applies it: it scales the coverage in the noise's threshold and the window above it, not the noise. The cloud area then falls with height from just above the base and the tops spread over the layer; HZD's flat-topped profile times the noise gave clouds with vertical sides that all stopped at one height. Its own coverage table (SkinTests/profile_r3.py). Off changes nothing."),
			settings::Field{ "CloudHdrpReplica", "Cloud density: HDRP replica", &Settings::cloudHdrpReplica }.Help("Weather framework W4 restart (review): the low clouds take Unity HDRP's volumetric cloud density line by line (simple mode, Cloudy preset, Quality; VolumetricCloudsUtilities.hlsl EvaluateCloudProperties, SkinTests/refs/hdrp_clouds/README.md). No weather map: the clouds are the HDRP Perlin-Worley shape noise's peaks (20 km a tile) above a threshold set by the height's density curve, eroded by an 8-octave Perlin noise (1.333 km, then 333 m). HDRP's extinction (0.04 per metre times 2 x 0.4^2) instead of the weather's low cloud density; the coverage is HDRP's constant 0.9. For comparison with photos only: the weather does not drive it yet. Off changes nothing."),
			settings::Field{ "CloudBodyTop", "Cloud body height", &Settings::cloudBodyTop, {}, settings::Range{ 0.3f, 1.5f } }.Help("Scale of the cloud tops."),
			settings::Field{ "CloudFragments", "Cloud fragments", &Settings::cloudFragments, {}, settings::Range{ 0.0f, 2.0f } }.Help("The small broken clouds between the cloud bodies (cumulus humilis and fractus), from the shape noise at low coverage; 0 leaves clear sky between the bodies."),
			settings::Field{ "CloudTypeProfiles", "Cloud type profiles", &Settings::cloudTypeProfiles, {}, settings::Range{ 0.0f, 1.0f } }.Help("Each cloud type's own vertical profile and shaping (flat-topped stratocumulus, smooth stratus sheets); 0 keeps the cumulus and stratocumulus profiles alone."),
			settings::Field{ "CloudMidTexture", "Altocumulus photograph", &Settings::cloudMidTexture, {}, settings::Range{ 0u, 3u } }.Help("Which photograph the altocumulus layer takes: 0 Andes, 1 soft rows, 2 sheet, 3 thin."),
			settings::Field{ "CloudHighShading", "High cloud photo shading", &Settings::cloudHighShading, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much of the photographs' own light and shade the high layers keep over the game's lighting."),
			settings::Field{ "CloudAltostratusTexture", "Altostratus texture", &Settings::cloudAltostratusTexture, {}, settings::Range{ 0u, 1u } }.Help("0 a smooth grey sheet with faint waves, 1 a thinner sheet striated along the wind, blue where it is thinnest. Pictures by Seedream 5.5 looking straight up, made to tile by SkinTests/highcloud_photo.py."),
			settings::Field{ "CloudCirrusTexture", "Cirrus texture", &Settings::cloudCirrusTexture, {}, settings::Range{ 0u, 1u } }.Help("0 the photograph (fibratus), 1 hooked strands (uncinus; Seedream 5.5, made to tile by SkinTests/highcloud_photo.py)."),
			settings::Field{ "CloudCirrostratusTexture", "Cirrostratus texture", &Settings::cloudCirrostratusTexture, {}, settings::Range{ 0u, 1u } }.Help("0 an even veil (nebulosus), 1 a fibrous veil (fibratus). Pictures by Seedream 5.5 looking straight up, made to tile by SkinTests/highcloud_photo.py."),
			settings::Field{ "CloudCirrocumulusTexture", "Cirrocumulus texture", &Settings::cloudCirrocumulusTexture, {}, settings::Range{ 0u, 1u } }.Help("0 even small grains, 1 grains in rows (undulatus). Pictures by Seedream 5.5 looking straight up, made to tile by SkinTests/highcloud_photo.py."),
			settings::Field{ "CloudAccumulation", "Cloud temporal accumulation", &Settings::cloudAccumulation, {}, settings::Range{ 0.0f, 0.95f } }.Help("How much of the previous frames each traced texel keeps: higher averages away more of the march's noise (grain), too high smears moving clouds."),
			settings::Field{ "CloudCurl", "Cloud edge swirl", &Settings::cloudCurl, {}, settings::Range{ 0.0f, 0.5f } }.Help("Kilometres the edge noise is swirled by (strongest at the base): breaks straight edges and adds turbulence; 0 leaves it off."),
			settings::Field{ "CloudPenetration", "Cloud light penetration", &Settings::cloudPenetration, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much sunlight reaches deep into the clouds through forward scattering (the light falls off four times slower for this share): lit, luminous clouds and glowing edges against the sun; 0 leaves the plain falloff."),
			settings::Field{ "CloudSkyOcclusion", "Cloud sky occlusion", &Settings::cloudSkyOcclusion, {}, settings::Range{ 0.0f, 3.0f } }.Help("How much the cloud above a point dims the sky light reaching it: bright tops, darker bases and cores; 0 dims it by height only."),
			settings::Field{ "CloudPowder", "Cloud powder", &Settings::cloudPowder, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much dimmer the diffused light is right at a lit surface than a little inside it (HZD's powdered sugar look): rounded lobes with darker rims and brighter folds; 0 leaves it out."),
			settings::Field{ "CloudLightErosion", "Cloud light sample erosion", &Settings::cloudLightErosion, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much the light sees the cloud that is drawn: the cheap density samples toward the light and the sky take the edge noise's mean erosion, and the light samples within a lobe's size take the edge noise itself, so the lobes shade one another. Without it the light sees a fatter, smooth cloud whose outer shell shadows the lit faces too, and the clouds turn one even grey; 0 leaves it off."),
			settings::Field{ "CloudLightSamples", "Cloud light samples", &Settings::cloudLightSamples, {}, settings::Range{ 3u, 12u } }.Help("Density samples toward the light at each step, at doubling distances: more reach farther or, with a shorter first step, resolve smaller lobes."),
			settings::Field{ "CloudLightStep", "Cloud light first step", &Settings::cloudLightStep, {}, settings::Range{ 0.01f, 0.2f } }.Help("Kilometres to the first density sample toward the light; the others double it."),
			settings::Field{ "CloudSkyDirection", "Cloud sky light direction", &Settings::cloudSkyDirection, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much the sky light follows the part of the sky a cloud's visible face looks at (it faces back toward you on average): clouds toward a low sun take the bluer sky behind you in their shadows, clouds with the sun behind you the bright sky around it; 0 takes the whole sky's mean."),
			settings::Field{ "CloudDeepTint", "Cloud deep light colour", &Settings::cloudDeepTint, {}, settings::Range{ 0.0f, 1.0f } }.Help("How far the light diffused deep inside a cloud takes the colour of the sky light around it instead of the sun's: thick decks and the bases of large clouds go the grey of an overcast instead of the sun's warmth. 0 keeps the sun's colour throughout. An art parameter, not physics (weather framework W3.3 step 6): light scattered many times keeps the colour of the light that went in, the sun's and the sky's by their strength (the sky's comes in apart, as the clouds' sky light, and at noon the sun's diffused light outshines it tenfold), so physically this is 0 (the default since W3's switch-over; 0.5 had been set to make decks as grey as NAC's). A weather variable, so a weather or template can set its own."),
			settings::Field{ "CloudEdgeSharpness", "Cloud edge sharpness", &Settings::cloudEdgeSharpness, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much narrower the clouds' edges are, from clear to opaque (up to a tenth of the noise's ramp): crisper outlines and lobes; less toward the base, whose wisps stay soft. 0 leaves the noise's ramp."),
			settings::Field{ "CloudDebugView", "Cloud debug view", &Settings::cloudDebugView, {}, settings::Range{ 0u, 4u } }.Help("Development aid: 1 the optical depth toward the light (red within 2, green within 10, blue within 50), 2 the light alone, 3 the sky light alone, 4 the opacity alone (an even grey cloud: the outline's sharpness); 0 off."),
			settings::Field{ "CloudDetailFine", "Cloud fine detail", &Settings::cloudDetailFine, {}, settings::Range{ 0.0f, 1.0f } }.Help("A finer octave of the edge noise (a third of its tile) mixed into the erosion: texture within the lobes; it fades out with distance. 0 leaves it out."),
			settings::Field{ "CloudResolution", "Cloud resolution", &Settings::cloudResolution, {}, settings::Range{ 0u, 1u } }.Help("0: the clouds accumulate at half the screen's resolution (traced at a quarter); 1: at the full resolution (traced at half), sharper and about four times the trace's cost."),
			settings::Field{ "CloudFreeze", "Freeze the clouds", &Settings::cloudFreeze }.Help("Development aid: the clouds stop drifting with the wind and stay the same between captures."),
			settings::Field{ "CloudCapture", "Capture cloud frames", &Settings::cloudCapture, {}, settings::Range{ 0u, 999999u } }.Help("Development aid: each new value copies the next 16 consecutive frames of the clouds' history, its opacity and the trace to Documents/My Games/Fallout4/F4SE/FO4CommunityShaders/captures/clouds/<value> as raw half floats, with a manifest (the motion tests read them); 0 off."),
			settings::Field{ "CloudReplaceLayers", "Replace the 2D clouds", &Settings::cloudReplaceLayers }.Help("Where the volumetric clouds draw, the weather's 2D cloud layers fade out and the surfaces take the volumetric clouds' shadows (through Cloud Shadows)."),
			settings::Field{ "FixCloudCellSize", "Fix: cloud sizes blend between cells", &Settings::fixCloudCellSize }.Help("Review toggle (W0, cloud shapes): a cloud's size, which sets how deep its body is and how it is shaped, is averaged over the weather map's overlapping cells, weighted by their strength, instead of taken from the strongest cell alone. Off, the size jumps where two cells' strengths cross, which can step a cloud that spans both into blocks with straight sides (seen with per-weather limits on the largest clouds); with the default coverage only some outlines change. The weather map is rebuilt when this changes."),
			settings::Field{ "ConvectionFromSun", "Convection follows the sun", &Settings::convectionFromSun }.Help("Weather framework W4.2 (review): the cumulus grow over the day with the ground's heating, the sun's height over the climate's own day (sunrise and sunset in the middle of its windows) an hour and a half late: fair-weather cumulus cover peaks near 14:00 where the sun stands highest at 12:30 (Berg and Kassianov 2008), times the weather's Low clouds: convection. Off: fixed hours whatever the climate (growing from 7:00 to 14:00, flattening from 16:00 to 20:30)."),
			settings::Field{ "StratocumulusCells", "Stratocumulus elements", &Settings::stratocumulusCells }.Help("Weather framework W4.3 (review): a cloud deck is made of stratocumulus elements (WMO: rounded masses or rolls, the undersurface's relief), each a thicker core hanging lower between thinner seams, which open as the cover breaks; their size and rolls come from the weather's description, and the more stratiform the deck the flatter they lie. Off: the deck's top follows the cumulus cells' field and its base is flat."),
			settings::Field{ "PrecipitationClouds", "Precipitation shapes the base", &Settings::precipitationClouds }.Help("Weather framework W4.4 (review): the weather's precipitation blurs a deck's base and hangs ragged fragments under it (WMO: nimbostratus looks diffuse from the rain or snow falling out of it, and low ragged clouds often lie below it, made by turbulence in the air the precipitation moistens). The base fades in over up to 0.3 km at moderate rain (4 mm an hour) instead of a twentieth of the layer, and the fragments take a 0.2 km band under the deck (a WMO example: pannus at 200 m under a 400 m base); both are estimates. Off: a sharp base, no fragments."),
			settings::Field{ "SkyViewSteps", "Sky-view steps", &Settings::skyViewSteps, {}, settings::Range{ 8u, 64u } }.Help("Ray-march steps of the per-frame sky-view LUT.") }
	};

	// The settings a weather (or "@template") may override, the "atmosphere" block (the Weather page, step 3; the list the
	// user reviewed on 2026-12-03 in SkinTests/refs/weather_overrides_list.md): looks that change with the weather and
	// blend smoothly through a transition. Not quality or cost, development, interiors, calibration, what would move the sun
	// or rescale the noise in a transition, nor what the clouds block already sets per weather.
	inline constexpr std::array<std::string_view, 20> kWeatherVariables{
		// Sky, sun and atmosphere.
		"SkyBrightness", "SunGlare", "Haze", "GroundAlbedo",
		// Fog and volumetric light.
		"FogDensity",
		"VolumetricNoise", "NativeGodrays", "LocalLightScattering", "CloudShadowStrength",
		// The clouds' shape, edges and the altocumulus photograph.
		"CloudBodyFill", "CloudBodyTop", "CloudFragments", "CloudDetail", "CloudCurl", "CloudEdgeSharpness", "CloudDetailFine", "CloudMidTexture",
		// The clouds' brightness and colour.
		"CloudAmbient", "CloudMultipleScattering", "CloudDeepTint"
	};

	// The weather variables' kinds (weather framework W3.7, weather::VariableKind; SkinTests/refs/w3_design.md section 十三).
	// Art: named scales and looks, each acting in one place (UE's SkyAtmosphere Art Direction): the sky's radiance (its
	// SkyLuminanceFactor), the sun's glare billboard, the haze and fog amounts over the description's visibility (its
	// AerialPespectiveViewDistanceScale), the sky's light on the clouds and their multiple scattering, their deep light's
	// colour, the clouds' shadows in the air, the game's godrays, the fog's noise and the lamps' scattering in it (a
	// light's VolumetricScatteringIntensity). The rest are the physical model's own parameters: the ground's albedo and
	// the volumetric clouds' shape and phase. (The old paths the W3 model chain replaced went with W3's switch-over.)
	inline constexpr std::array<std::string_view, 11> kWeatherArtVariables{
		"SkyBrightness", "SunGlare", "Haze", "FogDensity", "CloudAmbient", "CloudMultipleScattering", "CloudDeepTint", "CloudShadowStrength",
		"NativeGodrays", "VolumetricNoise", "LocalLightScattering"
	};
}
