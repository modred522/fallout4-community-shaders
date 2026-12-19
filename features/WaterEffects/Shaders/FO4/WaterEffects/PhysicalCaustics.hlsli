// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_PHYSICAL_CAUSTICS_HLSLI
#define FO4_WATER_EFFECTS_PHYSICAL_CAUSTICS_HLSLI

// Stage W3.3: Physical Shallow-Water Chromatic Caustics
// References:
//   - William Faucher, EasyWaterscape (UE 5.7): M_EasyWaterscape_Master_01 Motion_2WayChaos + T_Caustics_01
//     (bound at kWaterCausticsSlot t65 as WaterCausticsEW.dds when PhysicalCaustics is active).
//   - Physical improvements over EasyWaterscape's unattenuated screen-space decal:
//     1) Snell-refracted sun/moon projection onto true submerged seabed world coordinates;
//     2) Exponential Beer-Lambert depth extinction & progressive deep-water defocus (crisp in 0.15-3.0 m shallow
//        beaches, creeks, and pools; completely extinguished in deep ocean so noon top-down views never over-brighten);
//     3) Grazing sun-elevation Fresnel transmission falloff & energy-conserving modulation strictly driven by DFLight's
//        shadowed directional sun/moon light (zero caustics in shadow, overcast storms, or pitch-black night).

#include "FO4/FO4ShaderData.hlsli"

namespace PhysicalCaustics
{
	static const uint kFlagPhysicalCaustics = 1u << 9;
	static const float kUnitsToMeters = 0.0142857;

	bool IsEnabled()
	{
		return (FO4SharedData::WaterEffectsFlags & kFlagPhysicalCaustics) != 0u;
	}

	bool IsCellOceanAt(float2 a_relWorldXY)
	{
		if (SharedData::InInterior)
			return false;
		const float2 absPos = a_relWorldXY + FrameBuffer::CameraPosAdjust.xy;
		const int2 cellInt = int2(floor(absPos / 4096.0) - floor(FrameBuffer::CameraPosAdjust.xy / 4096.0)) + 2;
		if (cellInt.x < 0 || cellInt.x >= 5 || cellInt.y < 0 || cellInt.y >= 5)
			return false;
		const uint tile = uint(cellInt.x + cellInt.y * 5);
		return (FO4SharedData::WaterCellOceanMask & (1u << tile)) != 0u;
	}

	float SampleLayer(float2 a_uv, float a_mipBias)
	{
		return WaterCaustics.SampleBias(SampColorSampler, a_uv, SharedData::MipBias + a_mipBias).r;
	}

	// EasyWaterscape Motion_2WayChaos with depth-scaled RGB refractive dispersion.
	float3 Sample2WayChaosDispersed(float2 a_uv, float2 a_windDir, float a_timeSec, float2 a_dispOffset, float a_mipBias)
	{
		const float2 driftA = float2(a_windDir.x * 0.075 - a_windDir.y * 0.045, a_windDir.y * 0.075 + a_windDir.x * 0.045) * a_timeSec;
		const float2 driftB = float2(-a_windDir.x * 0.055 - a_windDir.y * 0.065, -a_windDir.y * 0.055 + a_windDir.x * 0.065) * a_timeSec;

		const float2 uvA = a_uv + driftA;
		const float2 uvB = (a_uv + float2(0.4181, 0.3548)) * 0.78 + driftB;

		const float gA = SampleLayer(uvA, a_mipBias);
		const float gB = SampleLayer(uvB, a_mipBias);
		const float rA = SampleLayer(uvA - a_dispOffset * 0.8, a_mipBias);
		const float rB = SampleLayer(uvB - a_dispOffset * 0.8, a_mipBias);
		const float bA = SampleLayer(uvA + a_dispOffset, a_mipBias);
		const float bB = SampleLayer(uvB + a_dispOffset, a_mipBias);

		// Interference combination produces crisp focusing filaments with dark intervening cells.
		const float3 cA = float3(rA, gA, bA);
		const float3 cB = float3(rB, gB, bB);
		return saturate(min(cA, cB) * 1.45 + (cA * cB) * 0.85);
	}

	// Compute energy-conserving directional light caustics multiplier for a submerged world position.
	float3 Compute(float4 a_waterData, float3 a_worldPosition, float2 a_pixelPos)
	{
		const float submersionUnits = a_waterData.w - a_worldPosition.z;
		const float submersionM = submersionUnits * kUnitsToMeters;

		// Prepare quad-continuous world UV before branching so implicit derivatives stay seam-free at waterlines.
		const float3 lightDir = normalize(SharedData::DirLightDirection.xyz + float3(0.0, 0.0, 1e-4));
		const float lightUp = saturate(lightDir.z);
		// Snell refraction into water (eta = 1/1.333): light bends steeper toward vertical inside water.
		const float2 refrXY = lightDir.xy * (1.0 / 1.333);
		const float refrZ = sqrt(max(1.0 - dot(refrXY, refrXY), 0.12));
		const float2 surfaceHitXY = a_worldPosition.xy + (refrXY / refrZ) * max(submersionUnits, 0.0);

		const float2 worldM = (surfaceHitXY + FrameBuffer::CameraPosAdjust.xy) * kUnitsToMeters;
		const float2 quadPixel = Math::QuadPixel(a_pixelPos);
		const float2 baseUv = worldM * 0.34;  // ~2.9 m primary caustic cell web (matches EasyWaterscape CausticsTiling)
		const float2 wrappedUv = baseUv - Math::QuadReadTopLeft(floor(baseUv), quadPixel);

		if (submersionM <= 0.01 || submersionM > 14.0)
			return 1.0.xxx;

		// Waterline entry ramp: light needs ~10-20 cm of depth to focus into sharp caustic filaments.
		const float shallowRamp = smoothstep(0.02, 0.20, submersionM);
		// Grazing sun elevation transmission (low sun reflects off water via Fresnel, leaving faint underwater caustics).
		const float sunElevMask = SharedData::InInterior ? 0.75 : smoothstep(0.04, 0.28, lightUp);
		// Exponential Beer-Lambert extinction + progressive water-clarity attenuation:
		//   Clear ocean beaches: k = 0.42 m^-1 (crisp 0.2-2.8 m, invisible > 6 m deep ocean)
		//   Inland rivers/creeks: k = 0.65 m^-1 (crisp on shallow pebbles 0.15-1.8 m, smooth fade by 3.5 m)
		const bool isOcean = IsCellOceanAt(a_worldPosition.xy);
		const float extRate = SharedData::InInterior ? 0.48 : (isOcean ? 0.42 : 0.65);
		const float depthExtinction = exp(-submersionM * extRate);
		const float distM = length(a_worldPosition) * kUnitsToMeters;
		const float viewDistFade = 1.0 - smoothstep(28.0, 62.0, distM);

		const float strength = shallowRamp * sunElevMask * depthExtinction * viewDistFade;
		if (strength <= 1e-3)
			return 1.0.xxx;

		const float2 windXY = FO4SharedData::WeatherWindState.xy;
		const float windLen = length(windXY);
		const float2 windDir = (windLen > 0.25) ? (windXY / windLen) : float2(0.8660254, 0.5);
		const float t = SharedData::Timer;

		// Subtle refractive wave-focusing distortion + progressive deep-water optical defocus (mip bias).
		const float depthBlurMip = saturate((submersionM - 0.45) / 3.5) * 2.1;
		const float2 dispOffset = windDir * (0.014 * smoothstep(0.10, 1.80, submersionM));
		const float3 rawCaustics = Sample2WayChaosDispersed(wrappedUv, windDir, t, dispOffset, depthBlurMip);
		const float3 shaped = pow(max(rawCaustics, 0.0), 1.15);

		// Energy-conserving modulation around 1.0: shadowed troughs (~0.58x) focus into bright turquoise filaments (~1.95x).
		const float3 causticsMod = 0.58 + shaped * 1.48;
		return lerp(1.0.xxx, causticsMod, strength);
	}
}

#endif
