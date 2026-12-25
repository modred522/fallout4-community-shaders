#pragma once

#include "Settings/SettingsSchema.h"

namespace cs::features::translucency
{
	struct Settings
	{
		// Copies the picture behind frosted glass and solid bodies, which blur and bend it.
		bool GlassRefraction = true;
		// Estimate: clean window and bottle glass. Materials with their own smoothness map or a sidecar JSON ignore it.
		float GlassRoughness = 0.05f;
	};
	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "GlassRefraction", "Refraction", &Settings::GlassRefraction }.Help("Blurs what is seen through frosted glass and bends it in lenses and other solid glass."),
			settings::Field{ "GlassRoughness", "Glass Roughness", &Settings::GlassRoughness, settings::Range{ 0.04f, 0.5f } }.Help("Reflection blur of glass whose material has no smoothness map. 0.05 is clean glass.") }
	};
}
