#pragma once

#include "Settings/SettingsSchema.h"
#include "WaterEffectsConstants.h"

#include <cstdint>

namespace cs::features::water_effects
{
	// Bit definitions mirrored 1:1 in features/WaterEffects/Shaders/FO4/WaterEffects/WaterFlags.hlsli.
	inline constexpr std::uint32_t kFlagDynamicWaves = 1u << 1;
	inline constexpr std::uint32_t kFlagWaterFlow = 1u << 2;
	inline constexpr std::uint32_t kFlagOceanDisplacement = 1u << 3;
	inline constexpr std::uint32_t kFlagSurfaceAssetsReady = 1u << 4;
	inline constexpr std::uint32_t kFlagWaterFoam = 1u << 5;
	inline constexpr std::uint32_t kFlagFoamTileReady = 1u << 6;
	inline constexpr std::uint32_t kFlagShorelineWaves = 1u << 7;
	inline constexpr std::uint32_t kFlagCnoidalLutReady = 1u << 8;
	inline constexpr std::uint32_t kFlagHydroMapReady = 1u << 11;
	inline constexpr std::uint32_t kFlagInteractiveRipples = 1u << 12;
	inline constexpr std::uint32_t kFlagFluidRiverSurface = 1u << 13;
	inline constexpr std::uint32_t kFlagRiverDetailReady = 1u << 14;
	inline constexpr std::uint32_t kFlagFluidRiverOpticsFoam = 1u << 15;
	inline constexpr std::uint32_t kFlagRiverFoamReady = 1u << 16;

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
		// R4 sign-off (2026-12-21): world-space 512x512 interactive wading ripples, 3-phase clear river
		// surface waves, and natural freshwater optics/foam default on (optional .dds assets degrade cleanly).
		bool interactiveRipples = true;
		bool fluidRiverSurface = true;
		bool fluidRiverOpticsFoam = true;
		// R5 sign-off (2026-12-22): persistent GPU-simulated 3D water splashes default on (optional third-party .dds assets degrade cleanly).
		bool waterSplashes = true;
		// Phase D3-B: Offloads 512x512x2 GPU FFT ocean waves + mip pyramid onto D3D12 AsyncComputeQueue
		// (SM6.6 FP16-LDS, zero JoinD3D11 flush, overlapped with D3D11 deferred frame; default OFF -> 0 ms / 0 MiB).
		bool asyncComputeWaves = false;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "normalMipBias", "Water Normal Mip Bias (Fallback)", &Settings::normalMipBias, settings::Range{ 0.0f, 4.0f } }.Help("Applies only when DynamicWaves is disabled (static fallback ripple normal mip bias)."),
			settings::Field{ "DynamicWaves", "Dynamic FFT Waves & Rain Ripples", &Settings::dynamicWaves }.Help("Replaces tiled static water normal maps with 512x512 full-spectrum GPU FFT JONSWAP/TMA ocean waves driven by wind speed and physical wind fetch, plus world-space raindrop ripples."),
			settings::Field{ "WaterFlow", "Automatic River Flow & Obstacle Deflection", &Settings::waterFlow }.Help("Adds automatic world-space river FlowMap (downstream channel flow with riverbank alignment) and real-time depth-gradient potential-flow deflection around bridge piers, rocks, and shorelines."),
			settings::Field{ "OceanDisplacement", "3D Ocean Tessellation & Displacement", &Settings::oceanDisplacement }.Help("Enables D3D11 hardware tessellation (2x2 binary sub-patch LOD Hull/Domain shaders) with full-pass synchronized 3D FFT ocean wave displacement, self-depth Z-occlusion, and shoreline depth damping."),
			settings::Field{ "WaterFoam", "Ocean Whitecaps & Contact Foam", &Settings::waterFoam }.Help("Adds persistent GPU-simulated whitecap foam driven by FFT wave-crest Jacobian compression, Lagrangian lace filaments, subsurface bubble mist, and shoreline/obstacle contact foam."),
			settings::Field{ "ShorelineWaves", "3D Cnoidal Shoreline Breaking Waves", &Settings::shorelineWaves }.Help("Adds non-repetitive 3D Cnoidal surf waves along open-ocean shallow beaches driven by WaterHydroMap while suppressing vanilla 2D shoreline wave meshes."),
			settings::Field{ "InteractiveRipples", "GPU Interactive Wading Ripples", &Settings::interactiveRipples }.Help("Replaces vanilla frustum-culled 8-bit ISWaterDisplacement patches with a world-space 512x512 60 Hz GPU 2D Verlet ripple simulator with downstream river advection, bow waves, Kelvin V-wakes, 360-degree leg-collar foam, player-foam disturbance, and riverbed caustics coupling."),
			settings::Field{ "FluidRiverSurface", "3-Phase River Surface Waves", &Settings::fluidRiverSurface }.Help("Replaces legacy inland ocean-swell normal tiling with 3-phase flow-advected clear creek/river waves (phase-locked 1:1 with river foam), 512x512 bed-slope riffle/pool contrast, clear shallow-creek Fresnel balance, and wide-river calm slicks (zero effect on open ocean)."),
			settings::Field{ "FluidRiverOpticsFoam", "River Optics & Foam", &Settings::fluidRiverOpticsFoam }.Help("Adds 3-phase dual-layer NSH advected river foam with real-time player disturbance, realistic New England temperate freshwater CDOM absorption/scattering, and caustic foam shadows on flowing inland rivers (zero effect on ocean, swamps, or special waters)."),
			settings::Field{ "WaterSplashes", "GPU 3D Water Splashes", &Settings::waterSplashes }.Help("Adds persistent GPU-simulated 3D water spray and ballistic flying droplets driven by waterfalls, emergent 3D river obstacles, sea-state-gated coastal breaking surf, and actor wading/running/jump impacts (persistent GPU particle pool; optional .dds assets degrade gracefully)."),
			settings::Field{ "AsyncComputeWaves", "D3D12 AsyncCompute FFT Waves", &Settings::asyncComputeWaves }.Help("Offloads 512x512x2 GPU FFT ocean waves, whitecap foam, and mipmap pyramid to D3D12 AsyncComputeQueue using SM6.6 FP16 shared memory (zero D3D11 flush, overlapped with the deferred frame; default OFF -> 0 ms / 0 MiB).") }
	};
}
