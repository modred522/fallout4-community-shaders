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
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "RainStreaks", "GPU Instanced Rain Streaks", &Settings::rainStreaks }.Help("Replaces stock rain sheets with a GPU-instanced dual-shell 3D rain field using Easy Rain focus/out-of-focus sprites, 3D glimmer, refractive backlighting, real wind slant, kRainOcclusion roof culling, and Atmosphere/Lightning/LightLimitFix lighting (snow is untouched)."),
			settings::Field{ "RainDensity", "Rain density", &Settings::rainDensity, settings::Range{ 0.0f, 3.0f }, settings::Range{ 0.1f, 2.0f } }.Help("Multiplier on the active GPU rain streak count (scales continuously with weather rain intensity; weather variable)."),
			settings::Field{ "RainOpacity", "Rain visibility", &Settings::rainOpacity, settings::Range{ 0.0f, 2.5f }, settings::Range{ 0.1f, 2.0f } }.Help("Overall optical visibility of falling rain streaks (weather variable)."),
			settings::Field{ "RainDropSize", "Raindrop size", &Settings::rainDropSize, settings::Range{ 0.4f, 2.5f }, settings::Range{ 0.5f, 2.0f } }.Help("Multiplier on raindrop cross-section width and shutter streak length."),
			settings::Field{ "RainFocusDistance", "Near bokeh distance", &Settings::rainFocusDistance, settings::Range{ 0.5f, 8.0f }, settings::Range{ 1.0f, 5.0f } }.Help("Distance in metres where close raindrops smoothly transition from out-of-focus bokeh streaks to sharp focused streaks (Easy Rain fakeDoFDistance)."),
			settings::Field{ "RainBacklight", "Refractive backlighting", &Settings::rainBacklight, settings::Range{ 0.0f, 2.5f }, settings::Range{ 0.0f, 2.0f } }.Help("Strength of blurred background scene refraction through falling water streaks (Easy Rain MF_EasyRain_Backlighting: bright skies, neon signs, fires and lightning refract through drops)."),
			settings::Field{ "RainGlimmer", "Water glimmer", &Settings::rainGlimmer, settings::Range{ 0.0f, 2.5f }, settings::Range{ 0.0f, 2.0f } }.Help("Strength of 3D volumetric crystalline sparkle highlights on illuminated raindrops (Easy Rain MF_EasyRain_Glimmer, weighted by physical local irradiance)."),
			settings::Field{ "RainGustBreakup", "Wind gust sheets", &Settings::rainGustBreakup, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("How strongly 3D scrolling wind waves modulate raindrop sheets so downpours sweep across the scene instead of looking uniform (weather variable)."),
		}
	};

	inline constexpr std::array<std::string_view, 3> kWeatherVariables{
		"RainDensity", "RainOpacity", "RainGustBreakup"
	};

	inline constexpr std::array<std::string_view, 3> kWeatherArtVariables{
		"RainDensity", "RainOpacity", "RainGustBreakup"
	};
}
