// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_WATER_WAVES_HLSLI
#define FO4_WATER_EFFECTS_WATER_WAVES_HLSLI

// Stage W2.1 + W2.3: Multi-Cascade GPU FFT Wave Consumer & Full-Field Raindrop Ripples
// Reads the 3 coprime-ratio FFT cascades (173 m swell / 37 m chop / 7.3 m fine ripples) bound at t67/t68
// and evaluates analytic 4-layer expanding concentric raindrop rings (Lagarde 2013 "Water Drop 2a") driven
// by FO4SharedData::WeatherWetnessState.z (rainRippleRate).

#include "FO4/FO4ShaderData.hlsli"

namespace WaterWaves
{
	static const uint kFlagDynamicWaves = 1u << 1;
	static const float kUnitsToMeters = 0.0142857;
	// Must match WaterEffects.cpp kWaveDomainLengths (mutually coprime meters: 173 / 37 / 7.3).
	static const float3 kDomainLengthsM = float3(173.0, 37.0, 7.3);
	static const float3 kInvDomainUnits = kUnitsToMeters / kDomainLengthsM;

	Texture2DArray<float4> WaterWaveDisplacement : register(t67);
	Texture2DArray<float4> WaterWaveDerivatives : register(t68);

	bool IsEnabled()
	{
		return (FO4SharedData::WaterEffectsFlags & kFlagDynamicWaves) != 0u;
	}

	// Precision-safe periodic world UV in [0, 1)+small offset so distant world coordinates stay jitter-free.
	float2 WorldWaveUv(float2 a_relWorldUnits, float2 a_posAdjustUnits, float a_invDomainUnits)
	{
		return frac(a_posAdjustUnits * a_invDomainUnits) + a_relWorldUnits * a_invDomainUnits;
	}

	// Ultra-low-frequency swell-group envelope (~430 m + ~690 m rotated 37 deg) breaks any residual
	// hundred-meter periodicity across vast open ocean views (estimate).
	float SwellGroupEnvelope(float2 a_worldM, float a_timeSec)
	{
		const float2 p0 = a_worldM * (6.2831853 / 431.0) + float2(a_timeSec * 0.045, a_timeSec * 0.025);
		const float2 p1 = float2(a_worldM.x * 0.7986 - a_worldM.y * 0.6018, a_worldM.x * 0.6018 + a_worldM.y * 0.7986) *
		                      (6.2831853 / 691.0) -
		                  float2(a_timeSec * 0.032, -a_timeSec * 0.018);
		const float env = 0.5 * (sin(p0.x) * cos(p0.y) + sin(p1.x) * cos(p1.y));
		return 1.0 + 0.28 * env;
	}

	// Fast 2D hash in [0, 1) for Voronoi-jittered raindrop impact centers.
	float3 Hash23(float2 p)
	{
		float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
		p3 += dot(p3, p3.yzx + 33.33);
		return frac((p3.xxy + p3.yzz) * p3.zyx);
	}

	// Single layer of expanding concentric raindrop rings (Sebastien Lagarde 2013 "Water Drop 2a").
	// Returns analytic water-surface slope perturbation (dH/dx, dH/dy).
	float2 RainRippleLayer(float2 a_worldM, float a_cellScale, float a_timeSec, float a_phaseOffset)
	{
		const float2 uv = a_worldM * a_cellScale;
		const float2 cell = floor(uv);
		const float2 local = frac(uv);

		float2 slope = 0.0;
		[unroll] for (int dy = -1; dy <= 1; ++dy)
		{
			[unroll] for (int dx = -1; dx <= 1; ++dx)
			{
				const float2 neighbor = cell + float2(dx, dy);
				const float3 rnd = Hash23(neighbor + a_phaseOffset * 17.3);
				const float2 center = float2(dx, dy) + 0.15 + 0.70 * rnd.xy;
				const float2 delta = local - center;
				const float dist = length(delta);

				const float t = frac(a_timeSec * 0.78 + rnd.z + a_phaseOffset);
				const float maxRadius = 0.48;
				if (dist < maxRadius && dist > 1e-4) {
					const float waveFront = t * maxRadius;
					const float ringDist = dist - waveFront;
					const float band = exp(-ringDist * ringDist * 190.0);
					const float life = (1.0 - t) * (1.0 - t) * smoothstep(0.0, 0.08, t);
					const float radialFade = 1.0 - smoothstep(maxRadius * 0.65, maxRadius, dist);
					const float dRing = -sin(ringDist * 48.0) * band * life * radialFade;
					slope += (delta / dist) * dRing;
				}
			}
		}
		return slope;
	}

	// 4-layer full-field world-space raindrop ripples driven by W6.2 rainRippleRate / rainIntensity.
	float2 EvaluateRainRipples(float2 a_worldM, float a_distM, bool a_isInterior)
	{
		if (a_isInterior || a_distM > 55.0)
			return 0.0;

		const float rainRate = max(FO4SharedData::WeatherWetnessState.z, FO4SharedData::WeatherWindState.w);
		if (rainRate <= 0.01)
			return 0.0;

		const float distFade = 1.0 - smoothstep(14.0, 52.0, a_distM);
		const float t = SharedData::Timer;

		float2 slope = 0.0;
		slope += RainRippleLayer(a_worldM, 0.85, t * 0.92, 0.00);
		slope += RainRippleLayer(a_worldM + float2(4.1, 7.3), 1.30, t * 1.08, 0.37);
		if (a_distM < 30.0) {
			slope += 0.80 * RainRippleLayer(a_worldM + float2(-6.7, 2.9), 1.95, t * 1.24, 0.71);
		}
		// Scale amplitude with rainRate (estimate: crisp expanding concentric rings visible at 10-25 m).
		return slope * (0.52 * saturate(rainRate) * distFade);
	}

	// Sample 3-cascade FFT slopes adapted by water body maxDepth (creek vs river vs open ocean),
	// physical local water depth (McCowan 1894 breaking limit calms shallow tidal puddles),
	// viewing distance, and TAA mip bias (SampleGrad scales derivatives by WaterNormalMipBias).
	float2 SampleWaveSlope(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float2 a_ddxRelUnits,
		float2 a_ddyRelUnits,
		float a_distM,
		float a_maxDepthUnits,
		float a_shoreAlpha,
		float a_vertDepthM,
		bool a_isInterior,
		bool a_isLod,
		bool a_explicitLod0)
	{
		const float maxDepthM = clamp(a_maxDepthUnits * kUnitsToMeters, 0.35, 25.0);
		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * kUnitsToMeters;

		// Water-body scale weights derived directly from WATR maxDepth:
		//   Interior pools: calm fine ripples only
		//   Shallow creeks (< 3 m): fine ripples + light mid-chop, zero ocean swell
		//   Rivers (3-5 m): moderate mid-waves + subtle swell
		//   Open ocean (>= 5 m): full 173 m swell + 37 m chop + 7.3 m fine ripples
		float w0 = a_isInterior ? 0.0 : smoothstep(3.2, 6.2, maxDepthM);
		float w1 = a_isInterior ? 0.0 : lerp(0.22, 1.0, smoothstep(1.8, 4.8, maxDepthM));
		float w2 = a_isInterior ? 0.20 : 1.0;

		// Physical shallow-water wave-height damping (McCowan 1894: wave height <= 0.78 * water depth).
		// Prevents ankle-deep coastal tidal puddles from churning with open-ocean chop or TAA shimmering.
		if (a_vertDepthM >= 0.0) {
			w0 *= smoothstep(0.60, 3.00, a_vertDepthM);
			w1 *= smoothstep(0.18, 1.50, a_vertDepthM);
			w2 *= lerp(0.15, 1.0, smoothstep(0.03, 0.50, a_vertDepthM));
		} else {
			const float deepMask = 1.0 - smoothstep(0.55, 0.96, a_shoreAlpha);
			w0 *= deepMask;
			w1 *= lerp(0.30, 1.0, deepMask);
		}

		// Distance band-limiting smoothly fades high-frequency cascades before they alias at grazing range.
		const float distFade2 = a_isLod ? 0.0 : (1.0 - smoothstep(32.0, 130.0, a_distM));
		const float distFade1 = 1.0 - smoothstep(180.0, 680.0, a_distM);
		w2 *= distFade2;
		w1 *= distFade1;

		// Swell envelope modulates macro waves to eliminate any residual hundred-meter repetition.
		const float env = a_isInterior ? 1.0 : SwellGroupEnvelope(worldM, SharedData::Timer);
		w0 *= env;

		// Respect FO4's WaterNormalMipBias + upscaler MipBias via SampleGrad derivative scaling
		// so grazing sub-pixel FFT ripples pre-filter smoothly without TAA firefly shimmer.
		const float mipScale = exp2(max(SharedData::MipBias + FO4SharedData::WaterNormalMipBias, 0.0));
		const float2 ddxGrad = a_ddxRelUnits * mipScale;
		const float2 ddyGrad = a_ddyRelUnits * mipScale;

		float2 totalSlope = 0.0;
		if (w0 > 1e-4) {
			const float2 uv0 = WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, kInvDomainUnits.x);
			const float2 s0 = a_explicitLod0 ?
			                      WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(uv0, 0.0), 0.0).xy :
			                      WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(uv0, 0.0), ddxGrad * kInvDomainUnits.x, ddyGrad * kInvDomainUnits.x).xy;
			totalSlope += s0 * w0;
		}
		if (w1 > 1e-4) {
			const float2 uv1 = WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, kInvDomainUnits.y);
			const float2 s1 = a_explicitLod0 ?
			                      WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(uv1, 1.0), 0.0).xy :
			                      WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(uv1, 1.0), ddxGrad * kInvDomainUnits.y, ddyGrad * kInvDomainUnits.y).xy;
			totalSlope += s1 * w1;
		}
		if (w2 > 1e-4) {
			const float2 uv2 = WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, kInvDomainUnits.z);
			const float2 s2 = a_explicitLod0 ?
			                      WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(uv2, 2.0), 0.0).xy :
			                      WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(uv2, 2.0), ddxGrad * kInvDomainUnits.z, ddyGrad * kInvDomainUnits.z).xy;
			totalSlope += s2 * w2;
		}

		// Add full-field physical raindrop ripples on close/mid water surfaces (outside LOD).
		if (!a_isLod) {
			totalSlope += EvaluateRainRipples(worldM, a_distM, a_isInterior);
		}

		return totalSlope;
	}

	float3 ComputeNormal(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float2 a_ddxRelUnits,
		float2 a_ddyRelUnits,
		float a_distM,
		float a_maxDepthUnits,
		float a_shoreAlpha,
		float a_vertDepthM,
		bool a_isInterior,
		bool a_isLod,
		bool a_explicitLod0)
	{
		const float2 slope = SampleWaveSlope(
			a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, a_ddxRelUnits, a_ddyRelUnits, a_distM,
			a_maxDepthUnits, a_shoreAlpha, a_vertDepthM, a_isInterior, a_isLod, a_explicitLod0);
		return normalize(float3(-slope.x, -slope.y, 1.0));
	}
}

#endif
