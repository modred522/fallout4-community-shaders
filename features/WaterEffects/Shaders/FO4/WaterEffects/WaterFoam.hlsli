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
#include "FO4/WaterEffects/WaterRipples.hlsli"
#include "FO4/WaterEffects/WaterWaves.hlsli"

namespace WaterFoam
{
	// t110: 512x512 R16G16F persistent foam state (Slice 0: .r = RT_FFTOcean_FoamA open-ocean crest ribbons)
	// t111: 1024x1024 R8_UNORM EasyWaterscape T_FoamTile_01 high-contrast foam lace texture (guarded by HasFoamTile())
	// t118: 1024x1024 RGBA8_UNORM FluidFlux T_Seafoam_03_NSH dual-layer river foam (RG=relief normal, B=Soft mist, A=Height lace)
	Texture2DArray<float2> WaterFoamState : register(t110);
	Texture2D<float> WaterFoamTile : register(t111);
	Texture2D<float4> WaterRiverFoamNSH : register(t118);

	bool IsEnabled()
	{
		return WaterFlags::HasFlag(WaterFlags::kFlagWaterFoam);
	}

	bool HasFoamTile()
	{
		return WaterFlags::HasFlag(WaterFlags::kFlagFoamTileReady);
	}

	bool IsRiverFoamActive()
	{
		return WaterFlags::IsFluidRiverOpticsFoamEnabled() && WaterFlags::HasRiverFoamAsset();
	}

	struct FoamEval
	{
		float surfaceMask;      // [0, 1] surface foam opacity (ocean lace or UE 5.7 SLW river foam Opacity <= 0.36)
		float bubbleMask;       // [0, 1] soft submerged aerated bubble mist / FluidFlux FoamScattering under Fresnel
		float opacityMask;      // [0, 1] MF_FluidFoamApply OpacityMask for normal & roughness blending (saturate(hardMask * 2))
		float laceDetail;       // [0, 1] micro-filament variation
		float3 foamNormal;      // perturbed world-space foam relief normal (MF_NormalOverlay)
		float foamRoughness;    // GlobalFoamRoughness = 0.25 ocean / 0.20 FluidFlux river
		float3 bubbleTint;      // submerged aerated mist albedo (ocean cyan-white vs freshwater mist)
		float3 surfaceAlbedo;   // physical diffuse albedo of surface foam (ocean surf vs FluidFlux MI_RiverSurfaceOver)
		float sunBackScatter;   // forward sun transmission (0.52 backlit ocean wave crests / 0.10 flat river foam)
		float fresnelPreserve;  // 0 = opaque ocean crest over waterCol, 1 = UE 5.7 BasePassPixelShader SLW river foam
	};

	// Stage R3/R4: Exact UE 5.7 FluidFlux MF_FluidFoamDistortion + MF_FluidFoamAdvect + Deliot & Heitz (2019, SIGGRAPH)
	// variance-preserving 3-phase blending of native 2048x2048 T_Seafoam_03_NSH:
	//   - Tile scale 4.2 m (aligned to MI_RiverSurfaceOver FoamUVScale=0.0015 scaled for 8 m creeks) keeps both
	//     medium curling whitewater streaks and sharp 2K fine spiderweb pores without repetitive tiling.
	//   - Exact 3.2 s cycle phase-locked 1:1 with WaterWaves::SampleFluidRiverDetailWave3Phase Layer A.
	//   - Subtle MF_FluidFoamDistortion UV warp (+/-0.15 m, scalar Time -> zero bend shear).
	float4 SampleFluidRiverFoamNSH3Phase(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float2 a_ddxGradUnits,
		float2 a_ddyGradUnits,
		float2 a_flowVelMps,
		float a_timeSec,
		float2 a_interactSlopeXY = float2(0.0, 0.0))
	{
		static const float kFoamTileM = 3.4;
		static const float kFoamCycleSec = 3.2;
		static const float kMeanHeightA = 0.578;
		static const float kMeanSoftB = 0.578;
		const float invTileUnits = WaterWaves::kUnitsToMeters / kFoamTileM;
		const float invTileM = rcp(kFoamTileM);

		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * WaterWaves::kUnitsToMeters;

		// Exact UE 5.7 MF_FluidFoamDistortion.T3D + MF_SurfaceFluxInteraction.T3D:
		//   1) Organic world-space turbulence distortion (+/-0.15 m, scalar Time -> zero bend shear)
		//   2) Restrained live player/NPC wading wave-gradient push & curl swirl (InteractionNormal.xy):
		//      visibly bends, parts, and curls existing 2K lacy foam filaments around footsteps without stretching
		//      the NSH texture into blurry straight streaks.
		const float2 distortUv = worldM * 0.20 + float2(a_timeSec * 0.032, a_timeSec * 0.022);
		const float2 clampedSlope = clamp(a_interactSlopeXY, -0.45, 0.45);
		const float2 swirlPerp = float2(-clampedSlope.y, clampedSlope.x);
		const float2 interactPushM = -clampedSlope * 0.24 + swirlPerp * 0.12;
		const float2 distortM = (WaterRiverFoamNSH.SampleLevel(a_wrapSampler, distortUv, 3.0).rg - 0.5) * 0.30 + interactPushM;

		const float2 baseUv = frac(a_posAdjustUnits * invTileUnits) + a_relWorldUnits * invTileUnits + distortM * invTileM;
		// Gentle -0.50 mip sharpening keeps 2K spiderweb filaments crisp at grazing river viewing angles.
		const float2 ddxUv = a_ddxGradUnits * (invTileUnits * 0.70);
		const float2 ddyUv = a_ddyGradUnits * (invTileUnits * 0.70);
		const float2 effectiveFlowVel = a_flowVelMps + clampedSlope * 0.55;
		const float2 flowUvVel = effectiveFlowVel * invTileM;

		const float basePhase = a_timeSec / kFoamCycleSec;
		const float3 phases = frac(basePhase + float3(0.0, 1.0 / 3.0, 2.0 / 3.0));
		const float3 weights = (1.0 - cos(phases * 6.2831853)) * (1.0 / 3.0);

		const float2 uv0 = baseUv - flowUvVel * ((phases.x - 0.5) * kFoamCycleSec);
		const float2 uv1 = baseUv + float2(0.124905, 0.836666) - flowUvVel * ((phases.y - 0.5) * kFoamCycleSec);
		const float2 uv2 = baseUv + float2(0.500952, 0.887143) - flowUvVel * ((phases.z - 0.5) * kFoamCycleSec);

		const float4 s0 = WaterRiverFoamNSH.SampleGrad(a_wrapSampler, uv0, ddxUv, ddyUv);
		const float4 s1 = WaterRiverFoamNSH.SampleGrad(a_wrapSampler, uv1, ddxUv, ddyUv);
		const float4 s2 = WaterRiverFoamNSH.SampleGrad(a_wrapSampler, uv2, ddxUv, ddyUv);
		float4 blended = s0 * weights.x + s1 * weights.y + s2 * weights.z;

		// Deliot & Heitz (2019) variance-preserving contrast restoration eliminates double-exposure fog between phases.
		const float invStd = rsqrt(max(dot(weights, weights), 1.0 / 3.0));
		blended.rg = saturate((128.0 / 255.0) + (blended.rg - (128.0 / 255.0)) * invStd);
		blended.b = saturate(kMeanSoftB + (blended.b - kMeanSoftB) * (0.65 * invStd + 0.35));
		blended.a = saturate(kMeanHeightA + (blended.a - kMeanHeightA) * invStd);
		return blended;
	}

	// Sample Slice 0 persistent foam with the exact same periodic Voronoi Cell Bombing helper as
	// WaterWaves::SampleCellBombedSlopeC0 so whitecap ribbons stay 1:1 locked to 3D crests with zero 64 m pop.
	float SampleCellBombedFoamC0(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float2 a_ddxGrad,
		float2 a_ddyGrad,
		float a_distM,
		out float2 a_outLagrangianUv,
		out float2 a_outTileIndex)
	{
		const WaterWaves::CellBombingC0 cb = WaterWaves::ComputeCellBombingC0(
			a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, a_distM);
		a_outLagrangianUv = cb.baseUv;
		a_outTileIndex = cb.tileIndex;
		const float2 ddxUv = a_ddxGrad * WaterWaves::kInvDomainUnits.x;
		const float2 ddyUv = a_ddyGrad * WaterWaves::kInvDomainUnits.x;
		const float fBase = WaterFoamState.SampleGrad(a_wrapSampler, float3(cb.baseUv, 0.0), ddxUv, ddyUv).x;
		if (!cb.active)
			return fBase;

		const float fBomb = WaterFoamState.SampleGrad(a_wrapSampler, float3(cb.bombUv, 0.0), ddxUv * cb.scaleVar, ddyUv * cb.scaleVar).x;
		return lerp(fBase, fBomb, cb.blendWeight);
	}

	// Sample T_FoamTile_01 locked strictly to undisplaced Lagrangian FFT UV (MF_EasyWaterscape_Foam:37),
	// preserving exact modulo-1 continuity across 64 m PosAdjust grid lines for both primary and rotated fine octaves.
	// Returns 0.0 (no foam) when optional WaterFoamTile asset is absent (no silent fallback to noise or flat constants).
	float SampleLagrangianFoamLace(
		SamplerState a_wrapSampler,
		float2 a_lagrangianUv,
		float2 a_lagrangianTileIdx,
		float a_tiling,
		float a_distM,
		out float2 a_outLaceUv)
	{
		const float2 uv0 = a_lagrangianUv * a_tiling + frac(a_lagrangianTileIdx * a_tiling);
		a_outLaceUv = uv0;

		if (!HasFoamTile())
			return 0.0;

		const float l0 = WaterFoamTile.Sample(a_wrapSampler, uv0).r;
		if (a_distM < 28.0) {
			// Subtle rotated fine micro-bubble web close to camera eliminates visible repeat without softening filaments.
			const float fineScale = a_tiling * 1.95;
			const float2 rotBase = float2(
									   a_lagrangianUv.x * 0.7986 - a_lagrangianUv.y * 0.6018,
									   a_lagrangianUv.x * 0.6018 + a_lagrangianUv.y * 0.7986) *
			                       fineScale;
			const float2 rotTile = float2(
									   a_lagrangianTileIdx.x * 0.7986 - a_lagrangianTileIdx.y * 0.6018,
									   a_lagrangianTileIdx.x * 0.6018 + a_lagrangianTileIdx.y * 0.7986) *
			                       fineScale;
			const float2 uvFine = rotBase + frac(rotTile) + float2(0.37, 0.61);
			const float l1 = WaterFoamTile.Sample(a_wrapSampler, uvFine).r;
			const float nearW = 1.0 - smoothstep(10.0, 28.0, a_distM);
			return saturate(lerp(l0, max(l0 * 0.85, l0 * 0.55 + l1 * 0.55), nearW));
		}
		return l0;
	}

	// Evaluate unified EasyWaterscape foam coverage (open-ocean crest ribbons + 3D Cnoidal breakers +
	// restrained emergent pier/boulder contact) and sculpt with fine T_FoamTile_01 lace.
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
		float a_waveDepthM,
		float a_contactDepthM,
		float2 a_obsGradWorld,
		float a_obsProx,
		bool a_isInterior,
		bool a_isLod,
		float a_cnoidalBreakingFoam = 0.0,
		float a_openSeaFetch = -1.0,
		float a_rawShoreDistM = 60.0,
		float a_interactiveWakeFoam = 0.0,
		float4 a_riverFlowData = float4(0.0, 0.0, 0.0, 0.0),
		float a_riverWaveCrest = 0.0,
		float2 a_interactSlopeXY = float2(0.0, 0.0),
		float a_interactHeightM = 0.0)
	{
		FoamEval outFoam;
		outFoam.surfaceMask = 0.0;
		outFoam.bubbleMask = 0.0;
		outFoam.opacityMask = 0.0;
		outFoam.laceDetail = 0.75;
		outFoam.foamNormal = a_waterNormal;
		outFoam.foamRoughness = 0.25;
		outFoam.bubbleTint = float3(0.476, 0.884, 1.0);
		outFoam.surfaceAlbedo = float3(0.91, 0.94, 0.98);
		outFoam.sunBackScatter = 0.52;
		outFoam.fresnelPreserve = 0.0;

		const bool riverFoamMode = IsRiverFoamActive() && !a_isInterior;
		const bool hasWakeFoam = a_interactiveWakeFoam > 0.025;
		if ((!HasFoamTile() && !riverFoamMode) ||
			(!hasWakeFoam && !riverFoamMode && (a_isInterior || (!IsEnabled() && a_cnoidalBreakingFoam <= 1e-3))))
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
		// Unified wave-depth gate matching DS/PS (P1-3): driven by world LAND depth.
		const float oceanDepthGate = a_isLod ? 1.0 : WaterWaves::ComputeOceanSwellDepthWeight(a_waveDepthM);
		// UE 5.7 M_EasyWaterscape_Master_01:117-118 + MF_EasyWaterscape_Foam:45 (IN_DistanceFromShoreMask):
		// fade wind-directional open-ocean FFT whitecaps cleanly to 0 across 18..46 m offshore before shore-aligned
		// Cnoidal breaking surf takes over, preventing 90-degree crossed whitecap ribbons on beaches.
		const float openSeaShoreFade = (WaterWaves::IsShorelineActive() && oceanOpenMask > 0.01) ?
		                                   smoothstep(18.0, 46.0, a_rawShoreDistM) :
		                                   1.0;

		const float mipScale = exp2(max(SharedData::MipBias, 0.0));
		const float2 ddxGrad = a_ddxRelUnits * mipScale;
		const float2 ddyGrad = a_ddyRelUnits * mipScale;

		// --- Source 1: UE 5.7 RT_FFTOcean_FoamA (open-ocean crest ribbons) ---
		const float2 scaledOrigin = a_posAdjustUnits * WaterWaves::kInvDomainUnits.x;
		float2 lagrangianTileIdx = floor(scaledOrigin);
		float2 lagrangianUv = frac(scaledOrigin) + a_relWorldUnits * WaterWaves::kInvDomainUnits.x;
		float openSeaFoamRaw = 0.0;
		if (HasFoamTile() && IsEnabled() && oceanOpenMask > 0.01 && (oceanDepthGate * openSeaShoreFade) > 0.01) {
			const float f0 = SampleCellBombedFoamC0(
				a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, ddxGrad, ddyGrad, a_distM, lagrangianUv, lagrangianTileIdx);

			// Open-ocean whitecap ribbons (CalmLake/Fog off -> LargeSwells restrained clear -> StormySea sweeping ribbons).
			const float env = WaterWaves::SwellGroupEnvelope(worldM, t);
			const float openIntensity = lerp(0.12, 1.32, smoothstep(0.14, 0.94, seaState));
			openSeaFoamRaw = saturate(f0 * env * openIntensity * oceanOpenMask * oceanDepthGate * openSeaShoreFade);
		}

		// --- Stage R3: Exact UE 5.7 FluidFlux MF_FluidFoam + MF_FluidFoamShallow + MF_FluidFoamApply ---
		// Isolated strictly by (1 - oceanOpenMask) so open-ocean EasyWaterscape foam remains 100% bit-identical.
		// Single unified physical FoamField (no random noise cutout masks, no hard smoothstep stickers):
		//   - advectedRiverFoam: WaterFlowMap.w from CS_HYDRO_FOAM_ADVECT (MF_FluxFoam + MF_FluxAdvectFoam, 0.00 ms steady state)
		//   - interactiveWakeFoam: WaterInteractionMap.b from WaterRipplesCS (360-deg wading collar + trailing wake)
		// Both render through the exact same FluidFlux linear-height translucent foam material (MI_RiverSurfaceOver).
		const float riverWeight = 1.0 - oceanOpenMask;
		if (riverFoamMode && !a_isLod && riverWeight > 0.01 && a_distM < 125.0) {
			const float riverDistFade = 1.0 - smoothstep(55.0, 122.0, a_distM);
			const float weatherScale = lerp(0.84, 1.28, riverFlowEnergy);

			// Physical sediment-transport energy (Hjulstrom 1935): brisk gravel/cobble creeks (silt <= 0.86) entrain
			// aerated rapids foam; sluggish heavily-silted lowland rivers/marshes (silt = 1.0, e.g. Charles River) stay calm.
			// Synchronized MF_FluidDetailWave WaveDetailFastFoam (a_riverWaveCrest) ties rapids foam directly to real 3D wave crests.
			const float gravelStream = lerp(1.0, 0.10, smoothstep(0.86, 0.99, saturate(a_siltAmount)));
			const float crestDrive = saturate(a_riverWaveCrest * 1.45);
			// Physical player-foam disturbance (MF_SurfaceFluxInteraction):
			//   - Trailing stern trough (a_interactHeightM < 0) parts/thins existing river foam behind running legs
			//   - Bow crest & V-wake ripple ridges (a_interactHeightM > 0, |slopeXY|) agitate & pile up displaced foam
			const float interactSlopeMag = length(a_interactSlopeXY);
			const float troughPart = smoothstep(-0.001, -0.012, a_interactHeightM);
			const float crestPile = smoothstep(0.001, 0.012, a_interactHeightM) * 0.42 + saturate(interactSlopeMag * 0.75) * 0.22;
			const float baseAdvectedFoam = (saturate(a_riverFlowData.w) * lerp(0.58, 1.28, crestDrive) + a_riverWaveCrest * 0.24) * gravelStream * weatherScale;
			const float advectedRiverFoam = saturate(baseAdvectedFoam * (1.0 - 0.85 * troughPart) * (1.0 + crestPile));
			const float unifiedFoamField = saturate(max(advectedRiverFoam, a_interactiveWakeFoam * 0.88)) * riverDistFade * riverWeight;

			if (unifiedFoamField > 0.02) {
				const float4 nsh = SampleFluidRiverFoamNSH3Phase(
					a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, ddxGrad, ddyGrad, a_riverFlowData.xy, t, a_interactSlopeXY);

				// MF_FluidFoamShallow (MI_RiverSurfaceOver: FoamShallowOffset = 0.10, FoamShallowScale = 0.05/cm = 5.0/m):
				// feathers shore edges organically along NSH height mounds rather than clipping on a geometric contour.
				const float shallowMask = saturate((nsh.a + 0.10) * (a_contactDepthM * 5.0));
				const float foamEff = unifiedFoamField * shallowMask;

				// Exact UE 5.7 MF_FluidFoam.T3D + MI_RiverSurfaceOver.T3D:
				//   - FoamHardnessIntensity = 0.05, FoamHardnessWidth = 0.35 -> hardThresh = saturate(1.615 * (0.65 - foamEff))
				//   - hardMask = saturate(nsh.a - hardThresh) with ZERO 1.55x saturation clip so dense rapids preserve all
				//     grayscale micro-relief & clear dark water pores instead of blowing out into solid white chalk.
				//   - Subtle aerated softMask keeps wake trails crisp & lacy (zero milky airbrushed spray-paint tube).
				const float hardThresh = saturate(1.615 * (0.65 - foamEff));
				const float hardMask = saturate(nsh.a - hardThresh);
				const float flowSpeed = length(a_riverFlowData.xy);
				const float softWeight = min(0.24 + flowSpeed * 0.32, 0.56);
				const float softMask = nsh.b * foamEff * softWeight * 0.11;
				const float foamMask = max(hardMask, softMask);

				// Exact UE 5.7 MI_RiverSurfaceOver BaseColor & Opacity (FoamColorBase = (0.50, 0.50, 0.50, A=0.30)):
				//   - Nonlinear peak filament lift (pow(hardMask, 1.45)) keeps lace pores 95% crystal-clear dark water
				//     while letting narrow raised spiderweb ridges catch crisp sunlit whitewater highlights (no chalky blob).
				//   - Add_2 = Normal.z + Height (MF_FluidFoam.T3D:6) * FoamColorDetail (0.50) sculpts 3D foam micro-shadows.
				//   - OpacityMask = saturate(hardMask * FoamNormalBlend=2.0) drives MF_FluidFoamApply normal & roughness overlay.
				const float2 nshSlope = (nsh.rg - (128.0 / 255.0)) * 2.0;
				const float nshNormalZ = sqrt(saturate(1.0 - dot(nshSlope, nshSlope)));
				const float opacityMask = saturate(hardMask * 2.0);
				const float riverOpacity = saturate(0.25 * foamMask + 0.22 * pow(hardMask, 1.45));
				const float riverBubble = saturate(softMask * 0.30);

				const float3 foamColorBase = float3(0.72, 0.76, 0.78);
				const float3 foamWetColor = float3(0.32, 0.38, 0.36);
				const float foamColorDetail = saturate((nshNormalZ + nsh.a) * 0.50);
				const float3 riverAlbedo = lerp(foamWetColor, foamColorBase * lerp(0.55, 1.18, foamColorDetail), opacityMask);

				float3 riverFoamN = a_waterNormal;
				if (opacityMask > 0.02 && a_distM < 85.0) {
					const float nFade = (1.0 - smoothstep(32.0, 82.0, a_distM)) * opacityMask;
					// Exact UE 5.7 MF_NormalOverlay (FoamNormalScale = 2.0 calibrated to linear slope derivative):
					// verified T_Seafoam_03_NSH RG = (-dH/du, -dH/dv) centered at 128/255 in D3D V space (zero Y-flip).
					const float2 nshDeriv = nshSlope * (0.68 * nFade);
					riverFoamN = normalize(float3(a_waterNormal.xy + nshDeriv * a_waterNormal.z, a_waterNormal.z));
				}

				if (oceanOpenMask <= 0.01) {
					outFoam.surfaceMask = riverOpacity;
					outFoam.bubbleMask = riverBubble;
					outFoam.opacityMask = opacityMask;
					outFoam.laceDetail = foamColorDetail;
					outFoam.foamNormal = riverFoamN;
					outFoam.foamRoughness = 0.20;  // MI_RiverSurfaceOver FoamRoughness = 0.20
					outFoam.bubbleTint = float3(0.52, 0.60, 0.58);
					outFoam.surfaceAlbedo = riverAlbedo;
					outFoam.sunBackScatter = 0.10;
					outFoam.fresnelPreserve = 1.0;
					return outFoam;
				}

				// Estuary handoff: carry FluidFlux river foam properties smoothly into mixed ocean blend.
				outFoam.surfaceMask = riverOpacity;
				outFoam.bubbleMask = riverBubble;
				outFoam.opacityMask = opacityMask;
				outFoam.laceDetail = foamColorDetail;
				outFoam.foamNormal = riverFoamN;
				outFoam.foamRoughness = lerp(0.20, 0.25, oceanOpenMask);
				outFoam.bubbleTint = lerp(float3(0.52, 0.60, 0.58), float3(0.476, 0.884, 1.0), oceanOpenMask);
				outFoam.surfaceAlbedo = riverAlbedo;
				outFoam.sunBackScatter = lerp(0.10, 0.52, oceanOpenMask);
				outFoam.fresnelPreserve = 1.0 - oceanOpenMask;
			} else if (oceanOpenMask <= 0.01) {
				return outFoam;
			}
		}

		if (!HasFoamTile())
			return outFoam;

		// --- Source 2: Restrained waterline lapping & emergent rock/pier contact foam ---
		// Uses screen-space optical contact depth so emergent rocks, piers, and ship hulls (absent from LAND) spawn contact rims.
		float contactFoamRaw = 0.0;
		if (IsEnabled() && !a_isInterior && !a_isLod && a_contactDepthM < 0.72 && a_distM < 120.0) {
			const float contactDistFade = 1.0 - smoothstep(65.0, 118.0, a_distM);
			const float cleanWaterFactor = lerp(1.0, 0.30, saturate((a_siltAmount - 0.80) / 0.20) * (1.0 - oceanOpenMask));
			const float shoreWaterGate = smoothstep(0.55, 2.20, maxDepthM) * cleanWaterFactor;

			float washNoise = 0.5;
			if (WaterWaves::HasSurfaceAssets()) {
				washNoise = WaterWaves::WaterWindNoise.Sample(a_wrapSampler, worldM / 10.5 - windDir * (t * 0.014)).a;
			}
			const float contactEnergy = lerp(riverFlowEnergy, seaState, oceanOpenMask);
			const float washWave = 0.65 + 0.35 * sin(t * lerp(0.50, 0.95, contactEnergy) + washNoise * 6.2831853);
			// Narrow 0.06..0.25 m wet waterline rim strictly gated to real world-space shorelines (a_waveDepthM < 1.15 m)
			// so swimming actors in deep ocean never get shoreline foam plastered across their submerged back/arms.
			const float rimWidthM = lerp(lerp(0.05, 0.11, riverFlowEnergy), lerp(0.08, 0.25, seaState), oceanOpenMask) * washWave;
			const float edgeFeather = smoothstep(0.02, 0.09, a_contactDepthM);
			const float worldShoreGate = 1.0 - smoothstep(0.25, 1.15, a_waveDepthM);
			const float shoreRim = (1.0 - smoothstep(0.05, max(rimWidthM, 0.09), a_contactDepthM)) * edgeFeather * worldShoreGate;

			// Emergent rocks, bridge piers, and ship hulls; strictly yield to world-space R1 WaterInteractionMap
			// across the full ~1.0 m body/outstretched-arm envelope of any active wading or swimming actor
			// (single physical model per phenomenon: zero duplicate screen-space silhouette foam on submerged arms).
			const float contactShallowGate = 1.0 - smoothstep(0.12, 0.52, a_contactDepthM);
			const float obsGradStrength = saturate(length(a_obsGradWorld) * 1.45);
			float obsRingRaw = saturate(a_obsProx) * obsGradStrength * edgeFeather * contactShallowGate;
			if (obsRingRaw > 0.01 && WaterRipples::IsEnabled()) {
				float maxWakeNear = a_interactiveWakeFoam;
				const float2 relOrigin = a_posAdjustUnits - FO4SharedData::WaterRippleOriginAndInvSize.xy;
				const float invGrid = FO4SharedData::WaterRippleOriginAndInvSize.z;
				const float2 rUv = (relOrigin + a_relWorldUnits) * invGrid;
				if (all(rUv > 0.02) && all(rUv < 0.98)) {
					// 0.62 m probe offset in UV (~13 texels) covers outstretched swimming arms outside the 0.35 m collar.
					const float offUv = (0.62 / WaterWaves::kUnitsToMeters) * invGrid;
					maxWakeNear = max(maxWakeNear, WaterInteractionMap.SampleLevel(a_wrapSampler, clamp(rUv + float2(offUv, 0.0), 0.002, 0.998), 0.0).w);
					maxWakeNear = max(maxWakeNear, WaterInteractionMap.SampleLevel(a_wrapSampler, clamp(rUv - float2(offUv, 0.0), 0.002, 0.998), 0.0).w);
					maxWakeNear = max(maxWakeNear, WaterInteractionMap.SampleLevel(a_wrapSampler, clamp(rUv + float2(0.0, offUv), 0.002, 0.998), 0.0).w);
					maxWakeNear = max(maxWakeNear, WaterInteractionMap.SampleLevel(a_wrapSampler, clamp(rUv - float2(0.0, offUv), 0.002, 0.998), 0.0).w);
				}
				obsRingRaw *= 1.0 - smoothstep(0.01, 0.09, maxWakeNear);
			}
			const float obsRing = obsRingRaw * lerp(0.38, 1.15, contactEnergy);

			const float inlandAtten = lerp(lerp(0.18, 0.42, riverFlowEnergy), lerp(0.35, 0.72, seaState), oceanOpenMask);
			contactFoamRaw = saturate((shoreRim * 0.48 + obsRing * 0.85) * contactDistFade * shoreWaterGate * inlandAtten);
		}

		// --- Unified EasyWaterscape Foam Mask (+ Stage R1 360-deg world-space swimming/wading collar) ---
		const float surfCombined = max(max(a_cnoidalBreakingFoam, contactFoamRaw), saturate(a_interactiveWakeFoam * 0.42));
		const float fMask = saturate(openSeaFoamRaw + surfCombined);
		// Skip foam lace & relief normal sampling in the sub-threshold decay tail.
		if (fMask <= 0.025)
			return outFoam;

		// Fine open-sea Lagrangian lace (34x on 64 m = 1.88 m/tile) smoothly interpolated to coastal surf lace (32x = 2.00 m/tile).
		const float coastWeight = saturate(a_cnoidalBreakingFoam / max(fMask, 1e-3));
		float2 activeLaceUv;
		const float lace = SampleLagrangianFoamLace(
			a_wrapSampler, lagrangianUv, lagrangianTileIdx, lerp(34.0, 32.0, coastWeight), a_distM, activeLaceUv);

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
		const float oceanSurf = lerp(farSurfaceMask, nearSurfaceMask, laceDistFade);
		const float oceanLace = lerp(0.84, saturate(0.45 + 0.65 * lace), laceDistFade);
		// Soft aerated underwater bubble mist strictly beneath active foam ribbons (never detached in dark wave troughs).
		const float mistStructure = lerp(0.55, 0.35 + 0.65 * smoothstep(0.08, 0.55, lace), laceDistFade);
		const float oceanBubble = saturate(smoothstep(0.05, 0.55, fMask) * mistStructure * (1.0 - oceanSurf * 0.70) * 0.62);

		const float3 oceanAlbedo = float3(0.91, 0.94, 0.98) * lerp(0.84, 1.03, saturate(oceanLace));
		if (oceanSurf >= outFoam.surfaceMask) {
			outFoam.laceDetail = oceanLace;
			outFoam.surfaceAlbedo = lerp(outFoam.surfaceAlbedo, oceanAlbedo, saturate(oceanOpenMask + step(outFoam.surfaceMask, 1e-3)));
			outFoam.sunBackScatter = lerp(outFoam.sunBackScatter, 0.52, oceanOpenMask);
			outFoam.fresnelPreserve = lerp(outFoam.fresnelPreserve, 0.0, oceanOpenMask);
		}
		outFoam.surfaceMask = max(outFoam.surfaceMask, oceanSurf);
		outFoam.bubbleMask = max(outFoam.bubbleMask, oceanBubble);

		// Relief normal from WaterDetailNormals slice 2 (T_FoamTile_01_N_02):
		// BP_EasyWaterscape exact strengths: 0.25 open-sea crest foam, 0.50 coastal surf foam (silky, zero gritty grey noise).
		if (!a_isLod && WaterWaves::HasSurfaceAssets() && oceanSurf > 0.02 && a_distM < 110.0) {
			const float nFade = (1.0 - smoothstep(40.0, 105.0, a_distM)) * oceanSurf;
			const float nStr = lerp(0.25, 0.50, coastWeight) * nFade;
			const float2 foamRG = WaterWaves::WaterDetailNormals.Sample(a_wrapSampler, float3(activeLaceUv, 2.0)).xy;
			const float3 foamDetailN = WaterWaves::DecodeAndRotateDetailNormal(foamRG, nStr, windDir);
			outFoam.foamNormal = WaterWaves::BlendRNM(outFoam.foamNormal, foamDetailN);
		}
		if (oceanOpenMask > 0.5) {
			outFoam.foamRoughness = 0.25;
		}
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
			const float3 bubbleAlbedo = a_foam.bubbleTint;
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

		// 2. Unified physical PBR surface foam lighting (shared cleanly by opaque EasyWaterscape ocean surf &
		//    translucent UE 5.7 FluidFlux SingleLayerWater river foam via FoamEval material attributes):
		//    - Ocean surf (fresnelPreserve=0, sunBackScatter=0.52): frothy bright whitecap lace sitting over waterCol.
		//    - River foam (fresnelPreserve=1, sunBackScatter=0.12): translucent SingleLayerWater veil (MI_RiverSurfaceOver
		//      FoamColorBase=0.50 + FoamWetColor + internal (Soft+Height)*0.5 shading) preserving glossy water Fresnel & glint.
		const float3 foamN = a_foam.foamNormal;
		const float3 foamAlbedo = a_foam.surfaceAlbedo;

		const float sunWrap = saturate((dot(foamN, a_light.sunDir) + 0.58) / 1.58);
		const float sunBack = a_foam.sunBackScatter * pow(saturate(dot(a_V, -a_light.sunDir) * 0.5 + 0.5), 1.8) * saturate(a_light.sunDir.z * 8.0 + 0.35);
		const float moonWrap = saturate((dot(foamN, a_light.moonDir) + 0.45) / 1.45);
		const float boltWrap = saturate((dot(foamN, a_light.lightningDir) + 0.45) / 1.45);

		const float3 foamDiffuse = foamAlbedo * (a_light.sunIrrad * (sunWrap * 0.90 + sunBack) +
													a_light.moonIrrad * (moonWrap * 0.88) +
													a_light.skyAmbient * (0.98 * lerp(0.84, 1.06, a_troughSkyVis)) +
													a_light.lightningIrrad * (boltWrap * 0.88));

		// Wet aerated foam retains glossy sunlit sparkle & sky sheen (GlobalFoamRoughness = 0.25 ocean / 0.20 river).
		const float foamNdotV = saturate(dot(foamN, a_V));
		const float foamFresnel = PhysicalWater::EvalEnvFresnel(a_foam.foamRoughness, foamNdotV) * a_shoreContact;
		const float3 foamSpec = PhysicalWater::EvaluateDirectSpecular(a_light, foamN, a_V, a_foam.foamRoughness) * a_shoreContact * 0.55;

		const float3 opaqueSurfLit = foamDiffuse * (1.0 - foamFresnel * 0.24) + (a_envReflection * a_troughReflVis) * (foamFresnel * 0.24) + foamSpec;
		const float3 opaqueResult = lerp(waterCol, opaqueSurfLit, a_foam.surfaceMask);

		// Exact UE 5.7 BasePassPixelShader.usf:1120-1121, 1355-1356, 1669-1686 SingleLayerWater compositing:
		//   WaterVisibility = 1 - Opacity; DiffuseColor = BaseColor * Opacity;
		//   Surface reflection & direct specular already evaluated on unified (WaterNormal + FoamNormalOverlay) & roughness!
		const float waterVis = 1.0 - a_foam.surfaceMask;
		const float3 slwResult = (bodyWithBubbles * waterVis) * (1.0 - a_surfaceFresnel) +
		                         foamDiffuse * a_foam.surfaceMask +
		                         (a_envReflection * a_troughReflVis) * a_surfaceFresnel +
		                         a_directSpec;

		return lerp(opaqueResult, slwResult, a_foam.fresnelPreserve);
	}
}

#endif
