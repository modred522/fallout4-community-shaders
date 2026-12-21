// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_WATER_FLAGS_HLSLI
#define FO4_WATER_EFFECTS_WATER_FLAGS_HLSLI

// Single source of truth for WaterEffectsFlags bit definitions and metric/domain constants.
// Must match features/WaterEffects/src/WaterEffectsSettings.h and WaterEffects.cpp.

#include "FO4/FO4ShaderData.hlsli"

namespace WaterFlags
{
	static const uint kFlagDynamicWaves = 1u << 1;
	static const uint kFlagWaterFlow = 1u << 2;
	static const uint kFlagOceanDisplacement = 1u << 3;
	static const uint kFlagSurfaceAssetsReady = 1u << 4;
	static const uint kFlagWaterFoam = 1u << 5;
	static const uint kFlagFoamTileReady = 1u << 6;
	static const uint kFlagShorelineWaves = 1u << 7;
	static const uint kFlagCnoidalLutReady = 1u << 8;
	static const uint kFlagHydroMapReady = 1u << 11;
	static const uint kFlagInteractiveRipples = 1u << 12;
	static const uint kFlagFluidRiverSurface = 1u << 13;
	static const uint kFlagRiverDetailReady = 1u << 14;
	static const uint kFlagFluidRiverOpticsFoam = 1u << 15;
	static const uint kFlagRiverFoamReady = 1u << 16;
	static const uint kFlagShorelineReady = kFlagShorelineWaves | kFlagCnoidalLutReady;

	// Canonical FO4 metric conversion (1 m = 70 FO4 world units; matches WaterEffects.cpp & SharedData.cpp).
	static const float kMetersToUnits = 70.0;
	static const float kUnitsToMeters = 1.0 / 70.0;

	// Canonical 512x512 FFT cascade domain lengths (meters): Slice 0 = 64.0 m ocean, Slice 1 = 11.3 m glitter/river.
	static const float2 kDomainLengthsM = float2(64.0, 11.3);
	static const float2 kInvDomainUnits = kUnitsToMeters / kDomainLengthsM;

	bool IsPhysicalWaterEnabled()
	{
		return FO4SharedData::EnabledWaterEffects != 0u;
	}

	bool HasFlag(uint a_flag)
	{
		return (FO4SharedData::WaterEffectsFlags & a_flag) != 0u;
	}

	bool HasAllFlags(uint a_flags)
	{
		return (FO4SharedData::WaterEffectsFlags & a_flags) == a_flags;
	}

	bool HasHydroMap()
	{
		return HasFlag(kFlagHydroMapReady) && FO4SharedData::WaterHydroOriginAndExtent.w > 0.5;
	}

	bool IsShorelineReady()
	{
		return HasAllFlags(kFlagShorelineReady) && HasHydroMap();
	}

	bool IsFluidRiverOpticsFoamEnabled()
	{
		return HasFlag(kFlagFluidRiverOpticsFoam);
	}

	bool HasRiverFoamAsset()
	{
		return HasFlag(kFlagRiverFoamReady);
	}

	// Unified CoastlineCalm handoff (M_EasyWaterscape_Master_01:111-112, 159, 203-204):
	// offshore 512x512 FFT swells remain 100% full beyond 46 m from shore and smoothly calm to 8%
	// across 14..46 m as shore-normal 3D Cnoidal breaking rollers take over.
	float ComputeCoastlineCalm(float a_rawShoreDistM)
	{
		return lerp(0.08, 1.0, smoothstep(14.0, 46.0, a_rawShoreDistM));
	}

	// Ultra-low-frequency swell-group envelope (~431 m + ~691 m rotated 37 deg; estimate) shared 1:1
	// across DS displacement, PS wave slopes/heights, foam, and underwater meniscus.
	float SwellGroupEnvelope(float2 a_worldM, float a_timeSec)
	{
		const float2 p0 = a_worldM * (6.2831853 / 431.0) + float2(a_timeSec * 0.045, a_timeSec * 0.025);
		const float2 p1 = float2(a_worldM.x * 0.7986 - a_worldM.y * 0.6018, a_worldM.x * 0.6018 + a_worldM.y * 0.7986) *
		                      (6.2831853 / 691.0) -
		                  float2(a_timeSec * 0.032, -a_timeSec * 0.018);
		const float env = 0.5 * (sin(p0.x) * cos(p0.y) + sin(p1.x) * cos(p1.y));
		return 1.0 + 0.22 * env;
	}
}

#endif
