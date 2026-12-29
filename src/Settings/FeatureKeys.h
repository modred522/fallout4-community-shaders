#pragma once

#include <algorithm>
#include <array>
#include <string_view>

namespace cs::feature_config
{
	inline constexpr std::array<std::string_view, 37> kAllFeatureKeys{
		"ScreenSpaceGI",
		"GlobalIllumination",
		"Skin",
		"HairSpecular",
		"Foliage",
		"Skylighting",
		"LightLimitFix",
		"VanillaPBR",
		"Translucency",
		"DynamicCubemaps",
		"ImageBasedLighting",
		"WaterEffects",
		"UnifiedWater",
		"WetnessEffects",
		"ScreenSpaceReflections",
		"ScreenSpaceShadows",
		"PhysicalShadows",
		"TerrainShadows",
		"SkySync",
		"Atmosphere",
		"LODBlending",
		"TerrainVariation",
		"TerrainBlending",
		"MotionVectorFixes",
		"ShaderFixes",
		"Upscaling",
		"FrameGeneration",
		"HDRDisplay",
		"HighFpsPhysicsFix",
		"PostProcessing",
		"TacticalOptics",
		"SceneEngine",
		"RayTracing",
		"PerformanceOverlay",
		"RenderDoc",
		"Screenshot",
		"RemoteControl"
	};

	// Activation follows this order, and IBL fails to load before Dynamic Cubemaps.
	static_assert(std::ranges::find(kAllFeatureKeys, "DynamicCubemaps") < std::ranges::find(kAllFeatureKeys, "ImageBasedLighting"));
}
