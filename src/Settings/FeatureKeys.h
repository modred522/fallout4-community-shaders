#pragma once

#include <algorithm>
#include <array>
#include <string_view>

namespace cs::feature_config
{
	inline constexpr std::array<std::string_view, 30> kAllFeatureKeys{
		"ScreenSpaceGI",
		"Skin",
		"Skylighting",
		"LightLimitFix",
		"VanillaPBR",
		"DynamicCubemaps",
		"ImageBasedLighting",
		"WaterEffects",
		"UnifiedWater",
		"WetnessEffects",
		"ScreenSpaceReflections",
		"ScreenSpaceShadows",
		"TerrainShadows",
		"SkySync",
		"VolumetricShadows",
		"Atmosphere",
		"LODBlending",
		"TerrainVariation",
		"TerrainBlending",
		"ExtendedMaterials",
		"MotionVectorFixes",
		"ShaderFixes",
		"Upscaling",
		"FrameGeneration",
		"HDRDisplay",
		"PostProcessing",
		"PerformanceOverlay",
		"RenderDoc",
		"Screenshot",
		"RemoteControl"
	};

	// Activation follows this order, and IBL fails to load before Dynamic Cubemaps.
	static_assert(std::ranges::find(kAllFeatureKeys, "DynamicCubemaps") < std::ranges::find(kAllFeatureKeys, "ImageBasedLighting"));
}
