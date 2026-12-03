#pragma once

#include "Settings/SettingsSchema.h"

#include <array>
#include <string_view>

namespace cs::features::cloud_shadows
{
	struct Settings
	{
		float Opacity = 0.5f;
	};

	// The settings a weather may override (the "cloudshadows" block): the 2D layers' shadows differ with the weather's clouds.
	inline constexpr std::array<std::string_view, 1> kWeatherVariables{ "Opacity" };

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "Opacity", "Opacity", &Settings::Opacity, settings::Range{ 0.0f, 4.0f } }.Help("Higher values make cloud shadows darker.") }
	};
}
