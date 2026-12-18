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
	static const uint kFlagWaterFlow = 1u << 2;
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

	bool IsFlowEnabled()
	{
		return (FO4SharedData::WaterEffectsFlags & kFlagWaterFlow) != 0u;
	}

	// Precision-safe periodic world UV in [0, 1)+small offset so distant world coordinates stay jitter-free.
	float2 WorldWaveUv(float2 a_relWorldUnits, float2 a_posAdjustUnits, float a_invDomainUnits)
	{
		return frac(a_posAdjustUnits * a_invDomainUnits) + a_relWorldUnits * a_invDomainUnits;
	}

	// Smooth world-space value noise in [0, 1] for spatially coherent dual-phase flow jitter
	// (avoids per-pixel grain while breaking uniform global cycle pulsing; Vlachos SIGGRAPH 2010).
	float SmoothFlowNoise(float2 a_worldM)
	{
		const float2 p = a_worldM * 0.14;
		const float2 i = floor(p);
		const float2 f = frac(p);
		const float2 u = f * f * (3.0 - 2.0 * f);
		const float a = frac(sin(dot(i + float2(0.0, 0.0), float2(127.1, 311.7))) * 43758.5453);
		const float b = frac(sin(dot(i + float2(1.0, 0.0), float2(127.1, 311.7))) * 43758.5453);
		const float c = frac(sin(dot(i + float2(0.0, 1.0), float2(127.1, 311.7))) * 43758.5453);
		const float d = frac(sin(dot(i + float2(1.0, 1.0), float2(127.1, 311.7))) * 43758.5453);
		return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
	}

	// Compute world-space river/coastal flow velocity (m/s) with real-time depth-gradient potential-flow
	// deflection around bridge piers, rocks, sunken vehicles, and curved shorelines (W2.2).
	// a_obsGradWorld: outward world-space depth gradient (points from obstacle/bank into deeper water).
	// a_obsProx: [0..1] obstacle/bank proximity weight (1 right beside obstacle, 0 in open deep water).
	float2 ComputeFlowVelocity(
		float2 a_worldM,
		float a_maxDepthM,
		float2 a_obsGradWorld,
		float a_obsProx,
		bool a_isInterior,
		out float a_wakeBoost)
	{
		a_wakeBoost = 0.0;
		if (a_isInterior)
			return 0.0;

		// Base current direction follows physical 10 m wind direction when present, with a gentle
		// default SE/SW downstream channel direction in calm air.
		const float2 windXY = FO4SharedData::WeatherWindState.xy;
		const float windLen = length(windXY);
		const float2 baseDir = (windLen > 0.25) ? (windXY / windLen) : float2(0.78, -0.62);

		// Creeks/rivers carry brisk visible current (~0.75 m/s); open ocean keeps a subtle coastal drift (~0.20 m/s)
		// so dispersive multi-directional ocean swells stay dominant.
		const float riverMask = 1.0 - smoothstep(4.2, 6.2, a_maxDepthM);
		const float baseSpeed = lerp(0.20, 0.78, riverMask);
		float2 vel = baseDir * baseSpeed;

		// 2D potential-flow deflection around emergent/shallow obstacles using real-time depth gradient.
		const float gradLen = length(a_obsGradWorld);
		const float deflectW = saturate(a_obsProx) * saturate(gradLen * 1.35);
		if (deflectW > 1e-3 && gradLen > 1e-4) {
			const float2 obsN = a_obsGradWorld / gradLen;
			const float vn = dot(vel, obsN);
			// Cancel normal velocity penetrating the pier/rock so streamlines curve smoothly around both sides.
			vel -= obsN * (vn * 0.92 * deflectW);

			// Bernoulli flank acceleration (potential flow speeds up around cylinder sides) + subtle wake curl.
			const float align = dot(baseDir, obsN);
			const float flank = (1.0 - abs(align)) * deflectW;
			vel *= (1.0 + 0.42 * flank);

			// Symmetry-breaking tangent nudge on direct head-on stagnation face + gentle lee wake eddy.
			const float2 obsT = float2(-obsN.y, obsN.x);
			const float sideSign = (sin(a_worldM.x * 0.55 + a_worldM.y * 0.55) >= 0.0) ? 1.0 : -1.0;
			const float headOn = saturate(-align - 0.55) * deflectW;
			const float leeWake = saturate(align - 0.25) * deflectW;
			vel += obsT * (baseSpeed * (0.35 * headOn * sideSign + 0.28 * leeWake * sin(SharedData::Timer * 1.4 + a_worldM.x * 0.9)));

			// Ripple disturbance energy around piers/boulders (feeds stronger local chop on flanks/bow).
			a_wakeBoost = deflectW * (0.30 + 0.45 * saturate(-align + 0.35));
		}

		return vel;
	}

	// Sample one FFT cascade with Vlachos (2010) dual-phase flow advection + Heitz & Neyret (2018)
	// variance-preserving blending (eliminates the 0.5-phase contrast breathing pulse).
	float2 SampleFlowAdvectedCascade(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float2 a_ddxGradUnits,
		float2 a_ddyGradUnits,
		float a_invDomainUnits,
		float a_slice,
		float2 a_flowVelMps,
		float a_phase0,
		float a_phase1,
		float a_blend,
		float a_varNorm,
		float a_cycleSec,
		bool a_explicitLod0)
	{
		const float invDomainM = a_invDomainUnits / kUnitsToMeters;
		const float2 baseUv = WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, a_invDomainUnits);
		const float2 uv0 = baseUv - a_flowVelMps * ((a_phase0 - 0.5) * a_cycleSec * invDomainM);
		const float2 uv1 = baseUv - a_flowVelMps * ((a_phase1 - 0.5) * a_cycleSec * invDomainM);

		const float2 s0 = a_explicitLod0 ?
		                      WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(uv0, a_slice), 0.0).xy :
		                      WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(uv0, a_slice), a_ddxGradUnits * a_invDomainUnits, a_ddyGradUnits * a_invDomainUnits).xy;
		const float2 s1 = a_explicitLod0 ?
		                      WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(uv1, a_slice), 0.0).xy :
		                      WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(uv1, a_slice), a_ddxGradUnits * a_invDomainUnits, a_ddyGradUnits * a_invDomainUnits).xy;

		return lerp(s0, s1, a_blend) * a_varNorm;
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
	// optional W2.2 dual-phase FlowMap advection + depth-gradient obstacle deflection,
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
		float2 a_obsGradWorld,
		float a_obsProx,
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

		const bool useFlow = IsFlowEnabled() && !a_isInterior && !a_isLod && (a_distM < 130.0);
		float2 flowVel = 0.0;
		float flowPhase0 = 0.0;
		float flowPhase1 = 0.5;
		float flowBlend = 0.0;
		float flowVarNorm = 1.0;
		const float kFlowCycle = 3.2;
		if (useFlow) {
			float wakeBoost = 0.0;
			flowVel = ComputeFlowVelocity(worldM, maxDepthM, a_obsGradWorld, a_obsProx, a_isInterior, wakeBoost);
			// Boost fine ripple detail subtly around pier/rock bow wakes where flow deflects.
			w2 *= (1.0 + wakeBoost * (1.0 - smoothstep(20.0, 75.0, a_distM)));
			const float pNoise = SmoothFlowNoise(worldM);
			flowPhase0 = frac(SharedData::Timer / kFlowCycle + pNoise);
			flowPhase1 = frac(flowPhase0 + 0.5);
			flowBlend = abs(2.0 * flowPhase0 - 1.0);
			flowVarNorm = rsqrt(max(flowBlend * flowBlend + (1.0 - flowBlend) * (1.0 - flowBlend), 0.25));
		}

		float2 totalSlope = 0.0;
		if (w0 > 1e-4) {
			const float2 uv0 = WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, kInvDomainUnits.x);
			const float2 s0 = a_explicitLod0 ?
			                      WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(uv0, 0.0), 0.0).xy :
			                      WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(uv0, 0.0), ddxGrad * kInvDomainUnits.x, ddyGrad * kInvDomainUnits.x).xy;
			totalSlope += s0 * w0;
		}
		if (w1 > 1e-4) {
			float2 s1;
			if (useFlow) {
				s1 = SampleFlowAdvectedCascade(
					a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, ddxGrad, ddyGrad, kInvDomainUnits.y, 1.0,
					flowVel * 0.45, flowPhase0, flowPhase1, flowBlend, flowVarNorm, kFlowCycle, a_explicitLod0);
			} else {
				const float2 uv1 = WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, kInvDomainUnits.y);
				s1 = a_explicitLod0 ?
				         WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(uv1, 1.0), 0.0).xy :
				         WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(uv1, 1.0), ddxGrad * kInvDomainUnits.y, ddyGrad * kInvDomainUnits.y).xy;
			}
			totalSlope += s1 * w1;
		}
		if (w2 > 1e-4) {
			float2 s2;
			if (useFlow) {
				s2 = SampleFlowAdvectedCascade(
					a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, ddxGrad, ddyGrad, kInvDomainUnits.z, 2.0,
					flowVel, flowPhase0, flowPhase1, flowBlend, flowVarNorm, kFlowCycle, a_explicitLod0);
			} else {
				const float2 uv2 = WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, kInvDomainUnits.z);
				s2 = a_explicitLod0 ?
				         WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(uv2, 2.0), 0.0).xy :
				         WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(uv2, 2.0), ddxGrad * kInvDomainUnits.z, ddyGrad * kInvDomainUnits.z).xy;
			}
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
		float2 a_obsGradWorld,
		float a_obsProx,
		bool a_isInterior,
		bool a_isLod,
		bool a_explicitLod0)
	{
		const float2 slope = SampleWaveSlope(
			a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, a_ddxRelUnits, a_ddyRelUnits, a_distM,
			a_maxDepthUnits, a_shoreAlpha, a_vertDepthM, a_obsGradWorld, a_obsProx, a_isInterior, a_isLod, a_explicitLod0);
		return normalize(float3(-slope.x, -slope.y, 1.0));
	}
}

#endif
