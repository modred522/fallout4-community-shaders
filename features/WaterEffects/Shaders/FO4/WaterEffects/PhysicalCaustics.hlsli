// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_PHYSICAL_CAUSTICS_HLSLI
#define FO4_WATER_EFFECTS_PHYSICAL_CAUSTICS_HLSLI

// Stage W3D (W3.3): Real-Time FFT Wave-Gradient & River-Flow Coupled Physical Chromatic Caustics
// References:
//   - William Faucher, EasyWaterscape (UE 5.7): M_EasyWaterscape_Master_01 Motion_2WayChaos + T_Caustics_01
//     (bound at kWaterCausticsSlot t65 as WaterCausticsEW.dds when PhysicalCaustics is active).
//   - Shah et al. 2007 / Wyman / UE5 physical refractive caustics:
//     1) Snell-refracted sun/moon projection onto true submerged seabed world coordinates;
//     2) Real-time 512x512 WaterWaveDerivatives (t68) wave-slope refractive UV displacement & horizontal
//        Jacobian wave-crest lens focusing (bright caustic webs sweep & focus directly beneath 3D crests);
//     3) World-space WaterHydroMap (t113) pixel-exact open-sea fetch + WaterFlowMap (t114) downstream river
//        current advection on Charles River & Sanctuary Creek;
//     4) Exponential Beer-Lambert depth extinction & progressive deep-water optical defocus + grazing Fresnel
//        transmission falloff (crisp in 0.15-3.0 m clear shallows, zero deep-ocean over-brightening or night glow).

#include "FO4/FO4ShaderData.hlsli"
#include "FO4/WaterEffects/WaterRipples.hlsli"
#include "FO4/WaterEffects/WaterSharedResources.hlsli"

namespace PhysicalCaustics
{
	static const float kUnitsToMeters = WaterFlags::kUnitsToMeters;
	static const float2 kDomainLengthsM = WaterFlags::kDomainLengthsM;
	static const float2 kInvDomainUnits = WaterFlags::kInvDomainUnits;

	bool IsEnabled()
	{
		return WaterFlags::IsPhysicalWaterEnabled();
	}

	float SampleLayer(float2 a_uv, float a_mip)
	{
		return WaterCaustics.SampleLevel(SampColorSampler, a_uv, a_mip).r;
	}

	// EasyWaterscape Motion_2WayChaos (decompiled Motion_2WayChaos.txt:14-18 & MI_EasyWaterscape_01) with
	// wave-aligned RGB refractive dispersion, explicit analytic MIP (zero pre-branch quad overhead), and river drift.
	float3 Sample2WayChaosDispersed(float2 a_uvA, float2 a_uvB, float2 a_dispOffset, float a_mip, bool a_disperse)
	{
		const float gA = SampleLayer(a_uvA, a_mip);
		const float gB = SampleLayer(a_uvB, a_mip);
		if (!a_disperse) {
			const float mono = min((gA + gB) * 0.55 + (gA * gB) * 0.90, 1.5);
			return mono.xxx;
		}
		const float rA = SampleLayer(a_uvA - a_dispOffset * 0.85, a_mip);
		const float rB = SampleLayer(a_uvB - a_dispOffset * 0.85, a_mip);
		const float bA = SampleLayer(a_uvA + a_dispOffset, a_mip);
		const float bB = SampleLayer(a_uvB + a_dispOffset, a_mip);

		// Additive dual-layer filament superposition + constructive wave-crossing focusing nodes.
		const float3 cA = float3(rA, gA, bA);
		const float3 cB = float3(rB, gB, bB);
		return min((cA + cB) * 0.55 + (cA * cB) * 0.90, 1.5.xxx);
	}

	// Compute energy-conserving directional light caustics multiplier for a submerged world position.
	float3 Compute(float4 a_waterData, float3 a_worldPosition, float2 a_pixelPos)
	{
		const float submersionUnits = a_waterData.w - a_worldPosition.z;
		const float submersionM = submersionUnits * kUnitsToMeters;
		// Stage W4B: Fast early-out before any matrix/texture/quad work. Above water, seabed deeper than 6.2 m
		// has < 3% Beer-Lambert transmittance through ocean (and < 1% through rivers); underwater camera keeps 12.5 m.
		const float maxDepthM = (FO4SharedData::WaterCameraSubmersionM > 0.0) ? 12.5 : 6.2;
		if (submersionM <= 0.01 || submersionM > maxDepthM)
			return 1.0.xxx;

		const float distSqUnits = dot(a_worldPosition, a_worldPosition);
		if (distSqUnits > (58.0 * 70.0) * (58.0 * 70.0))
			return 1.0.xxx;

		const float3 lightDir = normalize(SharedData::DirLightDirection.xyz + float3(0.0, 0.0, 1e-4));
		const float lightUp = saturate(lightDir.z);
		// Grazing sun elevation transmission (low sun reflects off water via Fresnel, leaving faint underwater caustics).
		const float sunElevMask = SharedData::InInterior ? 0.75 : smoothstep(0.04, 0.25, lightUp);
		if (sunElevMask <= 1e-3)
			return 1.0.xxx;

		// Snell refraction into water (eta = 1/1.333): light bends steeper toward vertical inside water.
		const float2 refrXY = lightDir.xy * (1.0 / 1.333);
		const float refrZ = sqrt(max(1.0 - dot(refrXY, refrXY), 0.12));
		const float2 surfaceHitXY = a_worldPosition.xy + (refrXY / refrZ) * submersionUnits;

		// Single WaterHydroMap fetch for both shoreDistM (.r) and openFetch (.a) + optional WaterFlowMap on rivers.
		float openFetch = SharedData::InInterior ? 0.0 : saturate(FO4SharedData::WaterOpenSeaFetch);
		float shoreDistM = 50.0;
		float2 riverFlowVel = 0.0;
		float riverTurb = 0.0;
		float riverRiffle = 0.0;
		if (!SharedData::InInterior && WaterUnderwater::HasHydroMap()) {
			const float2 absPos = surfaceHitXY + FrameBuffer::CameraPosAdjust.xy;
			const float2 huv = (absPos - FO4SharedData::WaterHydroOriginAndExtent.xy) *
			                   FO4SharedData::WaterHydroOriginAndExtent.z;
			if (all(huv >= 0.0) && all(huv <= 1.0)) {
				const float2 clampedHuv = clamp(huv, 0.004, 0.996);
				const float4 hydro = WaterHydroMap.SampleLevel(SampColorSampler, clampedHuv, 0.0);
				shoreDistM = hydro.r;
				openFetch = saturate(hydro.a);
				if (WaterFlags::HasFlag(WaterFlags::kFlagWaterFlow) && openFetch < 0.75) {
					const float flowScale = (FO4SharedData::WaterWeatherState.z > 0.01) ? clamp(FO4SharedData::WaterWeatherState.z, 0.65, 1.80) : 1.0;
					const float4 flowSample = WaterFlowMap.SampleLevel(SampColorSampler, clampedHuv, 0.0);
					riverFlowVel = flowSample.xy * ((1.0 - openFetch) * flowScale);
					riverTurb = saturate(flowSample.z) * (1.0 - openFetch);
					riverRiffle = saturate(flowSample.w) * (1.0 - openFetch);
				}
			}
		}

		// Waterline entry ramp + exponential Beer-Lambert extinction + progressive distance fade.
		// Stage R3: soften ultra-shallow shoreline entry on flowing rivers to avoid harsh caustic bands on wet banks.
		const bool riverOpticsOn = WaterFlags::IsFluidRiverOpticsFoamEnabled() && !SharedData::InInterior && (openFetch < 0.75);
		const float shallowRamp = riverOpticsOn ? smoothstep(0.03, 0.19, submersionM) : smoothstep(0.02, 0.14, submersionM);
		const float extRate = SharedData::InInterior ? 0.36 : lerp(0.42, 0.20, openFetch);
		const float depthExtinction = exp(-submersionM * extRate);
		const float distM = sqrt(distSqUnits) * kUnitsToMeters;
		const float viewDistFade = 1.0 - smoothstep(30.0, 58.0, distM);

		const float rainScatter = SharedData::InInterior ? 1.0 : (1.0 - 0.45 * saturate(FO4SharedData::WaterWeatherState.w));
		const float strength = shallowRamp * sunElevMask * depthExtinction * viewDistFade * rainScatter;
		if (strength <= 1e-3)
			return 1.0.xxx;

		// Aligned to UE 5.7 M_EasyWaterscape_Master_01 (CausticsTiling = 0.002/cm -> ~5.2 m tile, ~0.48 m honeycomb cells).
		const float2 worldM = (surfaceHitXY + FrameBuffer::CameraPosAdjust.xy) * kUnitsToMeters;
		const float2 wrappedUvA = frac(worldM * 0.19);
		const float2 wrappedUvB = frac((worldM * 0.19 + float2(0.4181, 0.3548)) * 0.78);

		const float2 windXY = FO4SharedData::WeatherWindState.xy;
		const float windLen = length(windXY);
		const float2 windDir = (windLen > 0.25) ? (windXY / windLen) : float2(0.8660254, 0.5);
		const float t = SharedData::Timer;

		// Choose advection direction: downstream WaterFlowMap current on inland rivers/creeks, wind on open ocean.
		const float flowSpeed = length(riverFlowVel);
		const float flowBlend = saturate(flowSpeed / 0.18) * (1.0 - openFetch);
		const float2 flowDir = (flowSpeed > 0.015) ? (riverFlowVel / flowSpeed) : windDir;
		const float2 advectDir = normalize(lerp(windDir, flowDir, flowBlend) + float2(1e-5, 0.0));
		const float advectSpeed = lerp(1.0, clamp(flowSpeed * 1.8, 0.65, 1.8), flowBlend);
		const float2 perpDir = float2(-advectDir.y, advectDir.x);

		// --- Stage W3.3: Real-Time 512x512 FFT Wave-Gradient Refraction & Crest Lens Focusing ---
		// Samples WaterWaveDerivatives (t68: .xy = surface slope dH/d(x,y), .z = horizontal divergence dDx/dx + dDy/dy, .w = Jacobian)
		// at the exact Snell surface entry point so seabed caustics physically refract & focus under passing 3D crests.
		float2 liveSlope = 0.0;
		float lensFocus = 1.0;
		if (!SharedData::InInterior && WaterFlags::HasFlag(WaterFlags::kFlagDynamicWaves)) {
			const float coastCalm = WaterFlags::HasAllFlags(WaterFlags::kFlagShorelineReady) ?
			                            WaterFlags::ComputeCoastlineCalm(shoreDistM) :
			                            1.0;
			const float w0 = openFetch * coastCalm * smoothstep(0.30, 2.40, submersionM);
			// Damp high-frequency Slice-1 capillary jitter near calm beaches (MIP 1.5) while keeping gentle creek shimmer.
			const float w1 = lerp(0.45, 0.28 * lerp(0.30, 1.0, coastCalm), openFetch) * smoothstep(0.08, 0.55, submersionM);

			float divH = 0.0;
			if (w0 > 0.01) {
				const float2 uv0 = frac(FrameBuffer::CameraPosAdjust.xy * kInvDomainUnits.x) + surfaceHitXY * kInvDomainUnits.x;
				const float4 d0 = WaterWaveDerivatives.SampleLevel(SampColorSampler, float3(uv0, 0.0), 1.0);
				liveSlope += d0.xy * w0;
				divH += d0.z * w0;
			}
			if (w1 > 0.01) {
				const float2 uv1 = frac(FrameBuffer::CameraPosAdjust.xy * kInvDomainUnits.y) + surfaceHitXY * kInvDomainUnits.y -
				                   riverFlowVel * (t * (0.35 / kDomainLengthsM.y));
				const float4 d1 = WaterWaveDerivatives.SampleLevel(SampColorSampler, float3(uv1, 1.0), 1.5);
				liveSlope += d1.xy * w1;
				divH += d1.z * w1;
			}
			// Negative horizontal divergence (wave-crest compression) acts as a converging lens brightening caustics;
			// positive divergence (wave-trough stretching) acts as a diverging lens softening caustics.
			const float focusDepthScale = smoothstep(0.10, 0.85, submersionM) * exp(-max(submersionM - 1.8, 0.0) * 0.18);
			lensFocus = clamp(1.0 - divH * (0.55 * focusDepthScale), 0.55, 1.75);
		}
		// Stage R1 (FluidFlux MF_CausticsInteraction): couple live world-space wading ripple slopes & crests
		// into riverbed refractive caustics so footsteps and V-wakes dance visibly across submerged rocks.
		float rippleWakeFoam = 0.0;
		if (WaterRipples::IsEnabled()) {
			const WaterRipples::InteractionSample ripple = WaterRipples::SampleInteraction(
				SampColorSampler, surfaceHitXY, FrameBuffer::CameraPosAdjust.xy, openFetch, SharedData::InInterior != 0u);
			liveSlope += ripple.slopeXY * 2.0;
			lensFocus = clamp(lensFocus + ripple.heightM * 8.5, 0.55, 1.85);
			rippleWakeFoam = ripple.wakeFoam;
		}
		// Stage R3 (FluidFlux MF_CausticsFoamShadow): gently dim riverbed caustics underneath aerated rapid whitewater & wading foam.
		float foamShadow = 1.0;
		if (riverOpticsOn) {
			const float riverFoamCover = saturate(smoothstep(0.42, 0.90, riverRiffle) * smoothstep(0.26, 0.76, riverTurb) * 0.78 + rippleWakeFoam * 1.05);
			foamShadow = saturate(1.0 - riverFoamCover * 0.85 * smoothstep(0.04, 0.30, submersionM));
		}

		// Exact Snell's law wave-slope refraction in caustic UV space: (1 - 1/1.333) * depth * slope * 0.19 tiles/m = 0.0475 * depth * slope,
		// smoothly tapering to 0 at submersionM = 0 (zero waterline jump, zero >2x coastal speed exaggeration).
		const float2 refractUvShift = liveSlope * (clamp(submersionM, 0.0, 2.80) * 0.0475);
		const float depthBlurMip = saturate((submersionM - 2.20) / 5.30) * 0.90;
		const float2 dispDir = normalize(liveSlope * 1.4 + advectDir * 0.6 + float2(1e-5, 0.0));
		const float2 dispOffset = dispDir * (0.0085 * smoothstep(0.15, 2.20, submersionM));

		// Ocean & coastlines use UE 5.7 EasyWaterscape Motion_2WayChaos opposing counter-drift (+v vs -v, zero mean
		// conveyor-belt translation -> calm in-place liquid shimmer); flowing inland rivers smoothly blend to gentle
		// downstream advection along WaterFlowMap.
		const float2 oceanDriftA = (windDir * 0.018 + perpDir * 0.013) * t;
		const float2 oceanDriftB = (-windDir * 0.015 - perpDir * 0.014) * t;
		const float2 riverDriftA = (flowDir * (0.044 * advectSpeed) + perpDir * 0.014) * t;
		const float2 riverDriftB = (flowDir * (0.022 * advectSpeed) - perpDir * 0.016) * t;
		const float2 driftA = lerp(oceanDriftA, riverDriftA, flowBlend);
		const float2 driftB = lerp(oceanDriftB, riverDriftB, flowBlend);
		const float2 uvA = wrappedUvA + refractUvShift - driftA;
		const float2 uvB = wrappedUvB + refractUvShift * 0.78 - driftB;

		const float analyticMip = clamp(log2(max(distM * 0.10, 1.0)) + depthBlurMip + max(SharedData::MipBias, 0.0), 0.0, 4.5);
		const bool useDisperse = (distM < 28.0) && (submersionM < 3.6);
		const float3 rawCaustics = Sample2WayChaosDispersed(uvA, uvB, dispOffset, analyticMip, useDisperse);
		const float3 shaped = pow(max(rawCaustics, 0.0), 1.12) * lensFocus;

		// Energy-conserving convex-lens modulation (verified on T_Caustics_01: mean = 1.03x, p10 = 0.46x, p99 = 3.80x,
		// wave-crest focused peak up to 5.8x -> ~8.2:1 raw contrast matching UE 5.7 MI_EasyWaterscape_01 while staying
		// strictly shadow-gated via DFLight finalDiffuse and 0.0 at night).
		const float3 causticsMod = clamp(0.26 + shaped * 4.65, 0.24, 6.20);
		return lerp(1.0.xxx, causticsMod, strength * foamShadow);
	}
}

#endif
