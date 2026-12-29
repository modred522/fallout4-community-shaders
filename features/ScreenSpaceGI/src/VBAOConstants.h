#pragma once

#include <cstddef>
#include <cstdint>

namespace cs::features::ssgi
{
	// Native FO4 32-bit Visibility Bitmask GTAO + Bent Normal constant buffer (b0).
	// All lengths are in physical meters (1 m = 70 FO4 units) for resolution & Upscaling Custom invariance.
	struct alignas(16) VBAOConstants
	{
		// xy = renderDim (active DR viewport pixels), zw = halfDim (depth pyramid mip0 dims)
		std::uint32_t RenderAndHalfDim[4]{};
		// xy = workDim (trace resolution: halfDim or renderDim), z = frameIndex, w = flags
		// flags: bit0 = historyValid, bit1 = halfRes, bit2 = enableTemporal, bit3 = enableSpatialBlur
		std::uint32_t WorkDimAndFlags[4]{};
		// xy = 1 / renderDim, zw = 1 / workDim
		float InvRenderAndWorkDim[4]{};
		// x = radiusMeters, y = thicknessMeters, z = aoPower, w = bentNormalStrength
		float RadiusThicknessPowerBent[4]{};
		// x = numSlices, y = numStepsPerSide, z = temporalMaxWeight, w = depthFadeFarMeters
		float SampleTemporalFade[4]{};
		// x = depthFadeNearMeters, y = depthDisocclusionRel, z = normalDisocclusionCos, w = reserved
		float DisocclusionParams[4]{};
	};
	static_assert(sizeof(VBAOConstants) == 96);
	static_assert(offsetof(VBAOConstants, RenderAndHalfDim) == 0);
	static_assert(offsetof(VBAOConstants, WorkDimAndFlags) == 16);
	static_assert(offsetof(VBAOConstants, InvRenderAndWorkDim) == 32);
	static_assert(offsetof(VBAOConstants, RadiusThicknessPowerBent) == 48);
	static_assert(offsetof(VBAOConstants, SampleTemporalFade) == 64);
	static_assert(offsetof(VBAOConstants, DisocclusionParams) == 80);
}
