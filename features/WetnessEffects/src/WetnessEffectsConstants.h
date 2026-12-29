#pragma once

#include <cstddef>
#include <cstdint>

namespace cs::features::wetness
{
	// GPU constant buffer matching FO4/WetnessEffects/RainStreaks.hlsl (256 bytes, 16-byte aligned).
	struct alignas(16) RainStreaksConstants
	{
		float shell0Phase[4]{};    // xyz wrapped toroidal phase [0..1) near shell, w near boxXY (m)
		float shell1Phase[4]{};    // xyz wrapped toroidal phase [0..1) mid shell,  w mid boxXY (m)
		float shell2Phase[4]{};    // xyz wrapped toroidal phase [0..1) far shell,  w far boxXY (m)
		float shellHeights[4]{};   // x near boxZ (m), y mid boxZ (m), z far boxZ (m), w totalCount
		float shellCounts[4]{};    // x nearEnd, y midEnd, z camFwdXY.x, w camFwdXY.y
		float shellBiases[4]{};    // x nearFwdBias (m), y midFwdBias (m), z farFwdBias (m), w unitsToM
		float rainVel[4]{};        // xyz raindrop world velocity (m/s, +Z down negative), w shutterSec (s)
		float camVel[4]{};         // xyz smoothed camera world velocity (m/s), w rainIntensity [0..1]
		float streakParams[4]{};   // x dropSizeScale, y opacityScale, z focusDistM, w gustBreakup [0..1]
		float opticalParams[4]{};  // x backlightScale, y glimmerScale, z simTimeSec, w hasLocalLights (0/1)
		float viewport[4]{};       // xy main viewport (px), zw 1 / main viewport (px)
		float camPosM[4]{};        // xyz wrapped world camera position (m, mod 100 m for 3D noise), w hasRainOcclusion (0/1)
		float occRow0[4]{};        // RE::Precipitation::GetOcclusionMatrix() row 0
		float occRow1[4]{};        // row 1
		float occRow2[4]{};        // row 2
		float blurAndAtmo[4]{};    // xy backlight target dims (px), z hasAtmosphere (0/1), w hasAtmosphereFog (0/1)
	};
	static_assert(sizeof(RainStreaksConstants) == 256);
	static_assert(offsetof(RainStreaksConstants, shell0Phase) == 0);
	static_assert(offsetof(RainStreaksConstants, shell1Phase) == 16);
	static_assert(offsetof(RainStreaksConstants, shell2Phase) == 32);
	static_assert(offsetof(RainStreaksConstants, shellHeights) == 48);
	static_assert(offsetof(RainStreaksConstants, shellCounts) == 64);
	static_assert(offsetof(RainStreaksConstants, shellBiases) == 80);
	static_assert(offsetof(RainStreaksConstants, rainVel) == 96);
	static_assert(offsetof(RainStreaksConstants, camVel) == 112);
	static_assert(offsetof(RainStreaksConstants, streakParams) == 128);
	static_assert(offsetof(RainStreaksConstants, opticalParams) == 144);
	static_assert(offsetof(RainStreaksConstants, viewport) == 160);
	static_assert(offsetof(RainStreaksConstants, camPosM) == 176);
	static_assert(offsetof(RainStreaksConstants, occRow0) == 192);
	static_assert(offsetof(RainStreaksConstants, occRow1) == 208);
	static_assert(offsetof(RainStreaksConstants, occRow2) == 224);
	static_assert(offsetof(RainStreaksConstants, blurAndAtmo) == 240);

	inline constexpr std::uint32_t kMaxRainInstances = 72000u;

	// GPU constant buffer matching FO4/WetnessEffects/RainSplashes.hlsl (224 bytes, 16-byte aligned).
	struct alignas(16) RainSplashesConstants
	{
		float viewport[4]{};            // xy main viewport (px), zw 1 / main viewport (px)
		float gridDims[4]{};            // xy coarse spawn grid (320x180), zw 1 / gridDims
		std::int32_t camCellBase[4]{};  // xyz floor(camWorldM), w maxInstances
		float camCellFrac[4]{};         // xyz frac(camWorldM) [0..1), w unitsToM (1/70)
		float camPosMod100[4]{};        // xyz camWorldM mod 100 m (for 3D glimmer/gust & scale mask), w hasRainOcclusion (0/1)
		float rainVel[4]{};             // xyz raindrop world velocity (m/s), w rainIntensity [0..1]
		float splashParams[4]{};        // x spawnProb [0..1], y opacityScale, z splashScale, w gustBreakup [0..1]
		float opticalParams[4]{};       // x backlightScale, y glimmerScale, z simTimeSec, w hasLocalLights (0/1)
		float atmoFlags[4]{};           // x hasAtmosphere (0/1), y hasAtmosphereFog (0/1), z hasGBufferNormal (0/1), w hasSceneStencil (0/1)
		float occRow0[4]{};             // RE::Precipitation::GetOcclusionMatrix() row 0
		float occRow1[4]{};             // row 1
		float occRow2[4]{};             // row 2
		float splashRanges[4]{};        // x nearMaxM, y midMaxM, z farMaxM, w smallMaxM
		float splashTuning[4]{};        // x densityScale, y hasGBufferAmbient (0/1), z unused, w unused
	};
	static_assert(sizeof(RainSplashesConstants) == 224);
	static_assert(offsetof(RainSplashesConstants, viewport) == 0);
	static_assert(offsetof(RainSplashesConstants, gridDims) == 16);
	static_assert(offsetof(RainSplashesConstants, camCellBase) == 32);
	static_assert(offsetof(RainSplashesConstants, camCellFrac) == 48);
	static_assert(offsetof(RainSplashesConstants, camPosMod100) == 64);
	static_assert(offsetof(RainSplashesConstants, rainVel) == 80);
	static_assert(offsetof(RainSplashesConstants, splashParams) == 96);
	static_assert(offsetof(RainSplashesConstants, opticalParams) == 112);
	static_assert(offsetof(RainSplashesConstants, atmoFlags) == 128);
	static_assert(offsetof(RainSplashesConstants, occRow0) == 144);
	static_assert(offsetof(RainSplashesConstants, occRow1) == 160);
	static_assert(offsetof(RainSplashesConstants, occRow2) == 176);
	static_assert(offsetof(RainSplashesConstants, splashRanges) == 192);
	static_assert(offsetof(RainSplashesConstants, splashTuning) == 208);

	// GPU SplashInstance layout (48 bytes = 3 x float4) matching RainSplashes.hlsl.
	struct SplashInstanceGPU
	{
		float posAndAge[4]{};
		float normalAndSize[4]{};
		float meta[4]{};
	};
	static_assert(sizeof(SplashInstanceGPU) == 48);

	inline constexpr std::uint32_t kSplashGridW = 320u;
	inline constexpr std::uint32_t kSplashGridH = 180u;
	inline constexpr std::uint32_t kMaxSplashInstances = 32768u;

	// GPU constant buffer matching FO4/WetnessEffects/RainCurtains.hlsl (224 bytes, 16-byte aligned).
	struct alignas(16) RainCurtainsConstants
	{
		float farShellPhase[4]{};  // xyz wrapped toroidal phase [0..1) far shell, w far boxXY (m)
		float midShellPhase[4]{};  // xyz wrapped toroidal phase [0..1) mid shell, w mid boxXY (m)
		float shellDims[4]{};      // x far boxZ (m), y mid boxZ (m), z far heightOffset (m), w mid heightOffset (m)
		float shellCounts[4]{};    // x farCount, y totalCount, z camFwdXY.x, w camFwdXY.y
		float shellBiases[4]{};    // x farFwdBias (m), y midFwdBias (m), z unitsToM (1/70), w rainIntensity [0..1]
		float windAndSlant[4]{};   // xy clamped wind slant slope (windXY / fallSpeed), z windSpeedMps, w gustBreakup [0..1]
		float noiseScroll[4]{};    // xy integrated 3D noise wind drift (m), z integrated fall scroll (m), w simTimeSec
		float curtainParams[4]{};  // x opacityScale, y scaleMult, z densityScale, w speedScale
		float viewport[4]{};       // xy main viewport (px), zw 1 / main viewport (px)
		float camPosM[4]{};        // xyz camera world pos mod 10000 m (for 3D volume noise), w hasRainOcclusion (0/1)
		float occRow0[4]{};        // RE::Precipitation::GetOcclusionMatrix() row 0
		float occRow1[4]{};        // row 1
		float occRow2[4]{};        // row 2
		float atmoFlags[4]{};      // x hasAtmosphere (0/1), y hasAtmosphereFog (0/1), z unused, w unused
	};
	static_assert(sizeof(RainCurtainsConstants) == 224);
	static_assert(offsetof(RainCurtainsConstants, farShellPhase) == 0);
	static_assert(offsetof(RainCurtainsConstants, midShellPhase) == 16);
	static_assert(offsetof(RainCurtainsConstants, shellDims) == 32);
	static_assert(offsetof(RainCurtainsConstants, shellCounts) == 48);
	static_assert(offsetof(RainCurtainsConstants, shellBiases) == 64);
	static_assert(offsetof(RainCurtainsConstants, windAndSlant) == 80);
	static_assert(offsetof(RainCurtainsConstants, noiseScroll) == 96);
	static_assert(offsetof(RainCurtainsConstants, curtainParams) == 112);
	static_assert(offsetof(RainCurtainsConstants, viewport) == 128);
	static_assert(offsetof(RainCurtainsConstants, camPosM) == 144);
	static_assert(offsetof(RainCurtainsConstants, occRow0) == 160);
	static_assert(offsetof(RainCurtainsConstants, occRow1) == 176);
	static_assert(offsetof(RainCurtainsConstants, occRow2) == 192);
	static_assert(offsetof(RainCurtainsConstants, atmoFlags) == 208);

	inline constexpr std::uint32_t kMaxCurtainInstances = 480u;

	// GPU constant buffer matching FO4/WetnessEffects/SurfaceWetness.hlsl (192 bytes, 16-byte aligned; Stage C1 + C2).
	struct alignas(16) SurfaceWetnessConstants
	{
		float viewport[4]{};          // xy GBuffer dims (px), zw 1 / GBuffer dims (px)
		float wetnessState[4]{};      // x surfaceWetness [0..1], y puddleWetness [0..1], z rainIntensity [0..1], w strengthScale
		float wetnessTuning[4]{};     // x darkeningScale, y glossinessScale, z porosityScale, w unitsToM (1/70)
		float windAndFlags[4]{};      // xy unit horizontal wind direction, z hasRainOcclusion (0/1), w hasLiveCubemap (0/1)
		float camPosMod[4]{};         // xyz camera world pos mod 5120 m (seamless wrap), w hasMainStencil (0/1)
		float occCamDeltaUnits[4]{};  // xyz (curPosAdjust - shelterAnchorPosAdjust) in world units, w uvPerUnit (0.5 * |OccRow0.xyz|)
		float occRow0[4]{};           // Active shelter ortho ViewProj row 0 (Skylighting zenith or fallback/stock occlusion)
		float occRow1[4]{};           // row 1
		float occRow2[4]{};           // row 2
		float puddleParams[4]{};      // x puddleCoverageScale, y puddleScale, z rainRippleIntensity, w windRippleIntensity
		float puddleTiming[4]{};      // x simTimeSec (mod 10000), y rainRippleRate [0..1], z windSpeedMps, w puddlesEnabled (0/1)
		float puddleWindScroll[4]{};  // xy windScrollA (UV), zw windScrollB (UV) double-precision integrated along wind
	};
	static_assert(sizeof(SurfaceWetnessConstants) == 192);
	static_assert(offsetof(SurfaceWetnessConstants, viewport) == 0);
	static_assert(offsetof(SurfaceWetnessConstants, wetnessState) == 16);
	static_assert(offsetof(SurfaceWetnessConstants, wetnessTuning) == 32);
	static_assert(offsetof(SurfaceWetnessConstants, windAndFlags) == 48);
	static_assert(offsetof(SurfaceWetnessConstants, camPosMod) == 64);
	static_assert(offsetof(SurfaceWetnessConstants, occCamDeltaUnits) == 80);
	static_assert(offsetof(SurfaceWetnessConstants, occRow0) == 96);
	static_assert(offsetof(SurfaceWetnessConstants, occRow1) == 112);
	static_assert(offsetof(SurfaceWetnessConstants, occRow2) == 128);
	static_assert(offsetof(SurfaceWetnessConstants, puddleParams) == 144);
	static_assert(offsetof(SurfaceWetnessConstants, puddleTiming) == 160);
	static_assert(offsetof(SurfaceWetnessConstants, puddleWindScroll) == 176);

	// Computes effective surface wetness [0..1] from W6.2 ODE state and user strength multiplier (0 when dry or disabled).
	[[nodiscard]] inline float ComputeEffectiveSurfaceWetness(float a_simWetness, float a_strengthScale) noexcept
	{
		if (a_simWetness <= 0.002f || a_strengthScale <= 0.0f)
			return 0.0f;
		const float scaled = a_simWetness * a_strengthScale;
		return scaled > 1.0f ? 1.0f : scaled;
	}

	// Computes effective Stage C2 standing puddle wetness [0..1] from W6.2 puddle ODE and coverage multiplier.
	[[nodiscard]] inline float ComputeEffectivePuddleWetness(float a_puddleWetness, float a_coverageScale) noexcept
	{
		if (a_puddleWetness <= 0.002f || a_coverageScale <= 0.0f)
			return 0.0f;
		const float scaled = a_puddleWetness * a_coverageScale;
		return scaled > 1.0f ? 1.0f : scaled;
	}

	// Computes smooth active rain curtain sheet count across 2 world-locked toroidal shells (Far + Mid).
	[[nodiscard]] inline std::uint32_t ComputeCurtainInstanceCount(float a_rainIntensity, float a_densityScale) noexcept
	{
		if (a_rainIntensity <= 0.002f || a_densityScale <= 0.0f)
			return 0u;
		const float clampedRain = a_rainIntensity > 1.0f ? 1.0f : a_rainIntensity;
		const float shaped = 0.25f + 0.75f * clampedRain;
		const float raw = 180.0f * shaped * a_densityScale;
		if (raw <= 0.0f)
			return 0u;
		const auto count = static_cast<std::uint32_t>(raw);
		return count > kMaxCurtainInstances ? kMaxCurtainInstances : count;
	}

	// Computes smooth per-cell splash spawn probability [0..1] from weather rain intensity and user density.
	[[nodiscard]] inline float ComputeSplashSpawnProbability(float a_rainIntensity, float a_densityScale) noexcept
	{
		if (a_rainIntensity <= 0.002f || a_densityScale <= 0.0f)
			return 0.0f;
		const float clampedRain = a_rainIntensity > 1.0f ? 1.0f : a_rainIntensity;
		const float shaped = 0.06f + 0.94f * clampedRain;
		const float p = 0.56f * shaped * a_densityScale;
		return p > 1.0f ? 1.0f : p;
	}

	// Computes smooth active rain instance count and double-precision wrapped toroidal shell phase [0..1)
	// (pure C++23 helper for deterministic offline unit testing).
	[[nodiscard]] inline std::uint32_t ComputeRainInstanceCount(float a_rainIntensity, float a_densityScale) noexcept
	{
		if (a_rainIntensity <= 0.002f || a_densityScale <= 0.0f)
			return 0u;
		// Continuous ramp across 3 nested forward-biased shells: ~8,400 in light drizzle up to 42,000 in heavy downpour
		// at density 1.0 (measured ~0.12-0.18 ms @ 4K on RTX 4090 / modern GPUs).
		const float shaped = 0.20f + 0.80f * (a_rainIntensity > 1.0f ? 1.0f : a_rainIntensity);
		const float raw = 42000.0f * shaped * a_densityScale;
		if (raw <= 0.0f)
			return 0u;
		const auto count = static_cast<std::uint32_t>(raw);
		return count > kMaxRainInstances ? kMaxRainInstances : count;
	}

	[[nodiscard]] inline float WrapPhase01(double a_coordM, double a_boxSizeM) noexcept
	{
		if (a_boxSizeM <= 1e-6)
			return 0.0f;
		const double q = a_coordM / a_boxSizeM;
		double frac = q - static_cast<double>(static_cast<std::int64_t>(q));
		if (frac < 0.0)
			frac += 1.0;
		if (frac >= 1.0)
			frac -= 1.0;
		return static_cast<float>(frac);
	}
}
