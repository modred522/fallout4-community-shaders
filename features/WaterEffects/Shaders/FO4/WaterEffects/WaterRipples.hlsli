// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_WATER_RIPPLES_HLSLI
#define FO4_WATER_EFFECTS_WATER_RIPPLES_HLSLI

// Stage R1: World-Space 512x512 GPU 2D Interactive Wading Ripples Consumer (FluidFlux MF_SurfaceFluxInteraction).
// Samples WaterInteractionMap (t116: RG = exact metric slope dH/dx, dH/dy; B = height m; A = wakeFoam [0..1])
// anchored to integer-texel world coordinates (FO4SharedData::WaterRippleOriginAndInvSize) — 100% decoupled
// from camera orientation and Bethesda's frustum-culled WADING displacement patch.

#include "FO4/FO4ShaderData.hlsli"
#include "FO4/WaterEffects/WaterFlags.hlsli"

Texture2D<float4> WaterInteractionMap : register(t116);

namespace WaterRipples
{
	struct InteractionSample
	{
		float2 slopeXY;
		float heightM;
		float wakeFoam;
	};

	bool IsEnabled()
	{
		return WaterFlags::HasFlag(WaterFlags::kFlagInteractiveRipples) &&
		       FO4SharedData::WaterRippleOriginAndInvSize.w > 0.5;
	}

	// Sample world-space wading ripple slope, height, and persistent wakeFoam with smooth border fade
	// and open-ocean sea-state attenuation (100% full strength on rivers, creeks, shallows, and interiors).
	// Safe with both clamp (LinearSampler) and wrap (SampColorSampler) samplers via strict [0.002, 0.998] clamping.
	InteractionSample SampleInteraction(
		SamplerState a_sampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float a_openSeaFetch,
		bool a_isInterior)
	{
		InteractionSample outSample;
		outSample.slopeXY = float2(0.0, 0.0);
		outSample.heightM = 0.0;
		outSample.wakeFoam = 0.0;

		if (!IsEnabled())
			return outSample;

		// Subtract large world anchors before adding camera-relative coordinates for sub-millimeter precision.
		const float2 relOrigin = a_posAdjustUnits - FO4SharedData::WaterRippleOriginAndInvSize.xy;
		const float2 uv = (relOrigin + a_relWorldUnits) * FO4SharedData::WaterRippleOriginAndInvSize.z;
		if (any(uv <= 0.002) || any(uv >= 0.998))
			return outSample;

		const float edgeDist = min(min(uv.x, 1.0 - uv.x), min(uv.y, 1.0 - uv.y));
		const float edgeFade = smoothstep(0.002, 0.10, edgeDist);
		if (edgeFade <= 1e-4)
			return outSample;

		// On deep open ocean under rough/stormy swells, 2 m waves naturally attenuate subtle wading ripples;
		// rivers, creeks, shorelines, and interior pools remain 100% crisp.
		const float seaState = saturate(FO4SharedData::WaterWeatherState.x);
		const float seaAtten = a_isInterior ? 1.0 : lerp(1.0, lerp(0.85, 0.35, seaState), saturate(a_openSeaFetch));
		const float weight = edgeFade * seaAtten;

		const float4 raw = WaterInteractionMap.SampleLevel(a_sampler, clamp(uv, 0.002, 0.998), 0.0);
		outSample.slopeXY = raw.xy * weight;
		outSample.heightM = raw.z * weight;
		outSample.wakeFoam = saturate(raw.w * weight);
		return outSample;
	}
}

#endif
