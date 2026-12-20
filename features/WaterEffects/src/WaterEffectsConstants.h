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
		std::uint32_t jfaStep;
		float texelMeters;
		float pad0;
	};
}
