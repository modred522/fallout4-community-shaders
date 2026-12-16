#pragma once

#include "Settings/SettingsSchema.h"

#include <array>
#include <string_view>

namespace cs::features::wetness
{
	struct Settings
	{
		// Stage B1: GPU Instanced physical rain streaks (Easy Rain 5.6 focus/outfocus sprites + 3D glimmer + refractive
		// backlighting + physical Atmosphere/Lightning/LightLimitFix lighting + kRainOcclusion culling).
		// Signed off default-on 2026-12-14 (w6_b1_rain_streaks); suppresses stock ENVCUBE_RAIN (ENVCUBE_SNOW untouched).
		bool rainStreaks = true;
		float rainDensity = 1.0f;        // art multiplier on GPU instance count (weather variable)
		float rainOpacity = 1.0f;        // art multiplier on rain streak alpha (weather variable)
		float rainDropSize = 1.0f;       // multiplier on raindrop thickness & motion streak length
		float rainFocusDistance = 2.6f;  // meters: Easy Rain fakeDoFDistance (out-of-focus bokeh near -> sharp focus far)
		float rainBacklight = 1.0f;      // Easy Rain MF_EasyRain_Backlighting refractive SceneColor transmission scale
		float rainGlimmer = 1.0f;        // Easy Rain MF_EasyRain_Glimmer 3D crystalline water glint scale
		float rainGustBreakup = 0.45f;   // Easy Rain gustBreakupAmount scrolling 3D density wave modulation (weather variable)

		// Stage B2: GPU-instanced Easy Rain ground/roof/water impact splashes (Splashes_Large 4x2xRGB flipbook +
		// Splashes_Small bouncing micro-droplets, world-locked SceneDepth+GBufferNormal surface placement, kRainOcclusion
		// roof culling, PostDeferredPrePass 0x80 stencil character exclusion, reusing Stage B1 SceneBacklight & physical
		// lighting). Signed off default-on 2026-12-15 (w6_b2_rain_splashes).
		bool rainSplashes = true;
		float splashDensity = 1.0f;  // art multiplier on active world-locked impact splash rate (weather variable)
		float splashOpacity = 1.0f;  // art multiplier on splash optical visibility (weather variable)
		float splashScale = 1.0f;    // multiplier on crown & micro-droplet splash physical size

		// Stage B3: Distant wind-driven volumetric rain curtains (Easy Rain 5.6 M_niagara_curtains + MF_WF_RainCurtains +
		// MF_WF_MistLayers: 3-layer 128^3 3D volume noise + T_softCloud_01_Mask across 2 world-locked toroidal shells,
		// unified Atmosphere/Lightning lighting + Aerial/SkyFogTo haze integration + kRainOcclusion shelter culling).
		// Signed off default-on 2026-12-15 (w6_b3_rain_curtains).
		bool rainCurtains = true;
		float curtainDensity = 1.0f;  // art multiplier on distant rain curtain sheet count (weather variable)
		float curtainOpacity = 1.0f;  // art multiplier on distant rain curtain visibility (weather variable)
		float curtainSpeed = 1.0f;    // multiplier on rain curtain falling & wind-sweeping drift speed
		float curtainScale = 1.0f;    // multiplier on 3D rain curtain volume pattern scale

		// Stage C1: Physically based deferred surface wetness layer (Lagarde 2012/2013 linear-roughness porosity darkening +
		// dielectric water-film smoothing + Fresnel n=1.333 GGX live sky/environment reflection + 5-tap IGN-rotated soft
		// kRainOcclusion roof shelter transition, driven by W6.2 WeatherWetnessState ODE; characters/skin/eyes/1st-person
		// excluded for dedicated tuning; suppresses stock DFPrepass unoccluded wetness when enabled).
		// Signed off default-on 2026-12-15 (w6_c1_surface_wetness).
		bool surfaceWetness = true;
		float wetnessStrength = 1.0f;    // overall multiplier on surface wetness optical intensity (weather variable)
		float wetnessDarkening = 1.0f;   // multiplier on porous surface albedo darkening (asphalt/stone/wood/dirt)
		float wetnessGlossiness = 1.0f;  // multiplier on wet water-film smoothness & grazing Fresnel sheen
		float wetnessPorosity = 1.0f;    // controls how strongly dry roughness gates porous darkening (stone vs metal)

		// Stage C2: Standing horizontal puddles, mirror reflections (GGX DynamicCubemaps + HDR ISSSLR), Easy Rain 4-layer
		// concentric raindrop ripples (MF_EasyRain_ripplesRain) & wind-driven puddle ripples (MF_EasyRain_ripplesWind),
		// driven by W6.2 puddleWetness & rainRippleRate ODE and all-weather ZenithOcclusion shelter masking.
		// Signed off default-on 2026-12-16 (w6_c2_puddles_ripples).
		bool puddles = true;
		float puddleCoverage = 1.0f;     // multiplier on horizontal standing puddle coverage (weather variable)
		float puddleScale = 1.0f;        // multiplier on macro puddle pool size (T_GlobalPuddleMask_01)
		float puddleRainRipples = 1.0f;  // Easy Rain 4-layer concentric raindrop ripple normal intensity
		float puddleWindRipples = 1.0f;  // Easy Rain dual-panning wind ripple normal intensity
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "RainStreaks", "GPU Instanced Rain Streaks", &Settings::rainStreaks }.Help("Replaces stock rain sheets with a GPU-instanced dual-shell 3D rain field using Easy Rain focus/out-of-focus sprites, 3D glimmer, refractive backlighting, real wind slant, kRainOcclusion roof culling, and Atmosphere/Lightning/LightLimitFix lighting (snow is untouched)."),
			settings::Field{ "RainDensity", "Rain density", &Settings::rainDensity, settings::Range{ 0.0f, 3.0f }, settings::Range{ 0.1f, 2.0f } }.Help("Multiplier on the active GPU rain streak count (scales continuously with weather rain intensity; weather variable)."),
			settings::Field{ "RainOpacity", "Rain visibility", &Settings::rainOpacity, settings::Range{ 0.0f, 2.5f }, settings::Range{ 0.1f, 2.0f } }.Help("Overall optical visibility of falling rain streaks (weather variable)."),
			settings::Field{ "RainDropSize", "Raindrop size", &Settings::rainDropSize, settings::Range{ 0.4f, 2.5f }, settings::Range{ 0.5f, 2.0f } }.Help("Multiplier on raindrop cross-section width and shutter streak length."),
			settings::Field{ "RainFocusDistance", "Near bokeh distance", &Settings::rainFocusDistance, settings::Range{ 0.5f, 8.0f }, settings::Range{ 1.0f, 5.0f } }.Help("Distance in metres where close raindrops smoothly transition from out-of-focus bokeh streaks to sharp focused streaks (Easy Rain fakeDoFDistance)."),
			settings::Field{ "RainBacklight", "Refractive backlighting", &Settings::rainBacklight, settings::Range{ 0.0f, 2.5f }, settings::Range{ 0.0f, 2.0f } }.Help("Strength of blurred background scene refraction through falling water streaks and impact splashes (Easy Rain MF_EasyRain_Backlighting)."),
			settings::Field{ "RainGlimmer", "Water glimmer", &Settings::rainGlimmer, settings::Range{ 0.0f, 2.5f }, settings::Range{ 0.0f, 2.0f } }.Help("Strength of 3D volumetric crystalline sparkle highlights on illuminated raindrops and splashes (Easy Rain MF_EasyRain_Glimmer, weighted by physical local irradiance)."),
			settings::Field{ "RainGustBreakup", "Wind gust sheets", &Settings::rainGustBreakup, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("How strongly 3D scrolling wind waves modulate raindrop sheets and splash gusts so downpours sweep across the scene instead of looking uniform (weather variable)."),
			settings::Field{ "RainSplashes", "Ground & Roof Splashes", &Settings::rainSplashes }.Help("Adds world-locked GPU-instanced Easy Rain ground, roof, prop and water impact splashes (4x2xRGB animated splash crowns + ballistic micro-droplets) culled cleanly under roofs and overhangs via kRainOcclusion."),
			settings::Field{ "SplashDensity", "Splash density", &Settings::splashDensity, settings::Range{ 0.0f, 3.0f }, settings::Range{ 0.1f, 2.0f } }.Help("Multiplier on world-locked impact splash spawn rate across exposed ground, roofs and water (scales continuously with rain intensity; weather variable)."),
			settings::Field{ "SplashOpacity", "Splash visibility", &Settings::splashOpacity, settings::Range{ 0.0f, 2.5f }, settings::Range{ 0.1f, 2.0f } }.Help("Overall optical visibility of impact splash crowns and bouncing micro-droplets (weather variable)."),
			settings::Field{ "SplashScale", "Splash size", &Settings::splashScale, settings::Range{ 0.4f, 2.5f }, settings::Range{ 0.5f, 2.0f } }.Help("Multiplier on physical splash crown height and bouncing micro-droplet size."),
			settings::Field{ "RainCurtains", "Distant Rain Curtains", &Settings::rainCurtains }.Help("Adds wind-driven mid and distant volumetric rain curtains (Easy Rain 3-layer 128^3 3D mist noise + soft cloud mask) lit physically by Atmosphere, sun/moon scattering, W6.1 storm lightning and Aerial/SkyFogTo haze."),
			settings::Field{ "CurtainDensity", "Curtain density", &Settings::curtainDensity, settings::Range{ 0.0f, 3.0f }, settings::Range{ 0.1f, 2.0f } }.Help("Multiplier on active mid and distant rain curtain sheets (scales continuously with rain intensity; weather variable)."),
			settings::Field{ "CurtainOpacity", "Curtain visibility", &Settings::curtainOpacity, settings::Range{ 0.0f, 2.5f }, settings::Range{ 0.1f, 2.0f } }.Help("Overall optical visibility of distant wind-swept rain curtains (weather variable)."),
			settings::Field{ "CurtainSpeed", "Curtain speed", &Settings::curtainSpeed, settings::Range{ 0.2f, 3.0f }, settings::Range{ 0.3f, 2.0f } }.Help("Multiplier on rain curtain falling and wind-driven drift speed."),
			settings::Field{ "CurtainScale", "Curtain pattern scale", &Settings::curtainScale, settings::Range{ 0.4f, 2.5f }, settings::Range{ 0.5f, 2.0f } }.Help("Multiplier on the 3D volumetric rain shaft and mist streak spatial frequency."),
			settings::Field{ "SurfaceWetness", "Physical Surface Wetness", &Settings::surfaceWetness }.Help("Replaces stock unoccluded rain gloss on terrain, roads, buildings and props with a physically based deferred wetness layer (porosity darkening, water-film Fresnel sheen, 13-tap hardware PCF all-weather zenith roof shelter transition, driven by W6.2 wetting/drying ODE; characters kept separate)."),
			settings::Field{ "WetnessStrength", "Wetness strength", &Settings::wetnessStrength, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 1.5f } }.Help("Overall multiplier on outdoor surface wetness optical intensity (scales continuously with W6.2 wetting/drying simulation; weather variable)."),
			settings::Field{ "WetnessDarkening", "Porous darkening", &Settings::wetnessDarkening, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.2f, 1.5f } }.Help("Strength of water-in-pore albedo darkening on rough absorbent materials such as asphalt, dirt, wood and masonry (Lagarde 2012; metals stay unaffected)."),
			settings::Field{ "WetnessGlossiness", "Water-film sheen", &Settings::wetnessGlossiness, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.2f, 1.5f } }.Help("Strength of thin water-film microsurface smoothing and grazing-angle Schlick Fresnel (n=1.333) sky/lamp reflection."),
			settings::Field{ "WetnessPorosity", "Porosity sensitivity", &Settings::wetnessPorosity, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.3f, 1.5f } }.Help("Controls how strongly dry surface roughness gates porous darkening between rough masonry/soil and smooth painted or metallic surfaces."),
			settings::Field{ "Puddles", "Standing Puddles & Ripples", &Settings::puddles }.Help("Adds horizontal standing puddles on flat roads, plazas and roofs with mirror sky/world/SSR reflections, Easy Rain 4-layer concentric raindrop ripples and wind-driven puddle micro-ripples, driven by W6.2 puddle accumulation ODE and kRainOcclusion."),
			settings::Field{ "PuddleCoverage", "Puddle coverage", &Settings::puddleCoverage, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 1.5f } }.Help("Multiplier on standing horizontal puddle area across flat exposed surfaces (scales continuously with W6.2 puddle accumulation; weather variable)."),
			settings::Field{ "PuddleScale", "Puddle pool size", &Settings::puddleScale, settings::Range{ 0.3f, 3.0f }, settings::Range{ 0.5f, 2.0f } }.Help("Multiplier on the physical size of organic standing puddle pools (T_GlobalPuddleMask_01)."),
			settings::Field{ "PuddleRainRipples", "Raindrop ripples", &Settings::puddleRainRipples, settings::Range{ 0.0f, 2.5f }, settings::Range{ 0.0f, 2.0f } }.Help("Normal perturbation intensity of Easy Rain 4-layer expanding concentric raindrop ripples inside puddles while raining."),
			settings::Field{ "PuddleWindRipples", "Wind ripples", &Settings::puddleWindRipples, settings::Range{ 0.0f, 2.5f }, settings::Range{ 0.0f, 2.0f } }.Help("Normal perturbation intensity of wind-driven micro-ripples across standing puddles (persists on windy post-rain puddles after rain stops)."),
		}
	};

	inline constexpr std::array<std::string_view, 9> kWeatherVariables{
		"RainDensity", "RainOpacity", "RainGustBreakup", "SplashDensity", "SplashOpacity", "CurtainDensity", "CurtainOpacity", "WetnessStrength", "PuddleCoverage"
	};

	inline constexpr std::array<std::string_view, 9> kWeatherArtVariables{
		"RainDensity", "RainOpacity", "RainGustBreakup", "SplashDensity", "SplashOpacity", "CurtainDensity", "CurtainOpacity", "WetnessStrength", "PuddleCoverage"
	};
}
