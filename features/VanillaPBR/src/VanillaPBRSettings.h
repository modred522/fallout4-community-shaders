#pragma once

#include "Settings/SettingsSchema.h"

namespace cs::features::vanilla_pbr
{
	struct Settings
	{
		// Estimate: global metalness transition scale for L0 vanilla assets canonicalized into Metallic-Roughness.
		float VanillaMetalnessScale = 1.0f;
		// Global roughness multiplier for Unified PBR surfaces (1.0 = physical baseline).
		float RoughnessMultiplier = 1.0f;
		// Physical indirect specular IBL/SSR multiplier (1.0 = calibrated physical baseline).
		float IndirectSpecularScale = 1.0f;
		// Dedicated cornea shading (F0 = 0.027, roughness = 0.10) for character eyes (materialClass 254).
		bool EnableEyeSpecialHandling = true;
		// Phase P2: ClearCoat (241), Fuzz/Cloth (242), and non-skin Subsurface (243) shading models.
		bool EnableShadingModels = true;
		// Parallax & Height Mapping (unified from legacy ExtendedMaterials; reads _s / *_orm.dds alpha height).
		bool EnableParallax = true;
		bool EnableTerrain = true;
		bool EnableHeightBlending = true;
		bool EnableShadows = true;
		bool EnableParallaxWarpingFix = true;
		// Split-screen A/B compare: Stock Fallout 4 on the left, Unified PBR & Parallax on the right.
		bool SplitScreen = false;
		float SplitPosition = 0.5f;
	};
	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "VanillaMetalnessScale", "Vanilla Metalness Scale", &Settings::VanillaMetalnessScale, settings::Range{ 0.0f, 2.0f } },
			settings::Field{ "RoughnessMultiplier", "Roughness Multiplier", &Settings::RoughnessMultiplier, settings::Range{ 0.25f, 2.0f } },
			settings::Field{ "IndirectSpecularScale", "Indirect Specular Scale", &Settings::IndirectSpecularScale, settings::Range{ 0.0f, 2.0f } },
			settings::Field{ "EnableEyeSpecialHandling", "Enable Eye Special Handling", &Settings::EnableEyeSpecialHandling },
			settings::Field{ "EnableShadingModels", "Advanced Shading Models (ClearCoat / Fuzz / SSS)", &Settings::EnableShadingModels }.Help("Enables Phase P2 ClearCoat (241), Fuzz/Cloth (242), and non-skin Subsurface (243) PBR shading models."),
			settings::Field{ "EnableParallax", "Enable Parallax", &Settings::EnableParallax }.Help("Enables parallax occlusion mapping on meshes whose _s / *_orm texture carries a height map in alpha."),
			settings::Field{ "EnableTerrain", "Enable Terrain Parallax", &Settings::EnableTerrain }.Help("Enables terrain parallax using the alpha channel of each landscape specular (_s) texture. Layers without a height map stay flat."),
			settings::Field{ "EnableHeightBlending", "Enable Terrain Height Blending", &Settings::EnableHeightBlending }.Help("Enables landscape texture blending based on parallax height."),
			settings::Field{ "EnableShadows", "Enable Parallax Shadows", &Settings::EnableShadows }.Help("Enables approximate soft sunlight self-shadowing on parallax surfaces."),
			settings::Field{ "EnableParallaxWarpingFix", "Enable Parallax Warping Fix", &Settings::EnableParallaxWarpingFix }.Help("Reduces parallax stretching on curved and smooth-normal triangles."),
			settings::Field{ "SplitScreen", "Split-Screen A/B", &Settings::SplitScreen },
			settings::Field{ "SplitPosition", "Split Position", &Settings::SplitPosition, settings::Range{ 0.0f, 1.0f } } }
	};
}
