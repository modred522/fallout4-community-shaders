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
		bool physicalWater = false;
		bool dynamicWaves = false;
		bool waterFlow = false;
		bool oceanDisplacement = false;
		bool waterFoam = false;
		bool shorelineWaves = false;
		bool physicalCaustics = false;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "normalMipBias", "Water Normal Mip Bias", &Settings::normalMipBias, settings::Range{ 0.0f, 4.0f } }.Help("Samples water ripple normals from lower mips to reduce shimmer."),
			settings::Field{ "PhysicalWater", "Physical Water Optics (W1)", &Settings::physicalWater }.Help("Replaces unlit vanilla water silt and fog tint with UE 5.6 Single Layer Water Beer-Lambert optics, depth-gated refraction, F0=0.02 Fresnel, and GGX sun/moon specular."),
			settings::Field{ "DynamicWaves", "Dynamic FFT Waves & Rain Ripples (W2)", &Settings::dynamicWaves }.Help("Replaces tiled static water normal maps with 512x512 full-spectrum GPU FFT JONSWAP/TMA ocean waves driven by wind speed and physical wind fetch, plus world-space raindrop ripples."),
			settings::Field{ "WaterFlow", "Dual-Phase FlowMap & Obstacle Deflection (W2.2)", &Settings::waterFlow }.Help("Adds automatic world-space river FlowMap (downstream channel flow with riverbank alignment) and real-time depth-gradient potential-flow deflection around bridge piers, rocks, and shorelines."),
			settings::Field{ "OceanDisplacement", "3D Ocean Tessellation & WPO (W2.4)", &Settings::oceanDisplacement }.Help("Enables D3D11 hardware tessellation (distance-adaptive LOD Hull/Domain shaders) with full-pass synchronized 3D FFT ocean wave displacement and shoreline depth damping."),
			settings::Field{ "WaterFoam", "Persistent Crest & Contact Foam (W3.1)", &Settings::waterFoam }.Help("Adds persistent GPU-simulated whitecap foam driven by FFT wave-crest Jacobian compression, dual-layer subsurface bubble and lace detail shading, and shoreline/obstacle contact foam."),
			settings::Field{ "ShorelineWaves", "Cnoidal Shoreline Breaking Waves (W3.2)", &Settings::shorelineWaves }.Help("Adds EasyWaterscape Cnoidal surf waves along open-ocean shallow beaches (depth-gradient offshore direction, asymmetric 3D crest profile, and rhythmic breaking swash foam)."),
			settings::Field{ "PhysicalCaustics", "Physical Shallow-Water Caustics (W3.3)", &Settings::physicalCaustics }.Help("Replaces legacy caustics with Snell-refracted Motion_2WayChaos chromatic caustics attenuated exponentially by Beer-Lambert water depth (crisp in shallow clear water, zero deep-ocean over-brightening).") }
	};
}
