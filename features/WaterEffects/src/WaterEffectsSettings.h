#pragma once

#include "Settings/SettingsSchema.h"

#include <cstdint>

namespace cs::features::water_effects
{
	inline constexpr std::uint32_t kFlagPhysicalWater = 1u << 0;
	inline constexpr std::uint32_t kFlagDynamicWaves = 1u << 1;
	inline constexpr std::uint32_t kFlagWaterFlow = 1u << 2;
	inline constexpr std::uint32_t kFlagOceanDisplacement = 1u << 3;
	inline constexpr std::uint32_t kFlagSurfaceAssetsReady = 1u << 4;
	inline constexpr std::uint32_t kFlagWaterFoam = 1u << 5;
	inline constexpr std::uint32_t kFlagFoamTileReady = 1u << 6;
	inline constexpr std::uint32_t kFlagShorelineWaves = 1u << 7;
	inline constexpr std::uint32_t kFlagCnoidalLutReady = 1u << 8;
	inline constexpr std::uint32_t kFlagPhysicalCaustics = 1u << 9;
	inline constexpr std::uint32_t kFlagCausticsEWReady = 1u << 10;
	inline constexpr std::uint32_t kFlagHydroMapReady = 1u << 11;

	struct Settings
	{
		float normalMipBias = 1.0f;
		// W4 sign-off (2026-12-20): PhysicalWater & PhysicalCaustics are now the canonical WaterEffects path;
		// all 5 modular simulation/geometry stages default on while remaining individually toggleable for tuning.
		bool dynamicWaves = true;
		bool waterFlow = true;
		bool oceanDisplacement = true;
		bool waterFoam = true;
		bool shorelineWaves = true;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "normalMipBias", "Water Normal Mip Bias", &Settings::normalMipBias, settings::Range{ 0.0f, 4.0f } }.Help("Samples fallback water ripple normals from lower mips to reduce shimmer."),
			settings::Field{ "DynamicWaves", "Dynamic FFT Waves & Rain Ripples", &Settings::dynamicWaves }.Help("Replaces tiled static water normal maps with 512x512 full-spectrum GPU FFT JONSWAP/TMA ocean waves driven by wind speed and physical wind fetch, plus world-space raindrop ripples."),
			settings::Field{ "WaterFlow", "Automatic River Flow & Obstacle Deflection", &Settings::waterFlow }.Help("Adds automatic world-space river FlowMap (downstream channel flow with riverbank alignment) and real-time depth-gradient potential-flow deflection around bridge piers, rocks, and shorelines."),
			settings::Field{ "OceanDisplacement", "3D Ocean Tessellation & Displacement", &Settings::oceanDisplacement }.Help("Enables D3D11 hardware tessellation (2x2 binary sub-patch LOD Hull/Domain shaders) with full-pass synchronized 3D FFT ocean wave displacement, self-depth Z-occlusion, and shoreline depth damping."),
			settings::Field{ "WaterFoam", "Ocean Whitecaps & Contact Foam", &Settings::waterFoam }.Help("Adds persistent GPU-simulated whitecap foam driven by FFT wave-crest Jacobian compression, Lagrangian lace filaments, subsurface bubble mist, and shoreline/obstacle contact foam."),
			settings::Field{ "ShorelineWaves", "3D Cnoidal Shoreline Breaking Waves", &Settings::shorelineWaves }.Help("Adds non-repetitive 3D Cnoidal surf waves along open-ocean shallow beaches driven by WaterHydroMap while suppressing vanilla 2D shoreline wave meshes.") }
	};
}
