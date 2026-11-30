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
		// Atmosphere.
		float haze = 1.0f;
		bool weatherHaze = true;
		float ozone = 1.0f;
		float groundAlbedo = 0.3f;
		float multipleScattering = 1.0f;
		// Night.
		float moonBrightness = 1.0f;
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
		float cloudCoverage = 1.0f;     // scale of the weather's coverage
		float cloudDensity = 90.0f;     // extinction per km at full density
		float cloudBase = 1.5f;         // km above sea level
		float cloudThickness = 2.5f;    // km
		float cloudShapeSize = 9.0f;    // km per shape noise tile
		float cloudDetailSize = 2.4f;   // km per detail noise tile
		float cloudDetail = 0.9f;       // edge erosion
		std::uint32_t cloudSteps = 64;  // primary ray-march steps
		float cloudAmbient = 1.0f;
		float cloudMultipleScattering = 6.0f;  // scale of the multiply scattered light inside the cloud
		float cloudNoiseBlur = 1.0f;           // scale of the noise filter's footprint (1: one pixel)
		float cloudEdgeSharpness = 0.6f;       // exponent on the eroded density (1 off, lower is crisper)
		std::uint32_t cloudLightingModel = 2;  // 0 isotropic diffusion, 1 octaves and powder, 2 Nubis profile field
		float cloudAmbientFloor = 0.3f;        // model 2: the sky light's share in the cloud's core
		float cloudScatterFloor = 0.3f;        // model 2: the multiple scattering's share at the cloud's surface
		float cloudScatterExtinction = 0.25f;  // model 2: the multiple scattering's extinction toward the light
		float cloudScatterGlow = 0.05f;        // model 2: the same inside the cloud toward the sun (the inner glow)
		float cloudShafts = 2.0f;              // crepuscular rays over the sky
		float cloudShaftDistance = 30.0f;      // km the rays' march reaches
		float cloudPowder = 0.5f;              // dark edges facing away from the sun (lighting model 1)
		std::uint32_t cloudDebugView = 0;      // development: 1 single, 2 multiple, 3 sky light, 4 light depth, 5 profile, 6 shafts
		float cloudLayerPull = 0.25f;          // pull of the game's 2D layer coverage
		float cloudDistance = 60.0f;           // km
		bool cloudReplaceLayers = true;        // the volumetric clouds replace the weather's 2D layers and their shadows
		bool cloudFreeze = false;              // development: the clouds hold still (the same clouds in every capture)
		bool cloudFullResolution = true;       // history at the screen's resolution (16 frames) or half (4 frames)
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
			settings::Field{ "Haze", "Haze", &Settings::haze, {}, settings::Range{ 0.1f, 10.0f } }.Help("Aerosol density multiplier: whiter, brighter skies and redder sunsets."),
			settings::Field{ "WeatherHaze", "Haze from weather", &Settings::weatherHaze }.Help("Scales the aerosol density by the weather's fog distance."),
			settings::Field{ "Ozone", "Ozone", &Settings::ozone, {}, settings::Range{ 0.0f, 3.0f } }.Help("Ozone absorption scale; it keeps the twilight sky blue."),
			settings::Field{ "GroundAlbedo", "Ground albedo", &Settings::groundAlbedo, {}, settings::Range{ 0.0f, 1.0f } }.Help("Ground reflectance in the multiple scattering."),
			settings::Field{ "MultipleScattering", "Multiple scattering", &Settings::multipleScattering, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the higher scattering orders."),
			settings::Field{ "MoonBrightness", "Moon sky brightness", &Settings::moonBrightness, {}, settings::Range{ 0.0f, 10.0f } }.Help("Scale of the moonlit sky against the game's moonlight."),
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
			settings::Field{ "CloudShadows", "Cloud shadows in the air", &Settings::cloudShadows }.Help("The clouds shadow the volumetric fog and the distant haze: crepuscular rays through cloud gaps (needs Cloud Shadows)."),
			settings::Field{ "CloudShadowStrength", "Cloud shadow strength", &Settings::cloudShadowStrength, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much of the clouds' opacity shadows the air."),
			settings::Field{ "VolumetricInteriors", "Interior fog", &Settings::volumetricInteriors }.Help("Interiors get the volumetric fog from their lighting's fog, lit by local lights."),
			settings::Field{ "InteriorFogDensity", "Interior fog density", &Settings::interiorFogDensity, {}, settings::Range{ 0.0f, 8.0f } }.Help("Scale of the interior fog's density."),
			settings::Field{ "VolumetricClouds", "Volumetric clouds", &Settings::volumetricClouds }.Help("Ray-marched 3D clouds over the sky, their coverage and type following the weather (clear, fair and cloudy weathers; rain, snow, fog and radiation keep their 2D clouds)."),
			settings::Field{ "CloudCoverage", "Cloud coverage", &Settings::cloudCoverage, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the weather's cloud coverage."),
			settings::Field{ "CloudDensity", "Cloud density", &Settings::cloudDensity, {}, settings::Range{ 1.0f, 200.0f } }.Help("Extinction per kilometre inside a cloud."),
			settings::Field{ "CloudBase", "Cloud base", &Settings::cloudBase, {}, settings::Range{ 0.3f, 6.0f } }.Help("Kilometres above sea level where the cloud layer starts."),
			settings::Field{ "CloudThickness", "Cloud layer thickness", &Settings::cloudThickness, {}, settings::Range{ 0.3f, 8.0f } }.Help("Kilometres from the layer's base to its top; cumulus reach most of it, stratus stay low."),
			settings::Field{ "CloudShapeSize", "Cloud shape size", &Settings::cloudShapeSize, {}, settings::Range{ 1.0f, 40.0f } }.Help("Kilometres per tile of the shape noise."),
			settings::Field{ "CloudDetailSize", "Cloud detail size", &Settings::cloudDetailSize, {}, settings::Range{ 0.1f, 4.0f } }.Help("Kilometres per tile of the edge noise."),
			settings::Field{ "CloudDetail", "Cloud edge erosion", &Settings::cloudDetail, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much the edge noise eats into the clouds."),
			settings::Field{ "CloudSteps", "Cloud ray-march steps", &Settings::cloudSteps, {}, settings::Range{ 16u, 256u } }.Help("Primary steps through the cloud layer along the horizon; steep rays, which cross it in a few kilometres, take down to half."),
			settings::Field{ "CloudAmbient", "Cloud sky light", &Settings::cloudAmbient, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the sky's light on the clouds."),
			settings::Field{ "CloudMultipleScattering", "Cloud multiple scattering", &Settings::cloudMultipleScattering, {}, settings::Range{ 0.0f, 4.0f } }.Help("Scale of the light scattered many times inside the clouds: brighter, softer cloud bodies."),
			settings::Field{ "CloudNoiseBlur", "Cloud noise blur", &Settings::cloudNoiseBlur, {}, settings::Range{ 0.25f, 16.0f } }.Help("Width the cloud noise is filtered over, in pixels: higher is softer and steadier, lower is sharper and noisier."),
			settings::Field{ "CloudEdgeSharpness", "Cloud edge sharpening", &Settings::cloudEdgeSharpness, {}, settings::Range{ 0.2f, 1.0f } }.Help("Exponent on the clouds' eroded density: 1 leaves it, lower values fill thin margins so the outlines read crisper."),
			settings::Field{ "CloudLightingModel", "Cloud lighting model", &Settings::cloudLightingModel, {}, settings::Range{ 0u, 2u } }.Help("0 isotropic diffusion; 1 scattering octaves with dark edges; 2 a probability field over the cloud's profile (Nubis)."),
			settings::Field{ "CloudAmbientFloor", "Cloud core sky light", &Settings::cloudAmbientFloor, {}, settings::Range{ 0.0f, 1.0f } }.Help("Share of the sky's light that still reaches a cloud's core (lighting model 2)."),
			settings::Field{ "CloudScatterFloor", "Cloud surface scattering", &Settings::cloudScatterFloor, {}, settings::Range{ 0.0f, 1.0f } }.Help("Share of the multiply scattered light at a cloud's surface (lighting model 2): lower darkens the edges."),
			settings::Field{ "CloudScatterExtinction", "Cloud scattering extinction", &Settings::cloudScatterExtinction, {}, settings::Range{ 0.01f, 1.0f } }.Help("How fast the multiply scattered light fades through the cloud (lighting model 2)."),
			settings::Field{ "CloudScatterGlow", "Cloud inner glow", &Settings::cloudScatterGlow, {}, settings::Range{ 0.005f, 1.0f } }.Help("The same inside the cloud toward the sun; lower glows brighter (lighting model 2)."),
			settings::Field{ "CloudShafts", "Crepuscular rays in the sky", &Settings::cloudShafts, {}, settings::Range{ 0.0f, 3.0f } }.Help("Strength of the sun's shafts through cloud gaps against the sky (needs the cloud shadows in the air)."),
			settings::Field{ "CloudShaftDistance", "Crepuscular ray reach", &Settings::cloudShaftDistance, {}, settings::Range{ 5.0f, 60.0f } }.Help("Kilometres along the view over which the shafts are traced."),
			settings::Field{ "CloudPowder", "Cloud dark edges", &Settings::cloudPowder, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much the cloud edges facing away from the sun darken (lighting model 1)."),
			settings::Field{ "CloudDebugView", "Cloud debug view", &Settings::cloudDebugView, {}, settings::Range{ 0u, 6u } }.Help("Development: 1 single scattering, 2 multiple scattering, 3 sky light, 4 light depth, 5 profile, 6 the crepuscular rays (red their share; blue no shadow map, green the sun too low)."),
			settings::Field{ "CloudLayerPull", "Follow the game's clouds", &Settings::cloudLayerPull, {}, settings::Range{ 0.0f, 1.0f } }.Help("How far the coverage follows the share of sky the weather's own 2D cloud layers cover (needs Cloud Shadows; only while the 2D layers stay)."),
			settings::Field{ "CloudDistance", "Cloud distance", &Settings::cloudDistance, {}, settings::Range{ 10.0f, 200.0f } }.Help("Kilometres to the farthest traced cloud; they fade out before it."),
			settings::Field{ "CloudFullResolution", "Full-resolution clouds", &Settings::cloudFullResolution }.Help("Builds the clouds up at the screen's resolution over 16 frames (sharp; about 100 MB more video memory at 4K); off builds them at half resolution over 4 frames."),
			settings::Field{ "CloudFreeze", "Freeze the clouds", &Settings::cloudFreeze }.Help("Development aid: the clouds stop drifting with the wind and stay the same between captures."),
			settings::Field{ "CloudReplaceLayers", "Replace the 2D clouds", &Settings::cloudReplaceLayers }.Help("Where the volumetric clouds draw, the weather's 2D cloud layers fade out and the surfaces take the volumetric clouds' shadows (through Cloud Shadows)."),
			settings::Field{ "SkyViewSteps", "Sky-view steps", &Settings::skyViewSteps, {}, settings::Range{ 8u, 64u } }.Help("Ray-march steps of the per-frame sky-view LUT.") }
	};
}
