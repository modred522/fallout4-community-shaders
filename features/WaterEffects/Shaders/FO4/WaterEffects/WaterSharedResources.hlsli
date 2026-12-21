// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_SHARED_RESOURCES_HLSLI
#define FO4_WATER_EFFECTS_SHARED_RESOURCES_HLSLI

// Stage W3D: Canonical globally-bound GPU water wave/hydrology SRVs and single unified physical
// underwater optical model shared across WaterWaves, PhysicalCaustics (DFLight), Atmosphere Fog
// (DFComposite / forward layers), and Water.hlsl (BSWATER_SURFACE UNDERWATER) — guarantees zero
// register collisions and bit-identical underwater horizon convergence (Iron Rule #4: one model).

#include "FO4/FO4ShaderData.hlsli"
#include "FO4/WaterEffects/WaterFlags.hlsli"

// Canonical names matching src/Render/SubstrateSlots.h (kWaterWaveSlot t67-t68, kWaterHydroSlot t113-t115).
//   t113: WaterHydroMap   (R=shoreDistM, GB=offshoreNormalXY, A=openSeaFetch)
//   t114: WaterFlowMap    (RG=downstream river velocity m/s, B=riverTurbulence [0..1], A=riffleMask [0..1])
//   t115: WaterHydroInput (R=signed TESObjectLAND water depth m, G=cellOpenSeaFetch, B=macroGeoPotential, A=hasMacroFlow)
Texture2DArray<float4> WaterWaveDisplacement : register(t67);
Texture2DArray<float4> WaterWaveDerivatives : register(t68);
Texture2D<float4> WaterHydroMap : register(t113);
Texture2D<float4> WaterFlowMap : register(t114);
Texture2D<float4> WaterHydroInput : register(t115);

namespace WaterUnderwater
{
	static const float kUnitsToMeters = WaterFlags::kUnitsToMeters;
	static const float kInvOceanDomainUnits = WaterFlags::kInvDomainUnits.x;

	bool HasHydroMap()
	{
		return WaterFlags::HasHydroMap();
	}

	// Sample view-independent world-space TESObjectLAND water depth (meters, >= 0) from WaterHydroInput (t115.r).
	// Shared 1:1 across DS displacement, PS wave slopes/heights, shoreline waves, and open-ocean foam depth gates.
	bool TrySampleWorldLandDepthM(SamplerState a_clampSampler, float2 a_relWorldUnits, float2 a_posAdjustUnits, out float a_outDepthM)
	{
		a_outDepthM = 8.0;
		if (!HasHydroMap())
			return false;
		const float2 absPos = a_relWorldUnits + a_posAdjustUnits;
		const float2 huv = (absPos - FO4SharedData::WaterHydroOriginAndExtent.xy) *
		                   FO4SharedData::WaterHydroOriginAndExtent.z;
		if (any(huv < 0.0) || any(huv > 1.0))
			return false;
		a_outDepthM = max(WaterHydroInput.SampleLevel(a_clampSampler, clamp(huv, 0.004, 0.996), 0.0).r, 0.0);
		return true;
	}

	// Single shared ocean-form material mask aligned with cs::engine::IsOpenOceanWaterForm
	// (maxDepth > 1800 units = 25.71 m, silt < 0.80; empirical estimate matching Fallout4.esm WATR).
	// When WaterHydroMap is active inside the loaded 5x5 grid, a_openSeaFetch is already strictly
	// gated by C++ IsOpenOceanWaterForm + 16-ray fetch; this mask provides identical classification
	// for distant LOD meshes and optical material transitions.
	float ComputeOceanMask(float a_rawMaxDepthM, float a_siltAmount, bool a_isInterior, float a_openSeaFetch = -1.0)
	{
		if (a_isInterior)
			return 0.0;
		const float fetch = (a_openSeaFetch >= 0.0) ? saturate(a_openSeaFetch) : saturate(FO4SharedData::WaterOpenSeaFetch);
		const float formMask = (a_rawMaxDepthM > (1800.0 * kUnitsToMeters) && saturate(a_siltAmount) < 0.80) ? 1.0 : 0.0;
		return formMask * fetch;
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
		const uint reqFlags = WaterFlags::kFlagDynamicWaves | WaterFlags::kFlagOceanDisplacement;
		if (SharedData::InInterior || a_openFetch <= 0.05 || !WaterFlags::HasAllFlags(reqFlags))
			return 0.0;

		float coastCalm = 1.0;
		if (WaterFlags::IsShorelineReady()) {
			const float2 absPos = a_relWorldXY + a_posAdjustXY;
			const float2 huv = (absPos - FO4SharedData::WaterHydroOriginAndExtent.xy) *
			                   FO4SharedData::WaterHydroOriginAndExtent.z;
			if (all(huv >= 0.0) && all(huv <= 1.0)) {
				const float shoreDistM = WaterHydroMap.SampleLevel(a_clampSampler, clamp(huv, 0.004, 0.996), 0.0).r;
				coastCalm = WaterFlags::ComputeCoastlineCalm(shoreDistM);
			}
		}

		// Wrap-safe periodic UV in [0, 1) at mip 0 with shared SwellGroupEnvelope (0.78..1.22).
		const float2 worldM = (a_relWorldXY + a_posAdjustXY) * kUnitsToMeters;
		const float swellEnv = WaterFlags::SwellGroupEnvelope(worldM, SharedData::Timer);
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
