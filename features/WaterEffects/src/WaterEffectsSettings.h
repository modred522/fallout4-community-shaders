#pragma once

#include "Settings/SettingsSchema.h"

#include <cstdint>

namespace cs::features::water_effects
{
	inline constexpr std::uint32_t kFlagPhysicalWater = 1u << 0;
	inline constexpr std::uint32_t kFlagDynamicWaves = 1u << 1;

	struct Settings
	{
		float normalMipBias = 1.0f;
		bool physicalWater = false;
		bool dynamicWaves = false;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "normalMipBias", "Water Normal Mip Bias", &Settings::normalMipBias, settings::Range{ 0.0f, 4.0f } }.Help("Samples water ripple normals from lower mips to reduce shimmer."),
			settings::Field{ "PhysicalWater", "Physical Water Optics (W1)", &Settings::physicalWater }.Help("Replaces unlit vanilla water silt and fog tint with UE 5.6 Single Layer Water Beer-Lambert optics, depth-gated refraction, F0=0.02 Fresnel, and GGX sun/moon specular."),
			settings::Field{ "DynamicWaves", "Dynamic FFT Waves & Rain Ripples (W2)", &Settings::dynamicWaves }.Help("Replaces tiled static water normal maps with 3-cascade coprime GPU FFT JONSWAP/TMA ocean waves driven by wind speed and water depth, plus world-space raindrop ripples.") }
	};
}
