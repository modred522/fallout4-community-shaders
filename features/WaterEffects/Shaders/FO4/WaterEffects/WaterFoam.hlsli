// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_WATER_FOAM_HLSLI
#define FO4_WATER_EFFECTS_WATER_FOAM_HLSLI

// Stage W3C: UE 5.7 EasyWaterscape Source-Faithful Ocean Crest Whitecaps, Coastal Surf Lace & Contact Foam
// Strictly aligned to William Faucher, EasyWaterscape (UE 5.7):
//   - MF_EasyWaterscape_Foam: Lagrangian FFT UV lace tiling (T_FoamTile_01 at ~1.78 m open-sea / ~3.6 m coast),
//     unified foam field driving both crisp white lace filaments and soft tied subsurface bubble veil
//     (SubsurfaceBubblesTint = [0.476, 0.884, 1.0], FoamDetailColorTint = [0.758, 0.846, 1.0]),
//     CrestFoamNormalStrength = 0.25, CoastFoamNormalStrength = 0.50, GlobalFoamRoughness = 0.25.
//   - M_FFTOcean_Foam: Slice 0 .r = RT_FFTOcean_FoamA (open-ocean crest ribbons), .g = RT_FFTOcean_FoamA_Coast
//     (coastal rocky headland / cove persistent surf lace). Zero detached trough bubble blobs, zero Slice 1 dot noise.
//   - Strictly lit by PhysicalWater::WaterLighting (Atmosphere physical sun/moon/sky/lightning — zero night glow).

#include "FO4/FO4ShaderData.hlsli"
#include "FO4/WaterEffects/PhysicalWater.hlsli"
#include "FO4/WaterEffects/WaterWaves.hlsli"

namespace WaterFoam
{
	static const uint kFlagWaterFoam = 1u << 5;
	static const uint kFlagFoamTileReady = 1u << 6;

	// t110: 512x512 R16G16F persistent foam state (Slice 0: .r = RT_FFTOcean_FoamA, .g = RT_FFTOcean_FoamA_Coast)
	// t111: 1024x1024 R8_UNORM EasyWaterscape T_FoamTile_01 high-contrast foam lace texture (guarded by HasFoamTile())
	Texture2DArray<float2> WaterFoamState : register(t110);
	Texture2D<float> WaterFoamTile : register(t111);

	bool IsEnabled()
	{
		return (FO4SharedData::WaterEffectsFlags & kFlagWaterFoam) != 0u;
	}

	bool HasFoamTile()
	{
		return (FO4SharedData::WaterEffectsFlags & kFlagFoamTileReady) != 0u;
	}

	struct FoamEval
	{
		float surfaceMask;    // [0, 1] crisp frothy white foam filaments & breaking crest lip
		float bubbleMask;     // [0, 1] soft submerged aerated bubble mist strictly tied to active foam
		float laceDetail;     // [0, 1] T_FoamTile_01 micro-filament variation
		float3 foamNormal;    // perturbed world-space foam relief normal (T_FoamTile_01_N_02)
		float foamRoughness;  // GlobalFoamRoughness = 0.25 (BP_EasyWaterscape)
	};

	// Sample Slice 0 persistent foam with the exact same Voronoi Cell Bombing UV as WaterWaves::SampleCellBombedSlopeC0
	// so macro ocean whitecap ribbons stay 1:1 locked to 3D wave crests and show zero tiling in aerial views.
	float2 SampleCellBombedFoamC0(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float2 a_ddxGrad,
		float2 a_ddyGrad,
		float a_distM,
		out float2 a_outLagrangianUv)
	{
		const float2 baseUv = WaterWaves::WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, WaterWaves::kInvDomainUnits.x);
		a_outLagrangianUv = baseUv;
		const float2 ddxUv = a_ddxGrad * WaterWaves::kInvDomainUnits.x;
		const float2 ddyUv = a_ddyGrad * WaterWaves::kInvDomainUnits.x;
		const float2 fBase = WaterFoamState.SampleGrad(a_wrapSampler, float3(baseUv, 0.0), ddxUv, ddyUv).xy;
		if (!WaterWaves::HasSurfaceAssets() || a_distM < 45.0)
			return fBase;

		const float distBlend = smoothstep(45.0, 135.0, a_distM);
		const float2 vorUv = baseUv * 0.065;
		const float4 vor = WaterWaves::WaterVoronoiLut.SampleLevel(a_wrapSampler, vorUv, 0.0);
		const float scaleVar = lerp(1.32, 0.72, vor.b);
		const float2 bombUv = baseUv * scaleVar + vor.rg * 0.85;
		const float2 fBomb = WaterFoamState.SampleGrad(a_wrapSampler, float3(bombUv, 0.0), ddxUv, ddyUv).xy;
		return lerp(fBase, lerp(fBase, fBomb, vor.a), distBlend);
	}

	// Sample T_FoamTile_01 locked strictly to undisplaced Lagrangian FFT UV (MF_EasyWaterscape_Foam:37):
	// Gerstner horizontal compression naturally bunches lace tighter on wave crests and stretches it into delicate
	// spider-web filaments across troughs, matching UE 5.7 06_stormysea_crest_closeup.png without artificial UV sliding.
	float SampleLagrangianFoamLace(
		SamplerState a_wrapSampler,
		float2 a_lagrangianUv,
		float a_tiling,
		float a_distM,
		out float2 a_outLaceUv)
	{
		const float2 uv0 = a_lagrangianUv * a_tiling;
		a_outLaceUv = uv0;

		if (HasFoamTile()) {
			const float l0 = WaterFoamTile.Sample(a_wrapSampler, uv0).r;
			if (a_distM < 28.0) {
				// Subtle rotated fine micro-bubble web close to camera eliminates visible repeat without softening filaments.
				const float2 uvFine = float2(uv0.x * 0.7986 - uv0.y * 0.6018, uv0.x * 0.6018 + uv0.y * 0.7986) * 1.95 + float2(0.37, 0.61);
				const float l1 = WaterFoamTile.Sample(a_wrapSampler, uvFine).r;
				const float nearW = 1.0 - smoothstep(10.0, 28.0, a_distM);
				return saturate(lerp(l0, max(l0 * 0.85, l0 * 0.55 + l1 * 0.55), nearW));
			}
			return l0;
		}
		if (WaterWaves::HasSurfaceAssets()) {
			return saturate(WaterWaves::WaterWindNoise.Sample(a_wrapSampler, uv0 * 0.5).b);
		}
		return 0.65;
	}

	// Evaluate unified EasyWaterscape foam coverage (open-ocean crest ribbons + coastal FFT cove surf +
	// 3D Cnoidal breakers + restrained emergent pier/boulder contact) and sculpt with fine T_FoamTile_01 lace.
	FoamEval Evaluate(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float2 a_ddxRelUnits,
		float2 a_ddyRelUnits,
		float3 a_waterNormal,
		float a_distM,
		float a_maxDepthUnits,
		float a_siltAmount,
		float a_vertDepthM,
		float2 a_obsGradWorld,
		float a_obsProx,
		bool a_isInterior,
		bool a_isLod,
		float a_cnoidalBreakingFoam = 0.0,
		float a_coastFftMask = 0.0,
		float a_openSeaFetch = -1.0,
		float a_rawShoreDistM = 60.0)
	{
		FoamEval outFoam;
		outFoam.surfaceMask = 0.0;
		outFoam.bubbleMask = 0.0;
		outFoam.laceDetail = 0.75;
		outFoam.foamNormal = a_waterNormal;
		outFoam.foamRoughness = 0.25;

		if (a_isInterior || (!IsEnabled() && a_cnoidalBreakingFoam <= 1e-3 && a_coastFftMask <= 1e-3))
			return outFoam;

		const float rawMaxDepthM = a_maxDepthUnits * WaterWaves::kUnitsToMeters;
		const float maxDepthM = clamp(rawMaxDepthM, 0.35, 25.0);
		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * WaterWaves::kUnitsToMeters;

		const float2 windXY = FO4SharedData::WeatherWindState.xy;
		const float rawWind = length(windXY);
		const float2 windDir = (rawWind > 0.25) ? (windXY / rawWind) : float2(0.8660254, 0.5);
		const float seaState = saturate(FO4SharedData::WaterWeatherState.x);
		const float riverFlowScale = (FO4SharedData::WaterWeatherState.z > 0.01) ? clamp(FO4SharedData::WaterWeatherState.z, 0.65, 1.80) : 1.0;
		const float riverFlowEnergy = saturate((riverFlowScale - 0.78) / 0.82);
		const float t = SharedData::Timer;

		const float oceanOpenMask = WaterWaves::ComputeOceanMaskFromMaterial(rawMaxDepthM, a_siltAmount, a_isInterior, a_openSeaFetch);
		const float oceanDepthGate = a_isLod ? 1.0 : smoothstep(1.30, 3.40, a_vertDepthM);
		// UE 5.7 M_EasyWaterscape_Master_01:117-118 + MF_EasyWaterscape_Foam:45 (IN_DistanceFromShoreMask):
		// fade wind-directional open-ocean FFT whitecaps cleanly to 0 across 18..46 m offshore before shore-aligned
		// Cnoidal breaking surf takes over, preventing 90-degree crossed whitecap ribbons on beaches.
		const float openSeaShoreFade = (WaterWaves::IsShorelineActive() && oceanOpenMask > 0.01) ?
		                                   smoothstep(18.0, 46.0, a_rawShoreDistM) :
		                                   1.0;

		// --- Source 1 & 2: UE 5.7 RT_FFTOcean_FoamA (open-ocean crest ribbons) & RT_FFTOcean_FoamA_Coast (cove surf) ---
		float2 lagrangianUv = WaterWaves::WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, WaterWaves::kInvDomainUnits.x);
		float openSeaFoamRaw = 0.0;
		float coastFftFoamRaw = 0.0;
		if (IsEnabled() && oceanOpenMask > 0.01 && ((oceanDepthGate * openSeaShoreFade) > 0.01 || a_coastFftMask > 0.01)) {
			const float mipScale = exp2(max(SharedData::MipBias, 0.0));
			const float2 ddxGrad = a_ddxRelUnits * mipScale;
			const float2 ddyGrad = a_ddyRelUnits * mipScale;
			const float2 f0 = SampleCellBombedFoamC0(
				a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, ddxGrad, ddyGrad, a_distM, lagrangianUv);

			// Open-ocean whitecap ribbons (CalmLake/Fog off -> LargeSwells restrained clear -> StormySea sweeping ribbons).
			const float env = WaterWaves::SwellGroupEnvelope(worldM, t);
			const float openIntensity = lerp(0.12, 1.32, smoothstep(0.14, 0.94, seaState));
			openSeaFoamRaw = saturate(f0.x * env * openIntensity * oceanOpenMask * oceanDepthGate * openSeaShoreFade);

			// Coastal FFT cove/headland surf lace (ref_18_coast_foam_range.png: RT_FFTOcean_FoamA_Coast * CoastlineFoamMask).
			if (!a_isLod && a_coastFftMask > 0.01) {
				coastFftFoamRaw = saturate(f0.y * a_coastFftMask * lerp(0.30, 1.48, seaState));
			}
		}

		// --- Source 3: Restrained waterline lapping & emergent rock/pier contact foam ---
		// Suppressed inside shallow stagnant hollows (eliminates "snow in puddles"), letting dynamic 3D Cnoidal surf
		// and coastal FFT lace carry coastal beaches while retaining subtle waterline contact on steep rocks & piers.
		// Gate strictly on a_vertDepthM < 0.72 (both shoreRim <= 0.25 m and contactShallowGate <= 0.65 m are zero above).
		float contactFoamRaw = 0.0;
		if (IsEnabled() && !a_isLod && a_vertDepthM < 0.72 && a_distM < 120.0) {
			const float contactDistFade = 1.0 - smoothstep(65.0, 118.0, a_distM);
			const float cleanWaterFactor = lerp(1.0, 0.30, saturate((a_siltAmount - 0.80) / 0.20) * (1.0 - oceanOpenMask));
			const float shoreWaterGate = smoothstep(0.55, 2.20, maxDepthM) * cleanWaterFactor;

			float washNoise = 0.5;
			if (WaterWaves::HasSurfaceAssets()) {
				washNoise = WaterWaves::WaterWindNoise.Sample(a_wrapSampler, worldM / 10.5 - windDir * (t * 0.014)).a;
			}
			const float contactEnergy = lerp(riverFlowEnergy, seaState, oceanOpenMask);
			const float washWave = 0.65 + 0.35 * sin(t * lerp(0.50, 0.95, contactEnergy) + washNoise * 6.2831853);
			// Narrow 0.06..0.25 m wet waterline rim (no wide white puddle carpets).
			const float rimWidthM = lerp(lerp(0.05, 0.11, riverFlowEnergy), lerp(0.08, 0.25, seaState), oceanOpenMask) * washWave;
			const float edgeFeather = smoothstep(0.02, 0.09, a_vertDepthM);
			const float shoreRim = (1.0 - smoothstep(0.05, max(rimWidthM, 0.09), a_vertDepthM)) * edgeFeather;

			// Emergent rocks, bridge piers, and ship hulls (scales with river storm discharge or ocean sea state).
			const float contactShallowGate = 1.0 - smoothstep(0.16, 0.65, a_vertDepthM);
			const float obsGradStrength = saturate(length(a_obsGradWorld) * 1.45);
			const float obsRing = saturate(a_obsProx) * obsGradStrength * edgeFeather * contactShallowGate * lerp(0.38, 1.15, contactEnergy);

			const float inlandAtten = lerp(lerp(0.18, 0.42, riverFlowEnergy), lerp(0.35, 0.72, seaState), oceanOpenMask);
			contactFoamRaw = saturate((shoreRim * 0.48 + obsRing * 0.85) * contactDistFade * shoreWaterGate * inlandAtten);
		}

		// --- Unified EasyWaterscape Foam Mask (MF_EasyWaterscape_Foam.txt:58: saturate(t3 + t6 + t9)) ---
		const float coastBreakRaw = saturate(max(a_cnoidalBreakingFoam, coastFftFoamRaw) + 0.25 * min(a_cnoidalBreakingFoam, coastFftFoamRaw));
		const float surfCombined = max(coastBreakRaw, contactFoamRaw);
		const float fMask = saturate(openSeaFoamRaw + surfCombined);
		// Skip foam lace & relief normal sampling in the sub-threshold decay tail (nearSurfaceMask = 0 for fMask <= 0.03,
		// bubbleMask = 0 for fMask <= 0.05, farSurfaceMask < 0.005).
		if (fMask <= 0.025)
			return outFoam;

		// Fine open-sea Lagrangian lace (34x on 64 m = 1.88 m/tile, matching StormySea spider-web trails)
		// smoothly interpolated to coastal surf lace (32x = 2.00 m/tile) in a single texture evaluation.
		const float coastWeight = saturate(coastBreakRaw / max(fMask, 1e-3));
		float2 activeLaceUv;
		const float lace = SampleLagrangianFoamLace(a_wrapSampler, lagrangianUv, lerp(34.0, 32.0, coastWeight), a_distM, activeLaceUv);

		// --- Exact MF_EasyWaterscape_Foam Pore-Preserving Lace + Tied Subsurface Bubble Veil ---
		// Calibrated directly to WaterFoamTile.dds pixel distribution (mean=0.328, p10=0.031, p25=0.125, p50=0.282, p75=0.522):
		//   1. Low fMask (0.05..0.35 trailing wakes) reveals ONLY crisp thin white spider-web filaments (>p70)
		//      with crystal-clear deep emerald water visible through the dark lace pores (06_stormysea_ribbons_oblique.png).
		//   2. High fMask (0.60..0.95 breaking crests & coastal breakers) fills into rich frothy lacy surf while STILL
		//      retaining dark water pores (<p15) instead of collapsing into flat opaque white rubber stripes.
		//   3. Far-distance MIP blend matches the true area-averaged fill fraction of the lace (eliminates bright solid
		//      white bands on distant island shorelines).
		const float laceDistFade = a_isLod ? 0.0 : (1.0 - smoothstep(85.0, 210.0, a_distM));
		const float laceSharp = smoothstep(lerp(0.32, 0.06, fMask), lerp(0.76, 0.44, fMask), lace);
		const float nearSurfaceMask = saturate(laceSharp * smoothstep(0.03, 0.42, fMask) * lerp(0.78, 1.0, fMask));
		const float farSurfaceMask = saturate(pow(fMask, 1.25) * 0.46);
		outFoam.surfaceMask = lerp(farSurfaceMask, nearSurfaceMask, laceDistFade);
		outFoam.laceDetail = lerp(0.84, saturate(0.45 + 0.65 * lace), laceDistFade);

		// Soft aerated underwater bubble mist strictly beneath active foam ribbons (never detached in dark wave troughs).
		const float mistStructure = lerp(0.55, 0.35 + 0.65 * smoothstep(0.08, 0.55, lace), laceDistFade);
		outFoam.bubbleMask = saturate(smoothstep(0.05, 0.55, fMask) * mistStructure * (1.0 - outFoam.surfaceMask * 0.70) * 0.62);

		// Relief normal from WaterDetailNormals slice 2 (T_FoamTile_01_N_02):
		// BP_EasyWaterscape exact strengths: 0.25 open-sea crest foam, 0.50 coastal surf foam (silky, zero gritty grey noise).
		if (!a_isLod && WaterWaves::HasSurfaceAssets() && outFoam.surfaceMask > 0.02 && a_distM < 110.0) {
			const float nFade = (1.0 - smoothstep(40.0, 105.0, a_distM)) * outFoam.surfaceMask;
			const float nStr = lerp(0.25, 0.50, coastWeight) * nFade;
			const float2 foamRG = WaterWaves::WaterDetailNormals.Sample(a_wrapSampler, float3(activeLaceUv, 2.0)).xy;
			const float3 foamDetailN = WaterWaves::DecodeAndRotateDetailNormal(foamRG, nStr, windDir);
			outFoam.foamNormal = WaterWaves::BlendRNM(a_waterNormal, foamDetailN);
		}
		outFoam.foamRoughness = 0.25;
		return outFoam;
	}

	// Physically composite the soft aerated subsurface bubble mist (under Fresnel) and frothy white surface lace (over water),
	// strictly driven by Atmosphere physical sun/moon/sky/lightning (zero night self-illumination).
	float3 CompositeFoam(
		FoamEval a_foam,
		PhysicalWater::WaterLighting a_light,
		float3 a_waterBody,
		float3 a_envReflection,
		float3 a_directSpec,
		float a_surfaceFresnel,
		float a_troughReflVis,
		float a_troughSkyVis,
		float3 a_V,
		float a_shoreContact)
	{
		// 1. Soft submerged aerated bubble mist beneath the air-water Fresnel interface
		//    (BP_EasyWaterscape SubsurfaceBubblesTint = [0.476, 0.884, 1.0], scaled conservatively so it reads as soft
		//    milky turquoise-white froth under breaking crests, never saturated neon blue dots).
		float3 bodyWithBubbles = a_waterBody;
		if (a_foam.bubbleMask > 1e-3) {
			const float3 bubbleAlbedo = float3(0.476, 0.884, 1.0);
			const float sunWrap = saturate((dot(a_foam.foamNormal, a_light.sunDir) + 0.55) / 1.55);
			const float sunBack = 0.35 * pow(saturate(dot(a_V, -a_light.sunDir) * 0.5 + 0.5), 2.0) * saturate(a_light.sunDir.z * 8.0 + 0.35);
			const float moonWrap = saturate((dot(a_foam.foamNormal, a_light.moonDir) + 0.45) / 1.45);
			const float3 bubbleIrrad =
				a_light.sunIrrad * (sunWrap * 0.72 + sunBack) +
				a_light.moonIrrad * (moonWrap * 0.70) +
				a_light.skyAmbient * (0.85 * lerp(0.75, 1.05, a_troughSkyVis)) +
				a_light.lightningIrrad * 0.60;
			const float3 bubbleLit = bubbleAlbedo * bubbleIrrad * 0.36;
			bodyWithBubbles = lerp(a_waterBody, max(a_waterBody, bubbleLit), a_foam.bubbleMask * 0.45);
		}

		// Standard physical water surface with aerated subsurface mist underneath Fresnel reflection.
		const float3 waterCol = bodyWithBubbles * (1.0 - a_surfaceFresnel) + (a_envReflection * a_troughReflVis) * a_surfaceFresnel + a_directSpec;
		if (a_foam.surfaceMask <= 1e-3)
			return waterCol;

		// 2. Frothy aerated surface whitecap lace sitting ON TOP of the water surface
		//    (UE 5.7 06_stormysea_crest_closeup.png & ref_16_big_wave_foam.png):
		//    - Clean bright cool-white albedo (FoamDetailColorTint normalized -> high-albedo multiple-scattering foam)
		//    - Strong thin-bubble forward transmission under low backlit sun so sunset crest foam glows warm luminous
		//      white instead of turning muddy grey-pink over glowing emerald SSS crests (strictly 0 at night).
		const float3 foamN = a_foam.foamNormal;
		const float3 foamAlbedo = float3(0.91, 0.94, 0.98) * lerp(0.84, 1.03, saturate(a_foam.laceDetail));

		const float sunWrap = saturate((dot(foamN, a_light.sunDir) + 0.58) / 1.58);
		const float sunBack = 0.52 * pow(saturate(dot(a_V, -a_light.sunDir) * 0.5 + 0.5), 1.8) * saturate(a_light.sunDir.z * 8.0 + 0.35);
		const float moonWrap = saturate((dot(foamN, a_light.moonDir) + 0.45) / 1.45);
		const float boltWrap = saturate((dot(foamN, a_light.lightningDir) + 0.45) / 1.45);

		const float3 foamDiffuse = foamAlbedo * (a_light.sunIrrad * (sunWrap * 0.90 + sunBack) +
													a_light.moonIrrad * (moonWrap * 0.88) +
													a_light.skyAmbient * (0.98 * lerp(0.84, 1.06, a_troughSkyVis)) +
													a_light.lightningIrrad * (boltWrap * 0.88));

		// Wet aerated foam retains glossy sunlit sparkle & subtle sky sheen (GlobalFoamRoughness = 0.25).
		const float foamNdotV = saturate(dot(foamN, a_V));
		const float foamFresnel = PhysicalWater::EvalEnvFresnel(a_foam.foamRoughness, foamNdotV) * a_shoreContact;
		const float3 foamSpec = PhysicalWater::EvaluateDirectSpecular(a_light, foamN, a_V, a_foam.foamRoughness) * a_shoreContact * 0.55;
		const float3 foamLit = foamDiffuse * (1.0 - foamFresnel * 0.24) + (a_envReflection * a_troughReflVis) * (foamFresnel * 0.24) + foamSpec;

		return lerp(waterCol, foamLit, a_foam.surfaceMask);
	}
}

#endif
