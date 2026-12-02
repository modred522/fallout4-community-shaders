#pragma once

#include "Settings/SettingsSchema.h"

#include <cstdint>

namespace cs::features::atmosphere
{
	struct Settings
	{
		// Sky.
		float skyBrightness = 1.0f;
		// 0 draws the physical sky, 1 the weather's authored sky colors.
		float authoredBlend = 0.0f;
		// Cloudy weathers take this share of their authored sky, rainy and snowy ones all of it, until volumetric
		// clouds can light an overcast sky; a clear-sky model alone shows dark gaps between overcast cloud layers.
		float weatherSkyBlend = 1.0f;
		// Most degrees the sky's sun is raised near the horizon so its twilight follows the climate's sunrise and
		// sunset windows, which FO4 lights as day while the disc is still 9 degrees under the horizon; 0 is physical.
		float twilightLift = 12.0f;
		// How far the physical sky's overall brightness follows the game's authored ambient light (log ratio share).
		// The game keeps its authored sunlight and ambient (NAC); a sky far darker than that ambient makes auto exposure
		// lift the scene and dims the sky-cube ambient. Hue and gradients stay physical. 0 is physical.
		float authoredBrightness = 0.8f;
		// Share of the cloud color taken from the atmosphere's light; the authored brightness stays.
		float cloudRelight = 0.5f;
		float sunGlare = 1.0f;
		float starBrightness = 1.0f;
		// The sun and moon the sky draws itself (fixCelestialBodies). The disc's angular diameter (degrees; the real sun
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
		// The moon's disc (fixCelestialBodies): its mean luminance over a white surface lit by its own light. The game's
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
		float fogPhase = 0.5f;
		float fogAlbedo = 0.9f;
		// Share of the fog's ambient light taken from the game's authored ambient (DALC) rather than the physical sky,
		// so the haze matches the scene's NAC lighting (the physical twilight sky would tint it magenta).
		float fogGameAmbient = 0.75f;
		// Share of the game's own fog amount and color in covered weathers outdoors (Fog.hlsli StockShare).
		float coveredStockFog = 1.0f;
		// Fog color from the sky along the view (Fog.hlsli SkyMatch, SkyFog.hlsli): covered weathers' authored fog color,
		// and the ambient part of clear weathers' haze.
		float skyMatchedFog = 1.0f;
		float skyMatchedHaze = 1.0f;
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
		float localLightPhase = 0.3f;
		bool volumetricInteriors = true;
		// Cloud shadows in the fog and the aerial perspective (crepuscular rays), from the active cloud provider.
		bool cloudShadows = true;
		float cloudShadowStrength = 1.0f;
		float interiorFogDensity = 1.0f;
		// Volumetric clouds (P6): a 2.5D layer whose coverage and type follow the weather.
		bool volumetricClouds = true;
		float cloudCoverage = 1.0f;  // scale of the weather's coverage
		// Extinction per km at full density. 180 (2026-11-30, from 90): cumulus optical depths, so the cloud bodies shade
		// from the lit side to the far side as in the references (lit / shadow luminance about 2.1-2.9 at a 35 degree sun);
		// 200 with the finer edge erosion (2026-12-01, the user's pick of the second lighting review).
		// The volumetric clouds by weather class (2026-12-01, plan v7 step 5). Each weather takes a class from a table of the
		// base game's and NAC's weathers (else from its flags: rainy, snow, cloudy, pleasant), and a transition blends the
		// two classes' values: coverage, kind (0 stratus .. 1 cumulus), the altocumulus and cirrus layers' shares, the
		// layer's base and thickness (km) and the extinction (per km at full density).
		float cloudClearCoverage = 0.08f, cloudClearType = 0.95f, cloudClearAltocumulus = 0.0f, cloudClearCirrus = 0.35f, cloudClearBase = 1.6f, cloudClearThickness = 1.6f, cloudClearDensity = 200.0f;                                                               // Clear: NAC's clear sky, the base game's clearest skies: a few small fair-weather clouds
		float cloudFairCoverage = 0.22f, cloudFairType = 0.9f, cloudFairAltocumulus = 0.25f, cloudFairCirrus = 0.4f, cloudFairBase = 1.5f, cloudFairThickness = 2.2f, cloudFairDensity = 200.0f;                                                                       // Fair: NAC's clear, light fog and hazy weathers: scattered small cumulus
		float cloudCloudyCoverage = 0.42f, cloudCloudyType = 0.8f, cloudCloudyAltocumulus = 0.45f, cloudCloudyCirrus = 0.4f, cloudCloudyBase = 1.4f, cloudCloudyThickness = 2.6f, cloudCloudyDensity = 200.0f;                                                         // Cloudy: NAC's cloudy and half clear: cumulus with blue sky between
		float cloudVeryCloudyCoverage = 0.8f, cloudVeryCloudyType = 0.45f, cloudVeryCloudyAltocumulus = 0.5f, cloudVeryCloudyCirrus = 0.2f, cloudVeryCloudyBase = 1.3f, cloudVeryCloudyThickness = 2.6f, cloudVeryCloudyDensity = 120.0f;                              // Very cloudy: NAC's very cloudy and half overcast: mostly covered, a few gaps
		float cloudBrightOvercastCoverage = 0.92f, cloudBrightOvercastType = 0.4f, cloudBrightOvercastAltocumulus = 0.3f, cloudBrightOvercastCirrus = 0.0f, cloudBrightOvercastBase = 1.2f, cloudBrightOvercastThickness = 2.0f, cloudBrightOvercastDensity = 170.0f;  // Bright overcast: NAC's bright and sunny overcasts: a thinner, brighter deck the sun glows through in places
		float cloudOvercastCoverage = 0.95f, cloudOvercastType = 0.3f, cloudOvercastAltocumulus = 0.2f, cloudOvercastCirrus = 0.0f, cloudOvercastBase = 1.0f, cloudOvercastThickness = 2.0f, cloudOvercastDensity = 220.0f;                                            // Overcast: NAC's overcasts, dark sky and fogs: a grey deck
		float cloudDarkOvercastCoverage = 1.0f, cloudDarkOvercastType = 0.2f, cloudDarkOvercastAltocumulus = 0.0f, cloudDarkOvercastCirrus = 0.0f, cloudDarkOvercastBase = 0.9f, cloudDarkOvercastThickness = 2.4f, cloudDarkOvercastDensity = 300.0f;                 // Dark overcast: NAC's dark overcasts and dark sky, the base game's dark skies: a thick, low, dark deck
		float cloudRainCoverage = 1.0f, cloudRainType = 0.15f, cloudRainAltocumulus = 0.0f, cloudRainCirrus = 0.0f, cloudRainBase = 0.7f, cloudRainThickness = 2.6f, cloudRainDensity = 260.0f;                                                                        // Rain: rain and thunderstorms: a low, dark deck
		float cloudSnowCoverage = 1.0f, cloudSnowType = 0.15f, cloudSnowAltocumulus = 0.0f, cloudSnowCirrus = 0.0f, cloudSnowBase = 0.8f, cloudSnowThickness = 2.0f, cloudSnowDensity = 220.0f;                                                                        // Snow: snow: a low, pale deck
		bool cloudPrecipitation = true;                                                                                                                                                                                                                                // rain and snow weathers take the volumetric clouds too (their classes); off keeps their 2D layers
		float cloudShapeSize = 9.0f;                                                                                                                                                                                                                                   // km per shape noise tile
		// The edge noise: a 0.85 km tile eroding 0.55 (2026-12-01, from 0.7 and 0.4): smaller lobes, closer to the 4K
		// references, and fewer, more broken clouds on fair days, which the user had found too cloudy.
		float cloudDetailSize = 0.85f;  // km per detail noise tile
		float cloudDetail = 0.55f;      // edge erosion
		// Primary ray-march steps: 48 (2026-12-01, from 64), about 0.3 ms less at 4K with no visible change at 1:1.
		std::uint32_t cloudSteps = 48;
		// Scale of the sky light on the clouds: 0.8 (2026-12-01, from 1) with the sky occlusion and the ground light.
		float cloudAmbient = 0.8f;
		// Scale of the diffusion term (light scattered many times inside the cloud). 3.4 (2026-11-30, from 2.5): the lit
		// faces of a thick cloud reflect about 0.85 of the sunlight, and the denser bodies keep their brightness; 3.8
		// (2026-12-01) with the steeper falloff below.
		float cloudMultipleScattering = 3.8f;
		float cloudNoiseBlur = 1.0f;     // scale of the noise filter's footprint (1: one pixel)
		float cloudLayerPull = 0.25f;    // pull of the game's 2D layer coverage
		float cloudDistance = 60.0f;     // km
		bool cloudReplaceLayers = true;  // the volumetric clouds replace the weather's 2D layers and their shadows
		bool cloudFreeze = false;        // development: the clouds hold still (the same clouds in every capture)
		// Cloud bodies (C1-C2b, T1): distinct clouds from a cell map with clear sky between, flat bases and domed tops,
		// against the smooth coverage field whose noise peaks scatter crumbs over the whole sky. On by default since
		// 2026-12-01 (the user's pick of the second lighting review, which was shot with them).
		float cloudBodies = 1.0f;
		float cloudBodyFill = 0.6f;      // the coverage inside a body (fair weather; cloudier skies fill more)
		float cloudBodyTop = 1.0f;       // scale of the cloud tops
		float cloudFragments = 1.0f;     // the fragments between the bodies (1: the fair-weather smooth field)
		float cloudTypeProfiles = 1.0f;  // the cloud types' own profiles and shaping (0: the cumulus and stratocumulus ones alone)
		// The high cloud layers (photographic textures, Data/Shaders/FO4/Atmosphere/HighClouds).
		std::uint32_t cloudMidTexture = 1;  // which altocumulus photograph (1, soft rows: the user's pick on 2026-11-30)
		float cloudHighShading = 0.6f;      // how much of the photographs' own shading lies over the lighting
		float cloudAccumulation = 0.9f;     // the history's share where a texel is traced again (0.9: about twenty frames)
		std::uint32_t cloudJitter = 1;      // the march's start offsets: 0 white noise, 1 each pixel's own random start stepped by the golden ratio
		std::uint32_t cloudResolution = 0;  // the clouds' history: 0 half the screen's resolution (traced at a quarter), 1 full (traced at half)
		float cloudCurl = 0.0f;             // km the detail noise's samples are swirled by (HZD's curl distortion)
		float cloudPenetration = 0.0f;      // light carried deep into the clouds (Nubis 2017's attenuation clamp; 0.7 there)
		// The second lighting review's defaults (2026-12-01, the user's pick): backlit clouds glow at their thin parts and
		// edges while the thick bodies darken (the forward bias fading over 20 optical depths combines the glow and the
		// silver lining), the sky light follows the cloud above and the face toward the eye, the ground lights the bases.
		float cloudForwardFade = 20.0f;       // the optical depth over which the diffused light's forward bias fades (0: it grows instead)
		float cloudForwardScattering = 0.7f;  // the eccentricity of the light diffused through the clouds (Wrenninge's octaves, UE5)
		float cloudSkyOcclusion = 1.0f;       // the sky light dimmed by the cloud above a point (Nubis Cubed, HDRP); 0: by height only
		float cloudGroundBounce = 0.3f;       // the ground's albedo lighting the cloud bases from below (HDRP, UE5, Takram)
		float cloudMultipleFalloff = 1.3f;    // how fast the diffused light falls off with the optical depth toward the light (1: two-stream diffusion)
		float cloudPowder = 0.0f;             // the diffused light building up below a lit surface (HZD's powder effect)
		float cloudDetailFine = 0.35f;        // a finer octave of the edge noise (a third of its tile) mixed in
		float cloudLightErosion = 1.0f;       // the light sees the drawn cloud: mean erosion on its cheap samples, the edge noise on its near ones
		std::uint32_t cloudLightSamples = 6;  // samples toward the light per step, at doubling distances
		float cloudLightStep = 0.05f;         // km to the first of them
		float cloudSkyDirection = 1.0f;       // the sky light on a surface facing back along the view (L1 harmonics) over the sphere's mean
		float cloudEdgeSharpness = 1.0f;      // how much narrower the edge's ramp is inside the solid bodies (1: the user's pick, 2026-12-01)
		float cloudDeepTint = 0.5f;           // how far the diffused light deep in a cloud turns to the sky light's colour (0.5: decks as grey as NAC's, 2026-12-01)
		std::uint32_t cloudDebugView = 0;     // development views: 1 the optical depth toward the light, 2 the light alone, 3 the sky light alone, 4 the opacity
		// The W0.3 review (architecture audit 2.2): each baseline fix behind its own toggle, off until the user signs it off.
		bool fixCloudOcclusion = false;   // the sun, moon and stars behind a volumetric cloud dimmed once, not twice
		bool fixCloudJitter = false;      // the cloud trace's rays without the anti-aliasing's jitter, which its reprojection does not undo
		bool fixCelestialBodies = false;  // the sky draws the sun's disc and relights the moon by their own light (item 3d)
		bool fixTwilightLift = false;     // the sky's sun is not raised above the disc while it is up, nor above the horizon (item 3a)
		bool fixSkyFogLoop = false;       // the fog over the sky is lit by the clear sky, not by the drawn sky that holds it (item 5)
		bool fixFogBaseCap = false;       // the height fog no denser under its base than at it (item 6)
		// The W0 review's cloud shapes, from the parked WIP (1981995c); its per-weather looks wait for the weather profiles (W5).
		bool fixCloudCellSize = false;  // a cloud's size averaged over the weather map's cells, not the strongest cell's
		bool fixCloudPillars = false;   // small and weak cells and the fragments stay low
		// Quality.
		std::uint32_t skyViewSteps = 48;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "SkyBrightness", "Sky brightness", &Settings::skyBrightness, {}, settings::Range{ 0.1f, 4.0f } }.Help("Scale of the physical sky's radiance."),
			settings::Field{ "AuthoredBlend", "Weather sky colors", &Settings::authoredBlend, {}, settings::Range{ 0.0f, 1.0f } }.Help("0 draws the physical sky; 1 keeps the weather's authored sky colors (NAC, vanilla)."),
			settings::Field{ "WeatherSkyBlend", "Overcast weathers keep their sky", &Settings::weatherSkyBlend, {}, settings::Range{ 0.0f, 1.0f } }.Help("Cloudy, rainy and snowy weathers, and any whose authored sky is grey, keep their authored sky; the clear-sky model cannot light cloud cover or precipitation yet."),
			settings::Field{ "TwilightLift", "Twilight lift", &Settings::twilightLift, {}, settings::Range{ 0.0f, 12.0f } }.Help("Most degrees the sky's sun is raised near the horizon: the climate's sunrise and sunset windows map onto civil twilight (-6 to +6 degrees) as the game lights them; 0 is physical."),
			settings::Field{ "AuthoredBrightness", "Follow authored brightness", &Settings::authoredBrightness, {}, settings::Range{ 0.0f, 1.0f } }.Help("How far the sky's overall brightness follows the game's authored ambient light (NAC, vanilla), so sky and scene stay consistent; colors and gradients stay physical. 0 is physical."),
			settings::Field{ "CloudRelight", "Cloud relighting", &Settings::cloudRelight, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much of the cloud color comes from the atmosphere's sun, moon and sky light; the authored brightness stays."),
			settings::Field{ "SunGlare", "Sun glare", &Settings::sunGlare, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the weather's sun glare billboard; the physical sky already holds the aureole."),
			settings::Field{ "StarBrightness", "Star brightness", &Settings::starBrightness, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the stars after atmospheric extinction."),
			settings::Field{ "SunDiameter", "Sun diameter", &Settings::sunDiameter, settings::Range{ 0.1f, 5.0f }, settings::Range{ 0.2f, 3.0f } }.Help("Angular diameter of the sun's disc the sky draws (Fix: the sky draws the sun and moon); the real sun is 0.53 degrees."),
			settings::Field{ "SunDiscBrightness", "Sun disc brightness", &Settings::sunDiscBrightness, settings::Range{ 1.0f, 100000.0f }, settings::Range{ 10.0f, 50000.0f } }.Help("The drawn disc's mean luminance over a white surface lit by the same sunlight, before the atmosphere dims and reddens it along the view. Physically it is pi over the disc's solid angle (about 46,000 at 0.53 degrees); lower keeps bloom and local exposure in range."),
			settings::Field{ "Haze", "Haze", &Settings::haze, {}, settings::Range{ 0.1f, 10.0f } }.Help("Aerosol density multiplier: whiter, brighter skies and redder sunsets."),
			settings::Field{ "WeatherHaze", "Haze from weather", &Settings::weatherHaze }.Help("Scales the aerosol density by the weather's fog distance."),
			settings::Field{ "Ozone", "Ozone", &Settings::ozone, {}, settings::Range{ 0.0f, 3.0f } }.Help("Ozone absorption scale; it keeps the twilight sky blue."),
			settings::Field{ "GroundAlbedo", "Ground albedo", &Settings::groundAlbedo, {}, settings::Range{ 0.0f, 1.0f } }.Help("Ground reflectance in the multiple scattering."),
			settings::Field{ "MultipleScattering", "Multiple scattering", &Settings::multipleScattering, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the higher scattering orders."),
			settings::Field{ "MoonBrightness", "Moon sky brightness", &Settings::moonBrightness, {}, settings::Range{ 0.0f, 10.0f } }.Help("Scale of the moonlit sky against the game's moonlight."),
			settings::Field{ "MoonDiscBrightness", "Moon disc brightness", &Settings::moonDiscBrightness, settings::Range{ 0.0f, 10000.0f }, settings::Range{ 1.0f, 2000.0f } }.Help("The moon's mean luminance (its phase texture, without the glow the texture paints around it) over a white surface lit by the game's moonlight (Fix: the sky draws the sun and moon). Physically about 1300 at the game's moon size, which would wash its texture out; under NAC's moonlight 30 matches the weather's moon and 50 sits a little brighter with the maria intact."),
			settings::Field{ "NightAirglow", "Night airglow", &Settings::nightAirglow, {}, settings::Range{ 0.0f, 0.05f } }.Help("Faint sky radiance that keeps moonless nights from going black."),
			settings::Field{ "SunIlluminance", "Fallback sun illuminance", &Settings::sunIlluminance, {}, settings::Range{ 0.1f, 20.0f } }.Help("Sun illuminance used until the game's sunlight has been measured."),
			settings::Field{ "Fog", "Physical fog", &Settings::fog }.Help("Replaces the stock distance fog with the atmosphere's haze and a height fog shaped by the weather and lit by the sun, moon and sky."),
			settings::Field{ "FogDensity", "Fog density", &Settings::fogDensity, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the weather's fog density; in cloudy, rainy, snowy and foggy weathers outdoors it scales the game's own fog."),
			settings::Field{ "FogPhase", "Fog forward scattering", &Settings::fogPhase, {}, settings::Range{ 0.0f, 0.95f } }.Help("Henyey-Greenstein anisotropy: higher brightens fog toward the sun."),
			settings::Field{ "FogGameAmbient", "Fog ambient from the game", &Settings::fogGameAmbient, {}, settings::Range{ 0.0f, 1.0f } }.Help("Share of the fog's ambient light from the game's authored ambient instead of the physical sky; keeps the haze in the scene's lighting. Outdoors the sky-matched haze light replaces it by its own share (Haze light from the sky)."),
			settings::Field{ "CoveredStockFog", "Stock fog in covered weathers", &Settings::coveredStockFog, {}, settings::Range{ 0.0f, 1.0f } }.Help("Share of the game's own fog amount and color outdoors in cloudy, rainy, snowy and foggy weathers; the volumetric light keeps its local lights and shafts."),
			settings::Field{ "SkyMatchedFog", "Fog color from the sky (covered weathers)", &Settings::skyMatchedFog, {}, settings::Range{ 0.0f, 1.0f } }.Help("Share of the fog color taken from the sky behind each surface in cloudy, rainy, snowy and foggy weathers outdoors, so distant buildings fade into the sky instead of standing out brighter than it."),
			settings::Field{ "SkyMatchedHaze", "Haze light from the sky (clear weathers)", &Settings::skyMatchedHaze, {}, settings::Range{ 0.0f, 1.0f } }.Help("Share of the haze's ambient light taken from the sky along the view in clear weathers, so distant terrain fades into the sky's color."),
			settings::Field{ "FogAlbedo", "Fog albedo", &Settings::fogAlbedo, {}, settings::Range{ 0.0f, 1.0f } }.Help("Share of the fog's extinction that scatters light rather than absorbing it."),
			settings::Field{ "Volumetric", "Volumetric light", &Settings::volumetric }.Help("Fog near the camera as a froxel volume lit through the sun's cascades: light shafts through trees and buildings."),
			settings::Field{ "VolumetricRange", "Volumetric range", &Settings::volumetricRange, {}, settings::Range{ 50.0f, 800.0f } }.Help("Metres the froxel volume reaches; the analytic fog takes over beyond."),
			settings::Field{ "VolumetricQuality", "Volumetric quality", &Settings::volumetricQuality, {}, settings::Range{ 0u, 2u } }.Help("0 low (24-pixel tiles, 48 slices), 1 high (16, 64), 2 ultra (12, 96)."),
			settings::Field{ "VolumetricHistory", "Temporal accumulation", &Settings::volumetricHistory, {}, settings::Range{ 0.0f, 0.97f } }.Help("Share of the reprojected previous frame in each froxel; higher is smoother and slower to react."),
			settings::Field{ "VolumetricNoise", "Fog detail", &Settings::volumetricNoise, {}, settings::Range{ 0.0f, 1.0f } }.Help("Strength of the wind-driven noise that breaks the fog up."),
			settings::Field{ "VolumetricNoiseSize", "Fog detail size", &Settings::volumetricNoiseSize, {}, settings::Range{ 5.0f, 200.0f } }.Help("Metres per noise cell."),
			settings::Field{ "VolumetricCheckerboard", "Half-rate injection", &Settings::volumetricCheckerboard }.Help("Lights half the froxels each frame in a checkerboard and reprojects the rest: about half the injection cost."),
			settings::Field{ "VolumetricAdaptive", "Adaptive quality", &Settings::volumetricAdaptive }.Help("Coarsens the froxel tiles while the volume exceeds its budget and refines them when it has room."),
			settings::Field{ "VolumetricBudget", "Volumetric budget", &Settings::volumetricBudget, {}, settings::Range{ 0.25f, 4.0f } }.Help("GPU milliseconds the adaptive quality aims for."),
			settings::Field{ "NativeGodrays", "Native godrays", &Settings::nativeGodrays, {}, settings::Range{ 0.0f, 1.0f } }.Help("Scale of the game's NVIDIA godrays while the volumetric light runs (needs Sky Sync); 0 avoids doubled shafts. Covered weathers keep their authored godrays."),
			settings::Field{ "VolumetricLocalLights", "Local lights in fog", &Settings::volumetricLocalLights }.Help("Lamps, fires and spotlights scatter in the volumetric fog, shadowed by their local shadow maps (needs Light Limit Fix)."),
			settings::Field{ "LocalLightScattering", "Local light scattering", &Settings::localLightScattering, {}, settings::Range{ 0.0f, 8.0f } }.Help("Scale of the local lights' scattering in the fog."),
			settings::Field{ "LocalLightPhase", "Local light anisotropy", &Settings::localLightPhase, {}, settings::Range{ 0.0f, 0.9f } }.Help("Henyey-Greenstein anisotropy of the local lights' scattering."),
			settings::Field{ "CloudShadows", "Cloud shadows in the air", &Settings::cloudShadows }.Help("The clouds shadow the volumetric fog and the distant haze: crepuscular rays through cloud gaps (the volumetric clouds' own shadows; the 2D layers' need Cloud Shadows)."),
			settings::Field{ "CloudShadowStrength", "Cloud shadow strength", &Settings::cloudShadowStrength, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much of the clouds' opacity shadows the air."),
			settings::Field{ "VolumetricInteriors", "Interior fog", &Settings::volumetricInteriors }.Help("Interiors get the volumetric fog from their lighting's fog, lit by local lights."),
			settings::Field{ "InteriorFogDensity", "Interior fog density", &Settings::interiorFogDensity, {}, settings::Range{ 0.0f, 8.0f } }.Help("Scale of the interior fog's density."),
			settings::Field{ "VolumetricClouds", "Volumetric clouds", &Settings::volumetricClouds }.Help("Ray-marched 3D clouds over the sky, their coverage, type and height following the weather's class (rain and snow too, see Clouds in rain and snow); radiation storms, dust and other tinted skies keep their 2D clouds."),
			settings::Field{ "CloudCoverage", "Cloud coverage", &Settings::cloudCoverage, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the weather's cloud coverage."),
			settings::Field{ "CloudClearCoverage", "Clear: coverage", &Settings::cloudClearCoverage, {}, settings::Range{ 0.0f, 1.0f } }.Help("Clear weathers (NAC's clear sky, the base game's clearest skies: a few small fair-weather clouds). The share of the sky the clouds cover in this weather (before the global coverage scale)."),
			settings::Field{ "CloudClearType", "Clear: type", &Settings::cloudClearType, {}, settings::Range{ 0.0f, 1.0f } }.Help("Clear weathers (NAC's clear sky, the base game's clearest skies: a few small fair-weather clouds). The clouds' kind: 0 stratus sheets, 0.5 stratocumulus, 1 cumulus (the weather map varies it by about 0.3 around this)."),
			settings::Field{ "CloudClearAltocumulus", "Clear: altocumulus", &Settings::cloudClearAltocumulus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Clear weathers (NAC's clear sky, the base game's clearest skies: a few small fair-weather clouds). The share of the sky the altocumulus layer's patches cover at about 4.3 km (photographs, with the cloud bodies)."),
			settings::Field{ "CloudClearCirrus", "Clear: cirrus", &Settings::cloudClearCirrus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Clear weathers (NAC's clear sky, the base game's clearest skies: a few small fair-weather clouds). The share of the sky the cirrus layer's patches cover at about 8.5 km (a photograph, with the cloud bodies)."),
			settings::Field{ "CloudClearBase", "Clear: base", &Settings::cloudClearBase, {}, settings::Range{ 0.3f, 6.0f } }.Help("Clear weathers (NAC's clear sky, the base game's clearest skies: a few small fair-weather clouds). Kilometres above sea level where the cloud layer starts."),
			settings::Field{ "CloudClearThickness", "Clear: thickness", &Settings::cloudClearThickness, {}, settings::Range{ 0.3f, 8.0f } }.Help("Clear weathers (NAC's clear sky, the base game's clearest skies: a few small fair-weather clouds). Kilometres from the layer's base to its top; cumulus reach most of it, stratus stay low."),
			settings::Field{ "CloudClearDensity", "Clear: density", &Settings::cloudClearDensity, {}, settings::Range{ 1.0f, 600.0f } }.Help("Clear weathers (NAC's clear sky, the base game's clearest skies: a few small fair-weather clouds). Extinction per kilometre inside a cloud at full density."),
			settings::Field{ "CloudFairCoverage", "Fair: coverage", &Settings::cloudFairCoverage, {}, settings::Range{ 0.0f, 1.0f } }.Help("Fair weathers (NAC's clear, light fog and hazy weathers: scattered small cumulus). The share of the sky the clouds cover in this weather (before the global coverage scale)."),
			settings::Field{ "CloudFairType", "Fair: type", &Settings::cloudFairType, {}, settings::Range{ 0.0f, 1.0f } }.Help("Fair weathers (NAC's clear, light fog and hazy weathers: scattered small cumulus). The clouds' kind: 0 stratus sheets, 0.5 stratocumulus, 1 cumulus (the weather map varies it by about 0.3 around this)."),
			settings::Field{ "CloudFairAltocumulus", "Fair: altocumulus", &Settings::cloudFairAltocumulus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Fair weathers (NAC's clear, light fog and hazy weathers: scattered small cumulus). The share of the sky the altocumulus layer's patches cover at about 4.3 km (photographs, with the cloud bodies)."),
			settings::Field{ "CloudFairCirrus", "Fair: cirrus", &Settings::cloudFairCirrus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Fair weathers (NAC's clear, light fog and hazy weathers: scattered small cumulus). The share of the sky the cirrus layer's patches cover at about 8.5 km (a photograph, with the cloud bodies)."),
			settings::Field{ "CloudFairBase", "Fair: base", &Settings::cloudFairBase, {}, settings::Range{ 0.3f, 6.0f } }.Help("Fair weathers (NAC's clear, light fog and hazy weathers: scattered small cumulus). Kilometres above sea level where the cloud layer starts."),
			settings::Field{ "CloudFairThickness", "Fair: thickness", &Settings::cloudFairThickness, {}, settings::Range{ 0.3f, 8.0f } }.Help("Fair weathers (NAC's clear, light fog and hazy weathers: scattered small cumulus). Kilometres from the layer's base to its top; cumulus reach most of it, stratus stay low."),
			settings::Field{ "CloudFairDensity", "Fair: density", &Settings::cloudFairDensity, {}, settings::Range{ 1.0f, 600.0f } }.Help("Fair weathers (NAC's clear, light fog and hazy weathers: scattered small cumulus). Extinction per kilometre inside a cloud at full density."),
			settings::Field{ "CloudCloudyCoverage", "Cloudy: coverage", &Settings::cloudCloudyCoverage, {}, settings::Range{ 0.0f, 1.0f } }.Help("Cloudy weathers (NAC's cloudy and half clear: cumulus with blue sky between). The share of the sky the clouds cover in this weather (before the global coverage scale)."),
			settings::Field{ "CloudCloudyType", "Cloudy: type", &Settings::cloudCloudyType, {}, settings::Range{ 0.0f, 1.0f } }.Help("Cloudy weathers (NAC's cloudy and half clear: cumulus with blue sky between). The clouds' kind: 0 stratus sheets, 0.5 stratocumulus, 1 cumulus (the weather map varies it by about 0.3 around this)."),
			settings::Field{ "CloudCloudyAltocumulus", "Cloudy: altocumulus", &Settings::cloudCloudyAltocumulus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Cloudy weathers (NAC's cloudy and half clear: cumulus with blue sky between). The share of the sky the altocumulus layer's patches cover at about 4.3 km (photographs, with the cloud bodies)."),
			settings::Field{ "CloudCloudyCirrus", "Cloudy: cirrus", &Settings::cloudCloudyCirrus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Cloudy weathers (NAC's cloudy and half clear: cumulus with blue sky between). The share of the sky the cirrus layer's patches cover at about 8.5 km (a photograph, with the cloud bodies)."),
			settings::Field{ "CloudCloudyBase", "Cloudy: base", &Settings::cloudCloudyBase, {}, settings::Range{ 0.3f, 6.0f } }.Help("Cloudy weathers (NAC's cloudy and half clear: cumulus with blue sky between). Kilometres above sea level where the cloud layer starts."),
			settings::Field{ "CloudCloudyThickness", "Cloudy: thickness", &Settings::cloudCloudyThickness, {}, settings::Range{ 0.3f, 8.0f } }.Help("Cloudy weathers (NAC's cloudy and half clear: cumulus with blue sky between). Kilometres from the layer's base to its top; cumulus reach most of it, stratus stay low."),
			settings::Field{ "CloudCloudyDensity", "Cloudy: density", &Settings::cloudCloudyDensity, {}, settings::Range{ 1.0f, 600.0f } }.Help("Cloudy weathers (NAC's cloudy and half clear: cumulus with blue sky between). Extinction per kilometre inside a cloud at full density."),
			settings::Field{ "CloudVeryCloudyCoverage", "Very cloudy: coverage", &Settings::cloudVeryCloudyCoverage, {}, settings::Range{ 0.0f, 1.0f } }.Help("Very cloudy weathers (NAC's very cloudy and half overcast: mostly covered, a few gaps). The share of the sky the clouds cover in this weather (before the global coverage scale)."),
			settings::Field{ "CloudVeryCloudyType", "Very cloudy: type", &Settings::cloudVeryCloudyType, {}, settings::Range{ 0.0f, 1.0f } }.Help("Very cloudy weathers (NAC's very cloudy and half overcast: mostly covered, a few gaps). The clouds' kind: 0 stratus sheets, 0.5 stratocumulus, 1 cumulus (the weather map varies it by about 0.3 around this)."),
			settings::Field{ "CloudVeryCloudyAltocumulus", "Very cloudy: altocumulus", &Settings::cloudVeryCloudyAltocumulus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Very cloudy weathers (NAC's very cloudy and half overcast: mostly covered, a few gaps). The share of the sky the altocumulus layer's patches cover at about 4.3 km (photographs, with the cloud bodies)."),
			settings::Field{ "CloudVeryCloudyCirrus", "Very cloudy: cirrus", &Settings::cloudVeryCloudyCirrus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Very cloudy weathers (NAC's very cloudy and half overcast: mostly covered, a few gaps). The share of the sky the cirrus layer's patches cover at about 8.5 km (a photograph, with the cloud bodies)."),
			settings::Field{ "CloudVeryCloudyBase", "Very cloudy: base", &Settings::cloudVeryCloudyBase, {}, settings::Range{ 0.3f, 6.0f } }.Help("Very cloudy weathers (NAC's very cloudy and half overcast: mostly covered, a few gaps). Kilometres above sea level where the cloud layer starts."),
			settings::Field{ "CloudVeryCloudyThickness", "Very cloudy: thickness", &Settings::cloudVeryCloudyThickness, {}, settings::Range{ 0.3f, 8.0f } }.Help("Very cloudy weathers (NAC's very cloudy and half overcast: mostly covered, a few gaps). Kilometres from the layer's base to its top; cumulus reach most of it, stratus stay low."),
			settings::Field{ "CloudVeryCloudyDensity", "Very cloudy: density", &Settings::cloudVeryCloudyDensity, {}, settings::Range{ 1.0f, 600.0f } }.Help("Very cloudy weathers (NAC's very cloudy and half overcast: mostly covered, a few gaps). Extinction per kilometre inside a cloud at full density."),
			settings::Field{ "CloudBrightOvercastCoverage", "Bright overcast: coverage", &Settings::cloudBrightOvercastCoverage, {}, settings::Range{ 0.0f, 1.0f } }.Help("Bright overcast weathers (NAC's bright and sunny overcasts: a thinner, brighter deck the sun glows through in places). The share of the sky the clouds cover in this weather (before the global coverage scale)."),
			settings::Field{ "CloudBrightOvercastType", "Bright overcast: type", &Settings::cloudBrightOvercastType, {}, settings::Range{ 0.0f, 1.0f } }.Help("Bright overcast weathers (NAC's bright and sunny overcasts: a thinner, brighter deck the sun glows through in places). The clouds' kind: 0 stratus sheets, 0.5 stratocumulus, 1 cumulus (the weather map varies it by about 0.3 around this)."),
			settings::Field{ "CloudBrightOvercastAltocumulus", "Bright overcast: altocumulus", &Settings::cloudBrightOvercastAltocumulus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Bright overcast weathers (NAC's bright and sunny overcasts: a thinner, brighter deck the sun glows through in places). The share of the sky the altocumulus layer's patches cover at about 4.3 km (photographs, with the cloud bodies)."),
			settings::Field{ "CloudBrightOvercastCirrus", "Bright overcast: cirrus", &Settings::cloudBrightOvercastCirrus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Bright overcast weathers (NAC's bright and sunny overcasts: a thinner, brighter deck the sun glows through in places). The share of the sky the cirrus layer's patches cover at about 8.5 km (a photograph, with the cloud bodies)."),
			settings::Field{ "CloudBrightOvercastBase", "Bright overcast: base", &Settings::cloudBrightOvercastBase, {}, settings::Range{ 0.3f, 6.0f } }.Help("Bright overcast weathers (NAC's bright and sunny overcasts: a thinner, brighter deck the sun glows through in places). Kilometres above sea level where the cloud layer starts."),
			settings::Field{ "CloudBrightOvercastThickness", "Bright overcast: thickness", &Settings::cloudBrightOvercastThickness, {}, settings::Range{ 0.3f, 8.0f } }.Help("Bright overcast weathers (NAC's bright and sunny overcasts: a thinner, brighter deck the sun glows through in places). Kilometres from the layer's base to its top; cumulus reach most of it, stratus stay low."),
			settings::Field{ "CloudBrightOvercastDensity", "Bright overcast: density", &Settings::cloudBrightOvercastDensity, {}, settings::Range{ 1.0f, 600.0f } }.Help("Bright overcast weathers (NAC's bright and sunny overcasts: a thinner, brighter deck the sun glows through in places). Extinction per kilometre inside a cloud at full density."),
			settings::Field{ "CloudOvercastCoverage", "Overcast: coverage", &Settings::cloudOvercastCoverage, {}, settings::Range{ 0.0f, 1.0f } }.Help("Overcast weathers (NAC's overcasts, dark sky and fogs: a grey deck). The share of the sky the clouds cover in this weather (before the global coverage scale)."),
			settings::Field{ "CloudOvercastType", "Overcast: type", &Settings::cloudOvercastType, {}, settings::Range{ 0.0f, 1.0f } }.Help("Overcast weathers (NAC's overcasts, dark sky and fogs: a grey deck). The clouds' kind: 0 stratus sheets, 0.5 stratocumulus, 1 cumulus (the weather map varies it by about 0.3 around this)."),
			settings::Field{ "CloudOvercastAltocumulus", "Overcast: altocumulus", &Settings::cloudOvercastAltocumulus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Overcast weathers (NAC's overcasts, dark sky and fogs: a grey deck). The share of the sky the altocumulus layer's patches cover at about 4.3 km (photographs, with the cloud bodies)."),
			settings::Field{ "CloudOvercastCirrus", "Overcast: cirrus", &Settings::cloudOvercastCirrus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Overcast weathers (NAC's overcasts, dark sky and fogs: a grey deck). The share of the sky the cirrus layer's patches cover at about 8.5 km (a photograph, with the cloud bodies)."),
			settings::Field{ "CloudOvercastBase", "Overcast: base", &Settings::cloudOvercastBase, {}, settings::Range{ 0.3f, 6.0f } }.Help("Overcast weathers (NAC's overcasts, dark sky and fogs: a grey deck). Kilometres above sea level where the cloud layer starts."),
			settings::Field{ "CloudOvercastThickness", "Overcast: thickness", &Settings::cloudOvercastThickness, {}, settings::Range{ 0.3f, 8.0f } }.Help("Overcast weathers (NAC's overcasts, dark sky and fogs: a grey deck). Kilometres from the layer's base to its top; cumulus reach most of it, stratus stay low."),
			settings::Field{ "CloudOvercastDensity", "Overcast: density", &Settings::cloudOvercastDensity, {}, settings::Range{ 1.0f, 600.0f } }.Help("Overcast weathers (NAC's overcasts, dark sky and fogs: a grey deck). Extinction per kilometre inside a cloud at full density."),
			settings::Field{ "CloudDarkOvercastCoverage", "Dark overcast: coverage", &Settings::cloudDarkOvercastCoverage, {}, settings::Range{ 0.0f, 1.0f } }.Help("Dark overcast weathers (NAC's dark overcasts and dark sky, the base game's dark skies: a thick, low, dark deck). The share of the sky the clouds cover in this weather (before the global coverage scale)."),
			settings::Field{ "CloudDarkOvercastType", "Dark overcast: type", &Settings::cloudDarkOvercastType, {}, settings::Range{ 0.0f, 1.0f } }.Help("Dark overcast weathers (NAC's dark overcasts and dark sky, the base game's dark skies: a thick, low, dark deck). The clouds' kind: 0 stratus sheets, 0.5 stratocumulus, 1 cumulus (the weather map varies it by about 0.3 around this)."),
			settings::Field{ "CloudDarkOvercastAltocumulus", "Dark overcast: altocumulus", &Settings::cloudDarkOvercastAltocumulus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Dark overcast weathers (NAC's dark overcasts and dark sky, the base game's dark skies: a thick, low, dark deck). The share of the sky the altocumulus layer's patches cover at about 4.3 km (photographs, with the cloud bodies)."),
			settings::Field{ "CloudDarkOvercastCirrus", "Dark overcast: cirrus", &Settings::cloudDarkOvercastCirrus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Dark overcast weathers (NAC's dark overcasts and dark sky, the base game's dark skies: a thick, low, dark deck). The share of the sky the cirrus layer's patches cover at about 8.5 km (a photograph, with the cloud bodies)."),
			settings::Field{ "CloudDarkOvercastBase", "Dark overcast: base", &Settings::cloudDarkOvercastBase, {}, settings::Range{ 0.3f, 6.0f } }.Help("Dark overcast weathers (NAC's dark overcasts and dark sky, the base game's dark skies: a thick, low, dark deck). Kilometres above sea level where the cloud layer starts."),
			settings::Field{ "CloudDarkOvercastThickness", "Dark overcast: thickness", &Settings::cloudDarkOvercastThickness, {}, settings::Range{ 0.3f, 8.0f } }.Help("Dark overcast weathers (NAC's dark overcasts and dark sky, the base game's dark skies: a thick, low, dark deck). Kilometres from the layer's base to its top; cumulus reach most of it, stratus stay low."),
			settings::Field{ "CloudDarkOvercastDensity", "Dark overcast: density", &Settings::cloudDarkOvercastDensity, {}, settings::Range{ 1.0f, 600.0f } }.Help("Dark overcast weathers (NAC's dark overcasts and dark sky, the base game's dark skies: a thick, low, dark deck). Extinction per kilometre inside a cloud at full density."),
			settings::Field{ "CloudRainCoverage", "Rain: coverage", &Settings::cloudRainCoverage, {}, settings::Range{ 0.0f, 1.0f } }.Help("Rain weathers (rain and thunderstorms: a low, dark deck). The share of the sky the clouds cover in this weather (before the global coverage scale)."),
			settings::Field{ "CloudRainType", "Rain: type", &Settings::cloudRainType, {}, settings::Range{ 0.0f, 1.0f } }.Help("Rain weathers (rain and thunderstorms: a low, dark deck). The clouds' kind: 0 stratus sheets, 0.5 stratocumulus, 1 cumulus (the weather map varies it by about 0.3 around this)."),
			settings::Field{ "CloudRainAltocumulus", "Rain: altocumulus", &Settings::cloudRainAltocumulus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Rain weathers (rain and thunderstorms: a low, dark deck). The share of the sky the altocumulus layer's patches cover at about 4.3 km (photographs, with the cloud bodies)."),
			settings::Field{ "CloudRainCirrus", "Rain: cirrus", &Settings::cloudRainCirrus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Rain weathers (rain and thunderstorms: a low, dark deck). The share of the sky the cirrus layer's patches cover at about 8.5 km (a photograph, with the cloud bodies)."),
			settings::Field{ "CloudRainBase", "Rain: base", &Settings::cloudRainBase, {}, settings::Range{ 0.3f, 6.0f } }.Help("Rain weathers (rain and thunderstorms: a low, dark deck). Kilometres above sea level where the cloud layer starts."),
			settings::Field{ "CloudRainThickness", "Rain: thickness", &Settings::cloudRainThickness, {}, settings::Range{ 0.3f, 8.0f } }.Help("Rain weathers (rain and thunderstorms: a low, dark deck). Kilometres from the layer's base to its top; cumulus reach most of it, stratus stay low."),
			settings::Field{ "CloudRainDensity", "Rain: density", &Settings::cloudRainDensity, {}, settings::Range{ 1.0f, 600.0f } }.Help("Rain weathers (rain and thunderstorms: a low, dark deck). Extinction per kilometre inside a cloud at full density."),
			settings::Field{ "CloudSnowCoverage", "Snow: coverage", &Settings::cloudSnowCoverage, {}, settings::Range{ 0.0f, 1.0f } }.Help("Snow weathers (snow: a low, pale deck). The share of the sky the clouds cover in this weather (before the global coverage scale)."),
			settings::Field{ "CloudSnowType", "Snow: type", &Settings::cloudSnowType, {}, settings::Range{ 0.0f, 1.0f } }.Help("Snow weathers (snow: a low, pale deck). The clouds' kind: 0 stratus sheets, 0.5 stratocumulus, 1 cumulus (the weather map varies it by about 0.3 around this)."),
			settings::Field{ "CloudSnowAltocumulus", "Snow: altocumulus", &Settings::cloudSnowAltocumulus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Snow weathers (snow: a low, pale deck). The share of the sky the altocumulus layer's patches cover at about 4.3 km (photographs, with the cloud bodies)."),
			settings::Field{ "CloudSnowCirrus", "Snow: cirrus", &Settings::cloudSnowCirrus, {}, settings::Range{ 0.0f, 1.0f } }.Help("Snow weathers (snow: a low, pale deck). The share of the sky the cirrus layer's patches cover at about 8.5 km (a photograph, with the cloud bodies)."),
			settings::Field{ "CloudSnowBase", "Snow: base", &Settings::cloudSnowBase, {}, settings::Range{ 0.3f, 6.0f } }.Help("Snow weathers (snow: a low, pale deck). Kilometres above sea level where the cloud layer starts."),
			settings::Field{ "CloudSnowThickness", "Snow: thickness", &Settings::cloudSnowThickness, {}, settings::Range{ 0.3f, 8.0f } }.Help("Snow weathers (snow: a low, pale deck). Kilometres from the layer's base to its top; cumulus reach most of it, stratus stay low."),
			settings::Field{ "CloudSnowDensity", "Snow: density", &Settings::cloudSnowDensity, {}, settings::Range{ 1.0f, 600.0f } }.Help("Snow weathers (snow: a low, pale deck). Extinction per kilometre inside a cloud at full density."),
			settings::Field{ "CloudPrecipitation", "Clouds in rain and snow", &Settings::cloudPrecipitation }.Help("Rain and snow weathers draw the volumetric clouds (their classes' decks) in place of their 2D layers; off keeps the 2D layers there. Radiation storms always keep theirs."),
			settings::Field{ "CloudShapeSize", "Cloud shape size", &Settings::cloudShapeSize, {}, settings::Range{ 1.0f, 40.0f } }.Help("Kilometres per tile of the shape noise."),
			settings::Field{ "CloudDetailSize", "Cloud detail size", &Settings::cloudDetailSize, {}, settings::Range{ 0.1f, 4.0f } }.Help("Kilometres per tile of the edge noise."),
			settings::Field{ "CloudDetail", "Cloud edge erosion", &Settings::cloudDetail, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much the edge noise eats into the clouds."),
			settings::Field{ "CloudSteps", "Cloud ray-march steps", &Settings::cloudSteps, {}, settings::Range{ 16u, 256u } }.Help("Primary steps through the cloud layer along the horizon; steep rays, which cross it in a few kilometres, take down to half."),
			settings::Field{ "CloudAmbient", "Cloud sky light", &Settings::cloudAmbient, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the sky's light on the clouds."),
			settings::Field{ "CloudMultipleScattering", "Cloud multiple scattering", &Settings::cloudMultipleScattering, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the light scattered many times inside the clouds: brighter, softer cloud bodies."),
			settings::Field{ "CloudNoiseBlur", "Cloud noise blur", &Settings::cloudNoiseBlur, {}, settings::Range{ 0.25f, 16.0f } }.Help("Width the cloud noise is filtered over, in pixels: higher is softer and steadier, lower is sharper and noisier."),
			settings::Field{ "CloudLayerPull", "Follow the game's clouds", &Settings::cloudLayerPull, {}, settings::Range{ 0.0f, 1.0f } }.Help("How far the coverage follows the share of sky the weather's own 2D cloud layers cover (needs Cloud Shadows; only while the 2D layers stay)."),
			settings::Field{ "CloudDistance", "Cloud distance", &Settings::cloudDistance, {}, settings::Range{ 10.0f, 200.0f } }.Help("Kilometres to the farthest traced cloud; they fade out before it."),
			settings::Field{ "CloudBodies", "Cloud bodies", &Settings::cloudBodies, {}, settings::Range{ 0.0f, 1.0f } }.Help("Distinct clouds of varied size in groups, with clear sky between, flat bases and domed tops (1); 0 keeps the smooth coverage field."),
			settings::Field{ "CloudBodyFill", "Cloud body fill", &Settings::cloudBodyFill, {}, settings::Range{ 0.2f, 0.8f } }.Help("How solid the clouds are inside: lower leaves more of the shape noise's billows and gaps, higher rounder, smoother clouds."),
			settings::Field{ "CloudBodyTop", "Cloud body height", &Settings::cloudBodyTop, {}, settings::Range{ 0.3f, 1.5f } }.Help("Scale of the cloud tops."),
			settings::Field{ "CloudFragments", "Cloud fragments", &Settings::cloudFragments, {}, settings::Range{ 0.0f, 2.0f } }.Help("The small broken clouds between the cloud bodies (cumulus humilis and fractus), from the shape noise at low coverage; 0 leaves clear sky between the bodies."),
			settings::Field{ "CloudTypeProfiles", "Cloud type profiles", &Settings::cloudTypeProfiles, {}, settings::Range{ 0.0f, 1.0f } }.Help("Each cloud type's own vertical profile and shaping (flat-topped stratocumulus, smooth stratus sheets); 0 keeps the cumulus and stratocumulus profiles alone."),
			settings::Field{ "CloudMidTexture", "Altocumulus photograph", &Settings::cloudMidTexture, {}, settings::Range{ 0u, 3u } }.Help("Which photograph the altocumulus layer takes: 0 Andes, 1 soft rows, 2 sheet, 3 thin."),
			settings::Field{ "CloudHighShading", "High cloud photo shading", &Settings::cloudHighShading, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much of the photographs' own light and shade the high layers keep over the game's lighting."),
			settings::Field{ "CloudAccumulation", "Cloud temporal accumulation", &Settings::cloudAccumulation, {}, settings::Range{ 0.0f, 0.95f } }.Help("How much of the previous frames each traced texel keeps: higher averages away more of the march's noise (grain), too high smears moving clouds."),
			settings::Field{ "CloudCurl", "Cloud edge swirl", &Settings::cloudCurl, {}, settings::Range{ 0.0f, 0.5f } }.Help("Kilometres the edge noise is swirled by (strongest at the base): breaks straight edges and adds turbulence; 0 leaves it off."),
			settings::Field{ "CloudPenetration", "Cloud light penetration", &Settings::cloudPenetration, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much sunlight reaches deep into the clouds through forward scattering (the light falls off four times slower for this share): lit, luminous clouds and glowing edges against the sun; 0 leaves the plain falloff."),
			settings::Field{ "CloudSkyOcclusion", "Cloud sky occlusion", &Settings::cloudSkyOcclusion, {}, settings::Range{ 0.0f, 3.0f } }.Help("How much the cloud above a point dims the sky light reaching it: bright tops, darker bases and cores; 0 dims it by height only."),
			settings::Field{ "CloudGroundBounce", "Cloud ground light", &Settings::cloudGroundBounce, {}, settings::Range{ 0.0f, 0.5f } }.Help("The sunlit ground's reflection lighting the cloud bases from below (its albedo); 0 leaves it out."),
			settings::Field{ "CloudMultipleFalloff", "Cloud light falloff", &Settings::cloudMultipleFalloff, {}, settings::Range{ 0.5f, 3.0f } }.Help("How fast the light diffused through a cloud falls off with depth: higher keeps the lit side bright and the shadowed side dark; 1 is two-stream diffusion."),
			settings::Field{ "CloudPowder", "Cloud powder", &Settings::cloudPowder, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much dimmer the diffused light is right at a lit surface than a little inside it (HZD's powdered sugar look): rounded lobes with darker rims and brighter folds; 0 leaves it out."),
			settings::Field{ "CloudLightErosion", "Cloud light sample erosion", &Settings::cloudLightErosion, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much the light sees the cloud that is drawn: the cheap density samples toward the light and the sky take the edge noise's mean erosion, and the light samples within a lobe's size take the edge noise itself, so the lobes shade one another. Without it the light sees a fatter, smooth cloud whose outer shell shadows the lit faces too, and the clouds turn one even grey; 0 leaves it off."),
			settings::Field{ "CloudLightSamples", "Cloud light samples", &Settings::cloudLightSamples, {}, settings::Range{ 3u, 12u } }.Help("Density samples toward the light at each step, at doubling distances: more reach farther or, with a shorter first step, resolve smaller lobes."),
			settings::Field{ "CloudLightStep", "Cloud light first step", &Settings::cloudLightStep, {}, settings::Range{ 0.01f, 0.2f } }.Help("Kilometres to the first density sample toward the light; the others double it."),
			settings::Field{ "CloudSkyDirection", "Cloud sky light direction", &Settings::cloudSkyDirection, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much the sky light follows the part of the sky a cloud's visible face looks at (it faces back toward you on average): clouds toward a low sun take the bluer sky behind you in their shadows, clouds with the sun behind you the bright sky around it; 0 takes the whole sky's mean."),
			settings::Field{ "CloudDeepTint", "Cloud deep light colour", &Settings::cloudDeepTint, {}, settings::Range{ 0.0f, 1.0f } }.Help("How far the light diffused deep inside a cloud takes the colour of the sky light around it instead of the sun's: thick decks and the bases of large clouds go the grey of an overcast instead of the sun's warmth. 0 keeps the sun's colour throughout."),
			settings::Field{ "CloudEdgeSharpness", "Cloud edge sharpness", &Settings::cloudEdgeSharpness, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much narrower the clouds' edges are, from clear to opaque (up to a tenth of the noise's ramp): crisper outlines and lobes; less toward the base, whose wisps stay soft. 0 leaves the noise's ramp."),
			settings::Field{ "CloudDebugView", "Cloud debug view", &Settings::cloudDebugView, {}, settings::Range{ 0u, 4u } }.Help("Development aid: 1 the optical depth toward the light (red within 2, green within 10, blue within 50), 2 the light alone, 3 the sky light alone, 4 the opacity alone (an even grey cloud: the outline's sharpness); 0 off."),
			settings::Field{ "CloudDetailFine", "Cloud fine detail", &Settings::cloudDetailFine, {}, settings::Range{ 0.0f, 1.0f } }.Help("A finer octave of the edge noise (a third of its tile) mixed into the erosion: texture within the lobes; it fades out with distance. 0 leaves it out."),
			settings::Field{ "CloudForwardScattering", "Cloud forward glow", &Settings::cloudForwardScattering, {}, settings::Range{ 0.0f, 0.8f } }.Help("How much the light diffused through a cloud keeps going forward: clouds between you and the sun glow, their thin edges most (the silver lining); 0 scatters it evenly."),
			settings::Field{ "CloudForwardFade", "Cloud forward glow depth", &Settings::cloudForwardFade, {}, settings::Range{ 0.0f, 64.0f } }.Help("Optical depth over which the forward glow fades into the cloud: small keeps it to the thin edges against the sun (a silver lining), 0 lets it grow with depth instead (whole clouds glow against the sun)."),
			settings::Field{ "CloudResolution", "Cloud resolution", &Settings::cloudResolution, {}, settings::Range{ 0u, 1u } }.Help("0: the clouds accumulate at half the screen's resolution (traced at a quarter); 1: at the full resolution (traced at half), sharper and about four times the trace's cost."),
			settings::Field{ "CloudJitter", "Cloud sample pattern", &Settings::cloudJitter, {}, settings::Range{ 0u, 1u } }.Help("The march's per-pixel start offsets: 0 white noise each frame, 1 each pixel's own random start stepped by the golden ratio each frame (evener over the frames the history averages, averages away faster)."),
			settings::Field{ "CloudFreeze", "Freeze the clouds", &Settings::cloudFreeze }.Help("Development aid: the clouds stop drifting with the wind and stay the same between captures."),
			settings::Field{ "CloudReplaceLayers", "Replace the 2D clouds", &Settings::cloudReplaceLayers }.Help("Where the volumetric clouds draw, the weather's 2D cloud layers fade out and the surfaces take the volumetric clouds' shadows (through Cloud Shadows)."),
			settings::Field{ "FixCloudOcclusion", "Fix: clouds hide the sun once", &Settings::fixCloudOcclusion }.Help("Review toggle (W0.3, item 1): the sun, moon and stars behind a volumetric cloud are dimmed by its opacity once. Off, the sky dims them by the opacity and the cloud's composite again by its transmittance: a cloud of opacity 0.5 leaves a quarter of them."),
			settings::Field{ "FixCelestialBodies", "Fix: the sky draws the sun and moon", &Settings::fixCelestialBodies }.Help("Review toggle (W0.3, item 3d): the sky shader draws the sun as a limb-darkened disc lit by the measured sunlight and relights the moon's phase texture by the moonlight, both through the atmosphere's transmittance, the sky's fog and the volumetric clouds; neither is drawn into the reflection cube. Off, both keep the weather's billboard textures and their painted glow."),
			settings::Field{ "FixTwilightLift", "Fix: the sky's sun stays with the disc", &Settings::fixTwilightLift }.Help("Review toggle (W0.3, item 3a): the sky's sun (the sky's glow and the light the atmosphere and the fog are lit by) is never raised above the disc while the disc is up, nor above the horizon while it is down. Off, a climate whose sunrise or sunset window is shorter than about 1.3 hours raises the sky's sun up to a few degrees above the disc just after sunrise and before sunset. With four-hour windows (NAC's climate) both settings look the same."),
			settings::Field{ "FixSkyFogLoop", "Fix: the sky's fog does not light itself", &Settings::fixSkyFogLoop }.Help("Review toggle (W0.3, item 5): the fog in front of the sky takes the clear sky behind it as its ambient. The sky-fog cube it read holds the sky as drawn, this fog included, so the fog lit itself from the last frames: its sunlit glow came back over and over (brighter toward the sun), the sky behind it lost the fog's absorption on every pass (darker away from it), and the horizon lagged behind changes. On a clear day the horizon changes by up to about 7 percent. Surfaces' fog still fades into the sky as drawn."),
			settings::Field{ "FixFogBaseCap", "Fix: no denser fog under its base", &Settings::fixFogBaseCap }.Help("Review toggle (W0.3, item 6): under the weather's or the cell's fog height (its height mid) the fog stays as dense as at it, as the stock height factor stays between the high density scale and 1. Off, the density keeps growing downward, up to 64 times: in NAC's misty weathers (height mid 600, high density scale 0.25) about twice as dense at sea level, and much denser on the floor of a cell whose fog height lies far above it."),
			settings::Field{ "FixCloudJitter", "Fix: unjittered cloud rays", &Settings::fixCloudJitter }.Help("Review toggle (W0.3, item 2): the cloud trace's rays leave out the anti-aliasing's sub-pixel jitter, which the history's reprojection does not undo. The composite and the sky's mask then look the history up at their direction's unjittered position, so the anti-aliasing still gets the jitter it expects. Off, the history resamples each frame at another jitter offset, which softens the clouds; on, they are sharper, and the trace's noise and its 2x2 refresh pattern show a little more at their edges."),
			settings::Field{ "FixCloudCellSize", "Fix: cloud sizes blend between cells", &Settings::fixCloudCellSize }.Help("Review toggle (W0, cloud shapes): a cloud's size, which sets how deep its body is and how it is shaped, is averaged over the weather map's overlapping cells, weighted by their strength, instead of taken from the strongest cell alone. Off, the size jumps where two cells' strengths cross, which can step a cloud that spans both into blocks with straight sides (seen with per-weather limits on the largest clouds); with the default coverage only some outlines change. The weather map is rebuilt when this changes."),
			settings::Field{ "FixCloudPillars", "Fix: small clouds stay low", &Settings::fixCloudPillars }.Help("Review toggle (W0, cloud shapes): small and weak clouds stay low, as small fair-weather cumulus are wider than tall. The loose fragments stay in the layer's lowest 40 percent, the smallest cells keep half their body's depth and the weakest, which a low coverage shrinks to a narrow core, 35 percent of it. Off, the fragments spread over the cloud type's whole height: seen from the side, a spray of them rises above the cumulus tops, and in clear weather they can stack into a column."),
			settings::Field{ "SkyViewSteps", "Sky-view steps", &Settings::skyViewSteps, {}, settings::Range{ 8u, 64u } }.Help("Ray-march steps of the per-frame sky-view LUT.") }
	};
}
