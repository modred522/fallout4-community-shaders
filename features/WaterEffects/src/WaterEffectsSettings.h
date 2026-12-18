#pragma once

#include "Settings/SettingsSchema.h"

#include <cstdint>

namespace cs::features::water_effects
{
	inline constexpr std::uint32_t kFlagPhysicalWater = 1u << 0;

	struct Settings
	{
		float normalMipBias = 1.0f;
		bool physicalWater = false;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "normalMipBias", "Water Normal Mip Bias", &Settings::normalMipBias, settings::Range{ 0.0f, 4.0f } }.Help("Samples water ripple normals from lower mips to reduce shimmer."),
			settings::Field{ "PhysicalWater", "Physical Water Optics (W1)", &Settings::physicalWater }.Help("Replaces unlit vanilla water silt and fog tint with UE 5.6 Single Layer Water Beer-Lambert optics, depth-gated refraction, F0=0.02 Fresnel, and GGX sun/moon specular.") }
	};
}
