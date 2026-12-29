#pragma once

#include <cstdint>

namespace cs::features::water_effects
{
	// Shared GPU constant-buffer ABI definitions verified by tests/ShaderABIChecks.cpp.
	struct alignas(16) WaterWaveCBData
	{
		float windAndTime[4];
		float domainLengthsAndChop[4];
		float cascadeKMinAndDepth[4];
		float cascadeKMaxAndNormalStrength[4];
		float foamParams[4];
	};

	struct alignas(16) WaterHydroCBData
	{
		std::uint32_t gridSize;
		std::uint32_t jfaStep;  // JFA step in CS_HYDRO_JFA, or Red-Black parity (0/1) in CS_HYDRO_MG_SMOOTH
		float texelMeters;      // Physical meters per texel at current resolution/multigrid level
		float pad0;             // Relaxation factor omega in CS_HYDRO_MG_SMOOTH
	};

	inline constexpr std::uint32_t kMaxRippleEmitters = 32u;

	struct alignas(16) WaterRippleCBData
	{
		float simParams[4];                             // x = texelMeters (24/512), y = substepDt (1/60), z = waveBeta (0.65), w = waveDamping (0.990)
		float originAndShift[4];                        // xy = ripple SW world origin (FO4 units), zw = integer texel scroll shift (step 0 only)
		float hydroOriginAndFlow[4];                    // xy = hydro SW world origin (FO4 units), z = hydroInvExtent, w = hasHydro ? riverFlowScale : 0
		float controlParams[4];                         // x = emitterCount, y = clearState (0/1), z = simTimeSec, w = foamDecayPerStep
		float emitterPosRadius[kMaxRippleEmitters][4];  // xy = rel world pos (m), z = radius (m), w = submersionWeight [0..1]
		float emitterVelMisc[kMaxRippleEmitters][4];    // xy = actor velocity (m/s), z = impulse/splash, w = stridePhase (rad)
	};

	inline constexpr std::uint32_t kMaxWaterSplashInstances = 8192u;
	inline constexpr std::uint32_t kMaxActorSplashEvents = 48u;
	inline constexpr std::uint32_t kParticlesPerActorEvent = 24u;

	struct alignas(16) WaterSplashCBData
	{
		float viewport[4];
		float camOriginM[4];
		float gridAnchor[4];
		float hydroOriginAndExtent[4];
		float simAndWeather[4];
		float flagsAndCounts[4];
		float assetAndEventMeta[4];
		float playerPosAndMask[4];
		float simStepParams[4];
		float cellWaterZ[7][4];
		float actorEventPosBirth[kMaxActorSplashEvents][4];
		float actorEventVelPower[kMaxActorSplashEvents][4];
	};
}
