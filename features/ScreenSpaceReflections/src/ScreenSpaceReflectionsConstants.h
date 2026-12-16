#pragma once

#include <DirectXMath.h>
#include <cstddef>
#include <cstdint>

namespace cs::features::ssr
{
	// Bitmask written to FO4SharedData::EnabledScreenSpaceReflections (offset 204).
	inline constexpr std::uint32_t kSharedDeferredBit = 1u << 0;
	inline constexpr std::uint32_t kSharedWaterBit = 1u << 1;
	inline constexpr std::uint32_t kSharedExtendSmoothBit = 1u << 2;
	inline constexpr std::uint32_t kSharedHalfResBit = 1u << 3;
	inline constexpr std::uint32_t kSharedDebugOutputBit = 1u << 4;

	// Bitmask inside Constants::control[1].
	inline constexpr std::uint32_t kCtrlPrevSceneValid = 1u << 0;
	inline constexpr std::uint32_t kCtrlHistoryValid = 1u << 1;
	inline constexpr std::uint32_t kCtrlExtendSmooth = 1u << 2;
	inline constexpr std::uint32_t kCtrlSpatialDenoise = 1u << 3;
	inline constexpr std::uint32_t kCtrlHalfRes = 1u << 4;
	inline constexpr std::uint32_t kCtrlWaterSSR = 1u << 5;

	inline constexpr std::uint32_t kHiZMipCount = 7u;     // mip 0..6 (up to 64x64 pixel blocks)
	inline constexpr std::uint32_t kColorMipCount = 6u;   // mip 0..5 (Karis HDR pyramid)
	inline constexpr std::uint32_t kHiZAlignment = 64u;   // 2^(kHiZMipCount - 1) -> exact power-of-two mips, zero odd-size drift

	// Compute constant buffer bound at b0 for all ScreenSpaceReflections compute passes.
	struct alignas(16) Constants
	{
		// xy = active render extent (px), zw = 1 / active render extent
		float RenderDim[4]{};
		// xy = active trace extent (px), zw = 1 / active trace extent
		float TraceDim[4]{};
		// xy = Hi-Z mip 0 allocated extent (multiple of 64), z = max mip index (6), w = trace scale (1 or 2)
		float HiZInfo[4]{};
		// xy = previous scene color allocated extent (px), zw = previous frame active render extent (px)
		float PrevColorInfo[4]{};
		// x = maxSteps, y = maxRoughness, z = roughnessBias, w = thicknessBase (meters)
		float RayParams[4]{};
		// x = thicknessSlope, y = edgeFadeX, z = edgeFadeY, w = temporalStability
		float FilterParams[4]{};
		// x = frameIndex, y = control flags, z = debugView (0..6), w = passIndex (mip index or A-Trous step)
		std::uint32_t Control[4]{};
		// Previous frame WorldToView (transposed for column-vector row_major mul)
		DirectX::XMFLOAT4X4 PrevView{};
		// Previous frame WorldToClip (transposed for column-vector row_major mul)
		DirectX::XMFLOAT4X4 PrevViewProj{};
		// xyz = currCameraPosAdjust - prevCameraPosAdjust (world units), w = unitsToMeters (1/70)
		float CameraDelta[4]{};
		// xy = pass source active extent (px), zw = pass destination active extent (px)
		std::uint32_t PassDims[4]{};
	};

	static_assert(sizeof(Constants) == 272);
	static_assert(offsetof(Constants, RenderDim) == 0);
	static_assert(offsetof(Constants, TraceDim) == 16);
	static_assert(offsetof(Constants, HiZInfo) == 32);
	static_assert(offsetof(Constants, PrevColorInfo) == 48);
	static_assert(offsetof(Constants, RayParams) == 64);
	static_assert(offsetof(Constants, FilterParams) == 80);
	static_assert(offsetof(Constants, Control) == 96);
	static_assert(offsetof(Constants, PrevView) == 112);
	static_assert(offsetof(Constants, PrevViewProj) == 176);
	static_assert(offsetof(Constants, CameraDelta) == 240);
	static_assert(offsetof(Constants, PassDims) == 256);
}
