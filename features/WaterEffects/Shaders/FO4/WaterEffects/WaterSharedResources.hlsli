// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_SHARED_RESOURCES_HLSLI
#define FO4_WATER_EFFECTS_SHARED_RESOURCES_HLSLI

// Stage W3D: Canonical globally-bound GPU water wave/hydrology SRVs and single unified physical
// underwater optical model shared across WaterWaves, PhysicalCaustics (DFLight), Atmosphere Fog
// (DFComposite / forward layers), and Water.hlsl (BSWATER_SURFACE UNDERWATER) — guarantees zero
// register collisions and bit-identical underwater horizon convergence (Iron Rule #4: one model).

#include "FO4/FO4ShaderData.hlsli"

// Canonical names matching src/Render/SubstrateSlots.h (kWaterWaveSlot t67-t68, kWaterHydroSlot t113-t114).
// Note: In BSWATER_DOMAIN_SHADER, WaterEffects::BindWaterTessellation binds _hydroInput (R=signedDepthM,
// G=cellOpenSeaFetch) to t114 so DS_Main reads view-independent TESObjectLAND water depth via WaterFlowMap.r.
Texture2DArray<float4> WaterWaveDisplacement : register(t67);
Texture2DArray<float4> WaterWaveDerivatives : register(t68);
Texture2D<float4> WaterHydroMap : register(t113);
Texture2D<float2> WaterFlowMap : register(t114);

namespace WaterUnderwater
{
	static const uint kFlagPhysicalWater = 1u << 0;
	static const uint kFlagDynamicWaves = 1u << 1;
	static const uint kFlagOceanDisplacement = 1u << 3;
	static const uint kFlagShorelineReady = (1u << 7) | (1u << 8);
	static const uint kFlagHydroMapReady = 1u << 11;
	static const float kUnitsToMeters = 0.0142857;
	static const float kInvOceanDomainUnits = kUnitsToMeters / 64.0;

	bool HasHydroMap()
	{
		return (FO4SharedData::WaterEffectsFlags & kFlagHydroMapReady) != 0u &&
		       FO4SharedData::WaterHydroOriginAndExtent.w > 0.5;
	}

	// Pixel-exact world-space open-sea fetch from WaterHydroMap (t113.a), falling back to 5x5 cell mask.
	float SampleOpenSeaFetch(SamplerState a_sampler, float2 a_relWorldXY, float2 a_posAdjustXY)
	{
		if (SharedData::InInterior)
			return 0.0;
		const float2 absPos = a_relWorldXY + a_posAdjustXY;
		if (HasHydroMap()) {
			const float2 uv = (absPos - FO4SharedData::WaterHydroOriginAndExtent.xy) *
			                  FO4SharedData::WaterHydroOriginAndExtent.z;
			if (all(uv >= 0.0) && all(uv <= 1.0)) {
				return saturate(WaterHydroMap.SampleLevel(a_sampler, clamp(uv, 0.004, 0.996), 0.0).a);
			}
		}
		const int2 cellInt = int2(floor(absPos / 4096.0) - floor(a_posAdjustXY / 4096.0)) + 2;
		if (cellInt.x >= 0 && cellInt.x < 5 && cellInt.y >= 0 && cellInt.y < 5) {
			return ((FO4SharedData::WaterCellOceanMask & (1u << uint(cellInt.x + cellInt.y * 5))) != 0u) ? 1.0 : 0.0;
		}
		// Distant pixels beyond the loaded 5x5 grid inherit the regional water-body fetch so distant
		// underwater LOD horizons converge seamlessly with the local ocean optical model.
		return saturate(FO4SharedData::WaterOpenSeaFetch);
	}

	// Sample live 3D ocean wave elevation (meters above mean sea level) from 512x512 WaterWaveDisplacement Slice 0
	// so half-submerged waterline meniscus (PPM_EasyWaterscapeUnderwater:22-27) tracks real 3D undulating waves.
	float SampleLiveWaveHeightM(SamplerState a_clampSampler, float2 a_relWorldXY, float2 a_posAdjustXY, float a_openFetch)
	{
		const uint reqFlags = kFlagDynamicWaves | kFlagOceanDisplacement;
		if (SharedData::InInterior || a_openFetch <= 0.05 || (FO4SharedData::WaterEffectsFlags & reqFlags) != reqFlags)
			return 0.0;

		float coastCalm = 1.0;
		if ((FO4SharedData::WaterEffectsFlags & kFlagShorelineReady) == kFlagShorelineReady && HasHydroMap()) {
			const float2 absPos = a_relWorldXY + a_posAdjustXY;
			const float2 huv = (absPos - FO4SharedData::WaterHydroOriginAndExtent.xy) *
			                   FO4SharedData::WaterHydroOriginAndExtent.z;
			if (all(huv >= 0.0) && all(huv <= 1.0)) {
				const float shoreDistM = WaterHydroMap.SampleLevel(a_clampSampler, clamp(huv, 0.004, 0.996), 0.0).r;
				coastCalm = lerp(0.08, 1.0, smoothstep(14.0, 46.0, shoreDistM));
			}
		}

		// Wrap-safe periodic UV in [0, 1) at mip 0 with exact DS_Main SwellGroupEnvelope (0.78..1.22).
		const float2 worldM = (a_relWorldXY + a_posAdjustXY) * kUnitsToMeters;
		const float t = SharedData::Timer;
		const float2 p0 = worldM * (6.2831853 / 431.0) + float2(t * 0.045, t * 0.025);
		const float2 p1 = float2(worldM.x * 0.7986 - worldM.y * 0.6018, worldM.x * 0.6018 + worldM.y * 0.7986) *
		                      (6.2831853 / 691.0) -
		                  float2(t * 0.032, -t * 0.018);
		const float swellEnv = 1.0 + 0.11 * (sin(p0.x) * cos(p0.y) + sin(p1.x) * cos(p1.y));
		const float2 waveUv = frac(frac(a_posAdjustXY * kInvOceanDomainUnits) + a_relWorldXY * kInvOceanDomainUnits);
		const float rawZ = WaterWaveDisplacement.SampleLevel(a_clampSampler, float3(waveUv, 0.0), 0.0).z;
		return rawZ * (a_openFetch * coastCalm * swellEnv);
	}

	// Single unified physical underwater volume scattering & spectral Beer-Lambert extinction model
	// shared 1:1 between Atmosphere::TryApplyPhysicalUnderwater (Fog.hlsli) and BSWATER_SURFACE UNDERWATER (Water.hlsl).
	// Calibrated directly to UE 5.7 L_Example_Underwater_BETA (07_underwater_full_forward.png & PPM_EasyWaterscapeUnderwater):
	//   - Sun-facing turquoise-cyan forward-scatter glow vs away deep marine teal-blue
	//   - Strictly lit by physical sun/moon/sky/lightning (pitch dark at night, zero self-illumination)
	//   - Exact optical match eliminates the shallow-angle underwater ceiling horizon contrast seam.
	void EvaluateOpticalModel(
		float3 a_viewDir,
		float3 a_sunDir,
		float3 a_sunIrrad,
		float3 a_moonIrrad,
		float3 a_skyIrrad,
		float3 a_lightningIrrad,
		float a_camSubM,
		float a_openFetch,
		float3 a_inlandTint,
		out float3 a_outInscatter,
		out float3 a_outExtinction)
	{
		const float sunAlign = pow(saturate(dot(a_viewDir, a_sunDir) * 0.5 + 0.5), 4.5);
		// PPM_EasyWaterscapeUnderwater DarkenDepth: smooth attenuation with camera submersion depth.
		const float depthDarken = exp(-max(a_camSubM, 0.0) * 0.052);

		// Calibrated to UE 5.7 L_Example_Underwater_BETA (07_underwater_full_forward.png):
		// rich luminous marine turquoise-teal under daylight while scaling 100% linearly with
		// physical sun/moon/sky/lightning irradiance (dark navy at night, zero self-illumination).
		const float3 oceanAwayAlbedo = float3(0.016, 0.195, 0.255);
		const float3 oceanSunAlbedo = float3(0.062, 0.425, 0.450);
		const float3 inlandTint = clamp(a_inlandTint, 0.03, 0.55);
		const float3 inlandAwayAlbedo = inlandTint * float3(0.35, 0.55, 0.48);
		const float3 inlandSunAlbedo = inlandTint * float3(0.75, 1.05, 0.85);

		const float3 oceanScatter = lerp(oceanAwayAlbedo, oceanSunAlbedo, sunAlign);
		const float3 inlandScatter = lerp(inlandAwayAlbedo, inlandSunAlbedo, sunAlign);
		const float3 scatterAlbedo = lerp(inlandScatter, oceanScatter, saturate(a_openFetch));

		const float3 uwLight = (a_sunIrrad * (0.30 + 0.90 * sunAlign) +
								   a_moonIrrad * 0.20 +
								   a_skyIrrad * 0.48 +
								   a_lightningIrrad * 0.45) *
		                       depthDarken;
		a_outInscatter = uwLight * scatterAlbedo;
		a_outExtinction = lerp(float3(0.48, 0.28, 0.24), float3(0.26, 0.092, 0.065), saturate(a_openFetch));
	}
}

#endif
