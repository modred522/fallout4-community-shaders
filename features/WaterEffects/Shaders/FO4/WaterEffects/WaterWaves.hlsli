// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_WATER_WAVES_HLSLI
#define FO4_WATER_EFFECTS_WATER_WAVES_HLSLI

// Stage W2.1 + W2.2 + W2.3 + W2.5 + W3A + W3B + R2:
//   - 512x512 Full-Spectrum GPU FFT Wave Consumer (Slice 0 = 64.0 m ocean, Slice 1 = 11.3 m glitter, t67/t68)
//   - World-Space 512x512 Hydrology & Automatic River FlowMap (t113 WaterHydroMap, t114 WaterFlowMap):
//       * Physical 16-ray USACE wind fetch decouples open ocean vs sheltered rivers (Charles River) at pixel precision
//       * Automatic geodesic-to-sea & valley-downhill riverbank-aligned river FlowMap + bed-slope turbulence/riffleMask
//   - EasyWaterscape (UE 5.7) MF_TextureCellBombing distance tile-breaking (t107 WaterVoronoiLut)
//   - EasyWaterscape 4-layer surface detail & spatially-varying roughness (t106/t108/t109):
//       1) Far Swell Normal overlay (T_SwellWaves_N_02, Motion_2WayChaos + wind rotation + RNM)
//       2) Wind Gusts ("cat's paws") roughness modulation + anisotropic wind ripples (T_SwellWaves_N_03)
//       3) Macro Sea Currents / calm slick ribbons (T_SeaCurrent_Noises_01 ridged mask)
//       4) Distance-driven roughness ramp (DistantWaterRoughness)
//   - FluidFlux (UE 5.7) 3-Phase raised-cosine river surface advection (t117 WaterRiverDetailWave, T_DetailWaveTexture_02)
//     + variance-preserving dual-phase Vlachos (2010) fallback + full-field raindrop ripples (Lagarde 2013)

#include "FO4/FO4ShaderData.hlsli"
#include "FO4/WaterEffects/WaterSharedResources.hlsli"

namespace WaterWaves
{
	static const float kUnitsToMeters = WaterFlags::kUnitsToMeters;
	// Must match WaterEffects.cpp cbData.domainLengthsAndChop (Slice 0 = 64.0 m full-spectrum ocean, Slice 1 = 11.3 m glitter/river).
	static const float2 kDomainLengthsM = WaterFlags::kDomainLengthsM;
	static const float2 kInvDomainUnits = WaterFlags::kInvDomainUnits;

	// Optional local EasyWaterscape DDS assets (guarded by HasSurfaceAssets()):
	//   t106: Texture2DArray R8G8_UNORM (0=T_SwellWaves_N_02, 1=T_SwellWaves_N_03, 2=T_FoamTile_01_N_02)
	//   t107: Texture2D RGBA8_UNORM unfiltered (T_Voronoi_Perturbed_1k_RGBA8_nonVT: RG=offset, B=scale, A=blend)
	//   t108: Texture2D RGBA8_UNORM (T_SeaCurrent_Noises_01: RG=distort, B=ridge, A=detail)
	//   t109: Texture2D RGBA8_UNORM (RG=T_smoothNoise_02, B=T_smoothCloudsNoise_02_D, A=T_PerlinNoise_01)
	Texture2DArray<float2> WaterDetailNormals : register(t106);
	Texture2D<float4> WaterVoronoiLut : register(t107);
	Texture2D<float4> WaterSeaCurrentNoise : register(t108);
	Texture2D<float4> WaterWindNoise : register(t109);
	// Optional local Stage R2 river surface asset (guarded by IsFluidRiverSurfaceActive()):
	//   t117: Texture2D RGBA8_UNORM linear (Horoshenkov et al. 2013 open-channel anisotropic river spectrum:
	//         RG = linear derivative (-dH/du, -dH/dv) centered at 128/255 with kDerivMax = 2.8, U = cross-stream,
	//         V = streamwise along flowDir; B = wave height; A = FluidFlux WaveDetailFastFoam seed)
	Texture2D<float4> WaterRiverDetailWave : register(t117);

	bool IsEnabled()
	{
		return WaterFlags::HasFlag(WaterFlags::kFlagDynamicWaves);
	}

	bool IsFlowEnabled()
	{
		return WaterFlags::HasFlag(WaterFlags::kFlagWaterFlow);
	}

	bool HasSurfaceAssets()
	{
		return WaterFlags::HasFlag(WaterFlags::kFlagSurfaceAssetsReady);
	}

	bool IsFluidRiverSurfaceActive()
	{
		return WaterFlags::HasAllFlags(WaterFlags::kFlagFluidRiverSurface | WaterFlags::kFlagRiverDetailReady);
	}

	bool HasHydroMap()
	{
		return WaterFlags::HasHydroMap();
	}

	bool IsShorelineActive()
	{
		return WaterFlags::IsShorelineReady();
	}

	// Unified CoastlineCalm handoff (14..46 m offshore): delegates to single definition in WaterFlags.
	float ComputeCoastlineCalm(float a_rawShoreDistM)
	{
		return WaterFlags::ComputeCoastlineCalm(a_rawShoreDistM);
	}

	// Unified wave-depth attenuation shared 1:1 across DS displacement, PS slopes/heights, and ocean whitecap foam.
	float ComputeOceanSwellDepthWeight(float a_waveDepthM, float a_shoreAlpha = 0.0)
	{
		return (a_waveDepthM >= 0.0) ? smoothstep(0.55, 3.20, a_waveDepthM) : (1.0 - smoothstep(0.55, 0.96, a_shoreAlpha));
	}

	float ComputeOceanChopDepthWeight(float a_waveDepthM)
	{
		return (a_waveDepthM >= 0.0) ? smoothstep(0.95, 3.60, a_waveDepthM) : 1.0;
	}

	float ComputeCapillaryDepthWeight(float a_waveDepthM)
	{
		return (a_waveDepthM >= 0.0) ? lerp(0.15, 1.0, smoothstep(0.03, 0.50, a_waveDepthM)) : 1.0;
	}

	// Sample 256x256 world-space WaterHydroMap (R=shoreDistM, GB=offshoreNormalXY, A=openSeaFetch).
	// Falls back cleanly to regional scalar WaterOpenSeaFetch outside the 5x5 loaded grid (e.g., distant LOD water).
	float4 SampleHydroMap(SamplerState a_clampSampler, float2 a_relWorldUnits, float2 a_posAdjustUnits)
	{
		const float fallbackFetch = saturate(FO4SharedData::WaterOpenSeaFetch);
		if (!HasHydroMap())
			return float4(50.0, 0.0, 1.0, fallbackFetch);
		const float2 absWorldXY = a_relWorldUnits + a_posAdjustUnits;
		const float2 uv = (absWorldXY - FO4SharedData::WaterHydroOriginAndExtent.xy) *
		                  FO4SharedData::WaterHydroOriginAndExtent.z;
		if (any(uv < 0.0) || any(uv > 1.0))
			return float4(50.0, 0.0, 1.0, fallbackFetch);
		return WaterHydroMap.SampleLevel(a_clampSampler, uv, 0.0);
	}

	// Sample 512x512 world-space riverbank-aligned river data:
	//   RG = downstream river velocity (m/s), B = riverTurbulence [0..1], A = riffleMask [0..1].
	float4 SampleRiverFlowData(SamplerState a_clampSampler, float2 a_relWorldUnits, float2 a_posAdjustUnits)
	{
		if (!HasHydroMap())
			return 0.0;
		const float2 absWorldXY = a_relWorldUnits + a_posAdjustUnits;
		const float2 uv = (absWorldXY - FO4SharedData::WaterHydroOriginAndExtent.xy) *
		                  FO4SharedData::WaterHydroOriginAndExtent.z;
		if (any(uv < 0.0) || any(uv > 1.0))
			return 0.0;
		return WaterFlowMap.SampleLevel(a_clampSampler, uv, 0.0);
	}

	// Backward-compatible 2D velocity helper (m/s).
	float2 SampleRiverFlowMap(SamplerState a_clampSampler, float2 a_relWorldUnits, float2 a_posAdjustUnits)
	{
		return SampleRiverFlowData(a_clampSampler, a_relWorldUnits, a_posAdjustUnits).xy;
	}

	// Open-ocean mask delegating to single shared ocean-form predicate in WaterUnderwater::ComputeOceanMask.
	float ComputeOceanMaskFromMaterial(
		float a_rawMaxDepthM,
		float a_siltAmount,
		bool a_isInterior,
		float a_openSeaFetch = -1.0)
	{
		return WaterUnderwater::ComputeOceanMask(a_rawMaxDepthM, a_siltAmount, a_isInterior, a_openSeaFetch);
	}

	// 5x5 cell ocean check bit-identical to SharedData::GetWaterData for DS/HS/DFLight passes without PerMaterial b1.
	bool IsCellOcean(float2 a_relWorldXY, float2 a_posAdjustXY)
	{
		if (SharedData::InInterior)
			return false;
		const float2 absPos = a_relWorldXY + a_posAdjustXY;
		const int2 cellInt = int2(floor(absPos / 4096.0) - floor(a_posAdjustXY / 4096.0)) + 2;
		if (cellInt.x < 0 || cellInt.x >= 5 || cellInt.y < 0 || cellInt.y >= 5)
			return false;
		const uint tile = uint(cellInt.x + cellInt.y * 5);
		return (FO4SharedData::WaterCellOceanMask & (1u << tile)) != 0u;
	}

	// Precision-safe periodic world UV in [0, 1)+small offset so distant world coordinates stay jitter-free.
	float2 WorldWaveUv(float2 a_relWorldUnits, float2 a_posAdjustUnits, float a_invDomainUnits)
	{
		return frac(a_posAdjustUnits * a_invDomainUnits) + a_relWorldUnits * a_invDomainUnits;
	}

	// Reoriented Normal Mapping (RNM / UE BlendAngleCorrectedNormals) for Z-up world-space normals.
	float3 BlendRNM(float3 a_base, float3 a_detail)
	{
		const float3 t = a_base + float3(0.0, 0.0, 1.0);
		const float3 u = float3(-a_detail.xy, a_detail.z);
		return normalize(t * dot(t, u) - u * t.z);
	}

	// Decode 2-channel DirectX normal map (R8G8_UNORM, flipG=False), flatten by strength, and rotate
	// tangent XY from wind-aligned UV coordinates back into FO4 Z-up world space (EasyWaterscape M_EasyWaterscape_Master_01).
	float3 DecodeAndRotateDetailNormal(float2 a_rg, float a_strength, float2 a_windDir)
	{
		float2 nxy = (a_rg * 2.0 - 1.0) * a_strength;
		// UV.x runs along windPerp, UV.y runs along windDir (T_SwellWaves_N_03 horizontal crests march along Y).
		const float2 windPerp = float2(-a_windDir.y, a_windDir.x);
		// Flip texture Y (DirectX +V down -> world forward) when transforming into world XY.
		const float2 worldXY = windPerp * nxy.x - a_windDir * nxy.y;
		return normalize(float3(worldXY, sqrt(max(1.0 - saturate(dot(worldXY, worldXY)), 0.05))));
	}

	// EasyWaterscape Motion_2WayChaos: blends two differently scaled/offset panned samples of a normal slice
	// to eliminate linear scrolling stripes on swells & capillary wind ripples.
	float2 Sample2WayChaosNormalRG(
		SamplerState a_wrapSampler,
		float2 a_uv,
		float a_slice,
		float a_timeSec,
		float a_speed)
	{
		const float t = a_timeSec * a_speed;
		const float2 uvA = a_uv + float2(0.1, 0.1) * t;
		const float2 uvB = (a_uv + float2(0.4181, 0.3548)) * 0.75 + float2(-0.1, 0.1) * t;
		const float2 nA = WaterDetailNormals.Sample(a_wrapSampler, float3(uvA, a_slice)).xy;
		const float2 nB = WaterDetailNormals.Sample(a_wrapSampler, float3(uvB, a_slice)).xy;
		return 0.5 * (nA + nB);
	}

	// EasyWaterscape MF_TextureCellBombing: breaks macro ocean tiling across distance using perturbed
	// Voronoi cells (WaterVoronoiLut: RG=offset, B=scale, A=smooth cell-border blend mask).
	// Shared single helper across DS displacement, PS slope, and PS foam with exact modulo-1 periodic
	// cycle compensation frac(tileIndex * scale) so crossing 64 m PosAdjust grid lines produces zero pop.
	struct CellBombingC0
	{
		float2 baseUv;
		float2 tileIndex;  // integer 64 m cycle index floor(posAdjust * kInvDomainUnits.x)
		float2 bombUv;
		float scaleVar;
		float blendWeight;
		bool active;
	};

	CellBombingC0 ComputeCellBombingC0(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float a_distM)
	{
		CellBombingC0 cb;
		const float2 scaledOrigin = a_posAdjustUnits * kInvDomainUnits.x;
		cb.tileIndex = floor(scaledOrigin);
		cb.baseUv = frac(scaledOrigin) + a_relWorldUnits * kInvDomainUnits.x;
		cb.bombUv = cb.baseUv;
		cb.scaleVar = 1.0;
		cb.blendWeight = 0.0;
		cb.active = false;
		if (!HasSurfaceAssets() || a_distM < 45.0)
			return cb;

		// TileBreakStartOffset -> +TileBreakBlendRange (EasyWaterscape StormySea metric ~45..135 m).
		const float distBlend = smoothstep(45.0, 135.0, a_distM);
		// Voronoi cell grid covers ~16x macro patch (~1.1 km macro Voronoi tiling).
		const float2 vorUv = cb.baseUv * 0.065 + frac(cb.tileIndex * 0.065);
		const float4 vor = WaterVoronoiLut.SampleLevel(a_wrapSampler, vorUv, 0.0);
		cb.scaleVar = lerp(1.32, 0.72, vor.b);
		cb.bombUv = cb.baseUv * cb.scaleVar + frac(cb.tileIndex * cb.scaleVar) + vor.rg * 0.85;
		cb.blendWeight = distBlend * vor.a;
		cb.active = true;
		return cb;
	}

	float3 SampleCellBombedDisplacementC0(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float a_distM,
		float a_mip)
	{
		const CellBombingC0 cb = ComputeCellBombingC0(a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, a_distM);
		const float3 dBase = WaterWaveDisplacement.SampleLevel(a_wrapSampler, float3(cb.baseUv, 0.0), a_mip).xyz;
		if (!cb.active)
			return dBase;

		const float3 dBomb = WaterWaveDisplacement.SampleLevel(a_wrapSampler, float3(cb.bombUv, 0.0), a_mip).xyz;
		return lerp(dBase, dBomb, cb.blendWeight);
	}

	float2 SampleCellBombedSlopeC0(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float2 a_ddxGrad,
		float2 a_ddyGrad,
		float a_distM,
		bool a_explicitLod0)
	{
		const CellBombingC0 cb = ComputeCellBombingC0(a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, a_distM);
		const float2 ddxUv = a_ddxGrad * kInvDomainUnits.x;
		const float2 ddyUv = a_ddyGrad * kInvDomainUnits.x;
		const float2 sBase = a_explicitLod0 ?
		                         WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(cb.baseUv, 0.0), 0.0).xy :
		                         WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(cb.baseUv, 0.0), ddxUv, ddyUv).xy;
		if (!cb.active)
			return sBase;

		// Pass analytic scaled derivatives to prevent Voronoi cell-edge mip seams, and multiply slope by scaleVar
		// per chain rule d/dx h(s*x) = s * h'(s*x) so bombed normals match displaced geometry slopes 1:1.
		const float2 sBomb = (a_explicitLod0 ?
									 WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(cb.bombUv, 0.0), 0.0).xy :
									 WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(cb.bombUv, 0.0), ddxUv * cb.scaleVar, ddyUv * cb.scaleVar).xy) *
		                     cb.scaleVar;
		return lerp(sBase, sBomb, cb.blendWeight);
	}

	// Smooth world-space value noise in [0, 1] for spatially coherent dual-phase flow jitter (Vlachos 2010).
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

	// Compute world-space river flow velocity (m/s) + bed-slope turbulence/riffleMask strictly from automatic
	// world-space WaterFlowMap (t114) layered with real-time SceneDepth grad(D) potential-flow deflection around
	// bridge piers, rocks, and wrecks. Completely decoupled from wind direction.
	float2 ComputeFlowVelocity(
		SamplerState a_clampSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float2 a_worldM,
		float2 a_obsGradWorld,
		float a_obsProx,
		bool a_isInterior,
		out float a_wakeBoost,
		out float a_riverTurbulence,
		out float a_riffleMask)
	{
		a_wakeBoost = 0.0;
		a_riverTurbulence = 0.0;
		a_riffleMask = 0.0;
		if (a_isInterior)
			return 0.0;

		// Stage W4A: Scale downstream river velocity by unified watershed discharge & storm-runoff factor
		// (0.80x calm fog -> 1.00x fair clear -> 1.10x windy overcast -> 1.45-1.60x active rainstorm runoff).
		const float flowScale = (FO4SharedData::WaterWeatherState.z > 0.01) ? clamp(FO4SharedData::WaterWeatherState.z, 0.65, 1.80) : 1.0;
		const float4 flowData = SampleRiverFlowData(a_clampSampler, a_relWorldUnits, a_posAdjustUnits);
		float2 vel = flowData.xy * flowScale;
		const float baseSpeed = length(vel);
		if (baseSpeed <= 0.015)
			return 0.0;

		a_riverTurbulence = saturate(flowData.z);
		a_riffleMask = saturate(flowData.w);

		const float2 baseDir = vel / baseSpeed;
		const float gradLen = length(a_obsGradWorld);
		const float deflectW = saturate(a_obsProx) * saturate(gradLen * 1.40);
		if (deflectW > 1e-3 && gradLen > 1e-4) {
			const float2 obsN = a_obsGradWorld / gradLen;
			const float vn = dot(vel, obsN);
			vel -= obsN * (vn * 0.94 * deflectW);

			const float align = dot(baseDir, obsN);
			const float flank = (1.0 - abs(align)) * deflectW;
			vel *= (1.0 + 0.45 * flank);

			const float2 obsT = float2(-obsN.y, obsN.x);
			const float sideSign = (sin(a_worldM.x * 0.55 + a_worldM.y * 0.55) >= 0.0) ? 1.0 : -1.0;
			const float headOn = saturate(-align - 0.50) * deflectW;
			const float leeWake = saturate(align - 0.25) * deflectW;
			vel += obsT * (baseSpeed * (0.40 * headOn * sideSign + 0.30 * leeWake * sin(SharedData::Timer * 1.4 + a_worldM.x * 0.9)));

			a_wakeBoost = deflectW * saturate(baseSpeed / 0.45) * (0.35 + 0.50 * saturate(-align + 0.35));
		}

		return vel;
	}

	// Stage R2/R4: Exact UE 5.7 FluidFlux MF_FluidDetailWave + MF_AdvectUV3 + Deliot & Heitz (2019, SIGGRAPH)
	// variance-preserving 3-phase flow advection on native T_DetailWaveTexture_02 (WaterRiverDetailWave t117):
	//   - RG = verified DirectX-native linear derivative (-dH/dx, -dH/dy) centered at 128/255 (Corr < -0.94, zero Y-flip)
	//   - B  = wave height [0..1], A = WaveDetailFastFoam crest foam seed (correlated +0.52 with height)
	//   - Exact MF_AdvectUV3 3-phase raised-cosine weights (0, 1/3, 2/3) & UV offsets (0,0), (0.33,0.66), (0.66,0.33)
	//   - Phase-locked 1:1 with WaterFoam::SampleFluidRiverFoamNSH3Phase (same continuous flowVel & 3.2 s primary cycle)
	//     so turbulent water wave ridges and surface foam travel together with zero disconnection.
	float2 SampleFluidRiverDetailWave3Phase(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float2 a_ddxGradUnits,
		float2 a_ddyGradUnits,
		float2 a_flowVelMps,
		float a_tileM,
		float a_cycleSec,
		float a_timeSec,
		float a_slopeAmp,
		out float a_outWaveCrest)
	{
		static const float kMeanCrestA = 0.111;
		const float invTileUnits = kUnitsToMeters / a_tileM;
		const float invTileM = rcp(a_tileM);

		const float2 baseUv = frac(a_posAdjustUnits * invTileUnits) + a_relWorldUnits * invTileUnits;
		const float2 ddxUv = a_ddxGradUnits * invTileUnits;
		const float2 ddyUv = a_ddyGradUnits * invTileUnits;
		const float2 flowUvVel = a_flowVelMps * invTileM;

		const float basePhase = a_timeSec / a_cycleSec;
		const float3 phases = frac(basePhase + float3(0.0, 1.0 / 3.0, 2.0 / 3.0));
		const float3 weights = (1.0 - cos(phases * 6.2831853)) * (1.0 / 3.0);

		const float2 uv0 = baseUv - flowUvVel * ((phases.x - 0.5) * a_cycleSec);
		const float2 uv1 = baseUv + float2(0.33, 0.66) - flowUvVel * ((phases.y - 0.5) * a_cycleSec);
		const float2 uv2 = baseUv + float2(0.66, 0.33) - flowUvVel * ((phases.z - 0.5) * a_cycleSec);

		const float4 s0 = WaterRiverDetailWave.SampleGrad(a_wrapSampler, uv0, ddxUv, ddyUv);
		const float4 s1 = WaterRiverDetailWave.SampleGrad(a_wrapSampler, uv1, ddxUv, ddyUv);
		const float4 s2 = WaterRiverDetailWave.SampleGrad(a_wrapSampler, uv2, ddxUv, ddyUv);
		const float4 blended = s0 * weights.x + s1 * weights.y + s2 * weights.z;

		// Deliot & Heitz (2019) variance-preserving contrast restoration eliminates 3-phase averaging softness.
		const float invStd = rsqrt(max(dot(weights, weights), 1.0 / 3.0));
		const float2 derivXY = (blended.rg - (128.0 / 255.0)) * (2.0 * invStd * a_slopeAmp);
		a_outWaveCrest = saturate(kMeanCrestA + (blended.a - kMeanCrestA) * invStd);
		return derivXY;
	}

	// Variance-preserving dual-phase Vlachos (2010) world-aligned flow advection for a detail normal slice.
	// Uses world-aligned rotated basis (eU, eV) rather than spatially varying flowDir UVs so curved bends
	// and bridge-pier deflections produce zero Moire UV shear at any world coordinate.
	float3 SampleFlowAdvectedDetailNormal(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float a_slice,
		float a_scaleM,
		float2 a_eU,
		float2 a_eV,
		float2 a_flowVelMps,
		float a_phase0,
		float a_phase1,
		float a_blend,
		float a_varNorm,
		float a_cycleSec,
		float a_strength)
	{
		const float invScaleUnits = kUnitsToMeters / a_scaleM;
		const float invScaleM = rcp(a_scaleM);
		const float2 baseOriginUv = frac(float2(dot(a_posAdjustUnits, a_eU), dot(a_posAdjustUnits, a_eV)) * invScaleUnits);
		const float2 baseUv = baseOriginUv + float2(dot(a_relWorldUnits, a_eU), dot(a_relWorldUnits, a_eV)) * invScaleUnits;
		const float2 flowUvVel = float2(dot(a_flowVelMps, a_eU), dot(a_flowVelMps, a_eV)) * invScaleM;
		const float2 uv0 = baseUv - flowUvVel * ((a_phase0 - 0.5) * a_cycleSec);
		const float2 uv1 = baseUv - flowUvVel * ((a_phase1 - 0.5) * a_cycleSec);
		const float2 n0 = WaterDetailNormals.Sample(a_wrapSampler, float3(uv0, a_slice)).xy * 2.0 - 1.0;
		const float2 n1 = WaterDetailNormals.Sample(a_wrapSampler, float3(uv1, a_slice)).xy * 2.0 - 1.0;
		const float2 nxy = lerp(n0, n1, a_blend) * (a_varNorm * a_strength);
		// DirectX normal map (+R along +eU, +G along -eV).
		const float2 worldXY = a_eU * nxy.x - a_eV * nxy.y;
		return normalize(float3(worldXY, sqrt(max(1.0 - saturate(dot(worldXY, worldXY)), 0.05))));
	}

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

	// Delegates to single shared swell-group envelope in WaterFlags.
	float SwellGroupEnvelope(float2 a_worldM, float a_timeSec)
	{
		return WaterFlags::SwellGroupEnvelope(a_worldM, a_timeSec);
	}

	float3 Hash23(float2 p)
	{
		float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
		p3 += dot(p3, p3.yzx + 33.33);
		return frac((p3.xxy + p3.yzz) * p3.zyx);
	}

	// Single layer of expanding concentric raindrop rings (Sebastien Lagarde 2013 "Water Drop 2a"),
	// with distance-adaptive ring width so mid-range rivers (12-38 m) stay crisp and alias-free.
	float2 RainRippleLayer(float2 a_worldM, float a_cellScale, float a_timeSec, float a_phaseOffset, float a_distT)
	{
		const float2 uv = a_worldM * a_cellScale;
		const float2 cell = floor(uv);
		const float2 local = frac(uv);
		const float bandK = lerp(240.0, 95.0, a_distT);
		const float sinFreq = lerp(58.0, 36.0, a_distT);

		// Mathematical exact 2x2 nearest-quadrant optimization: since center in [0.15, 0.85] and maxRadius = 0.46,
		// the far cell edge is always >= 0.65 > 0.46 away, so 4 quadrant cells are 100% bit-identical to 3x3 (2.25x faster).
		const int ox = (local.x < 0.5) ? -1 : 0;
		const int oy = (local.y < 0.5) ? -1 : 0;
		const float maxRadius = 0.46;
		const float maxRadius2 = maxRadius * maxRadius;

		float2 slope = 0.0;
		[unroll] for (int iy = 0; iy <= 1; ++iy)
		{
			[unroll] for (int ix = 0; ix <= 1; ++ix)
			{
				const int dx = ox + ix;
				const int dy = oy + iy;
				const float2 neighbor = cell + float2(dx, dy);
				const float3 rnd = Hash23(neighbor + a_phaseOffset * 17.3);
				const float2 center = float2(dx, dy) + 0.15 + 0.70 * rnd.xy;
				const float2 delta = local - center;
				const float dist2 = dot(delta, delta);
				if (dist2 < maxRadius2 && dist2 > 1e-8) {
					const float dist = sqrt(dist2);
					const float t = frac(a_timeSec * 0.95 + rnd.z + a_phaseOffset);
					const float waveFront = t * maxRadius;
					const float ringDist = dist - waveFront;
					const float band = exp(-ringDist * ringDist * bandK);
					const float life = (1.0 - t) * (1.0 - t) * smoothstep(0.0, 0.07, t);
					const float radialFade = 1.0 - smoothstep(maxRadius * 0.62, maxRadius, dist);
					const float dRing = -sin(ringDist * sinFreq) * band * life * radialFade;
					slope += (delta / dist) * dRing;
				}
			}
		}
		return slope;
	}

	// Multi-scale world-space raindrop ripples driven by W4A/W6.2 rainImpact / rainRippleRate.
	// Physically disrupted by open-ocean wind waves so stormy seas don't look like giant oil bubbles,
	// while rivers, creeks, sheltered ponds, and marshes receive crisp concentric raindrop rings across 0-42 m.
	float2 EvaluateRainRipples(float2 a_worldM, float a_distM, float a_oceanMask, bool a_isInterior)
	{
		if (a_isInterior || a_distM > 45.0)
			return 0.0;

		const float rainRate = max(saturate(FO4SharedData::WaterWeatherState.w), max(FO4SharedData::WeatherWetnessState.z, FO4SharedData::WeatherWindState.w));
		if (rainRate <= 0.01)
			return 0.0;

		const float distFade = 1.0 - smoothstep(14.0, 44.0, a_distM);
		// Raindrop rings appear on calm rivers, creeks, ponds, and sheltered shores; suppressed on open-ocean wind swells.
		const float chopDisruption = 1.0 - saturate(a_oceanMask);
		if (chopDisruption <= 0.08)
			return 0.0;
		const float t = SharedData::Timer;
		const float distT = smoothstep(8.0, 34.0, a_distM);

		float2 slope = 0.0;
		// Broad mid-range splash rings stay distinct across wide river basins (Charles River 12-38 m).
		slope += 0.90 * RainRippleLayer(a_worldM + float2(-2.3, 5.1), 0.92, t * 0.84, 0.19, distT);
		slope += RainRippleLayer(a_worldM, 1.55, t * 0.98, 0.00, distT);
		if (a_distM < 18.0) {
			const float fineFade = 1.0 - smoothstep(10.0, 18.0, a_distM);
			slope += (0.85 * fineFade) * RainRippleLayer(a_worldM + float2(4.1, 7.3), 2.45, t * 1.14, 0.37, distT * 0.5);
		}
		return slope * (0.42 * saturate(rainRate) * distFade * chopDisruption);
	}

	// Sample waves cleanly separated by water-body physics (Stage W3A 2-slice 512x512 FFT + Stage W3B Hydro/FlowMap):
	//   - Open ocean (oceanMask=1): Slice 0 (64.0 m, 0.125 m/texel, ~25,000 coupled Fourier modes) synchronized
	//     1:1 with DS 4x4 sub-patch 3D WPO + subtle Slice 1 (11.3 m) micro-glitter overlay.
	//   - Flowing inland rivers/creeks (oceanMask=0, flowSpeed>0): zero ocean Slice 0 swells; wind-marching FFT
	//     attenuated so downstream WaterFlowMap (t114) ripples + pier wakes strictly dominate regardless of wind.
	//   - Calm ponds/lakes/marshes (oceanMask=0, flowSpeed=0): gentle wind-driven Slice 1 ripples + raindrop rings.
	float2 SampleWaveSlope(
		SamplerState a_wrapSampler,
		SamplerState a_clampSampler,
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
		bool a_explicitLod0,
		float a_siltAmount,
		out float a_outOpenSeaFetch,
		out float a_outShoreDistM,
		out float2 a_outFlowVel,
		out float a_outWakeBoost,
		out float a_outRiverTurbulence,
		out float a_outRiffleMask,
		bool a_allowRainRipples = true)
	{
		const float rawMaxDepthM = a_maxDepthUnits * kUnitsToMeters;
		const float maxDepthM = clamp(rawMaxDepthM, 0.35, 25.0);
		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * kUnitsToMeters;
		const float4 hydro = a_isInterior ? float4(50.0, 0.0, 1.0, 0.0) : SampleHydroMap(a_clampSampler, a_relWorldUnits, a_posAdjustUnits);
		a_outOpenSeaFetch = hydro.a;
		a_outShoreDistM = hydro.r;
		const float oceanMask = ComputeOceanMaskFromMaterial(rawMaxDepthM, a_siltAmount, a_isInterior, hydro.a);
		const float seaState = saturate(FO4SharedData::WaterWeatherState.x);
		const float riverChop = saturate(FO4SharedData::WaterWeatherState.y);

		// Evaluate automatic world-space river flow velocity + bed-slope turbulence/riffleMask + real-time pier deflection.
		a_outFlowVel = 0.0;
		a_outWakeBoost = 0.0;
		a_outRiverTurbulence = 0.0;
		a_outRiffleMask = 0.0;
		const bool queryFlow = IsFlowEnabled() && !a_isInterior && !a_isLod && (a_distM < 185.0) && (oceanMask < 0.90);
		if (queryFlow) {
			a_outFlowVel = ComputeFlowVelocity(
				a_clampSampler, a_relWorldUnits, a_posAdjustUnits, worldM, a_obsGradWorld, a_obsProx, a_isInterior,
				a_outWakeBoost, a_outRiverTurbulence, a_outRiffleMask);
		}
		const float flowSpeed = length(a_outFlowVel);
		const bool useFlow = queryFlow && (flowSpeed > 0.015);
		const float flowDominance = useFlow ? (saturate(flowSpeed / 0.22) * (1.0 - oceanMask)) : 0.0;

		// Strict open-ocean gating: rivers, creeks, lakes, marshes, and interior pools NEVER run 64 m ocean swells.
		// Unified CoastlineCalm handoff (shared 1:1 with DS_Main & WaterFoam): calms offshore wind-driven
		// FFT swells smoothly from 100% -> 8% across 14..46 m as shore-normal Cnoidal rollers take over.
		const float coastCalm = (IsShorelineActive() && oceanMask > 0.01) ? ComputeCoastlineCalm(hydro.r) : 1.0;
		float w0 = oceanMask * coastCalm;
		const float distFade1Ocean = a_isLod ? 0.0 : (1.0 - smoothstep(22.0, 85.0, a_distM));
		const float distFade1Inland = a_isLod ? 0.0 : (1.0 - smoothstep(35.0, 130.0, a_distM));
		const float w1Ocean = lerp(0.08, 0.28, seaState) * distFade1Ocean * lerp(0.78, 1.0, coastCalm);
		const float w1InlandBase = (a_isInterior ? 0.12 : (lerp(0.24, 0.56, smoothstep(0.4, 4.5, maxDepthM)) * lerp(0.58, 1.25, riverChop))) * distFade1Inland;
		// On flowing rivers with FluidFlux 3-Phase river surface active, suppress wind-marching 11.3 m ocean FFT
		// Slice 1 to 3% so cross-wind ocean chop never pollutes glossy liquid river waves (Stage R2).
		// Keep existing 14% EasyWaterscape attenuation when FluidRiverSurface=false for bit-identical baseline.
		const bool fluidRiverActive = IsFluidRiverSurfaceActive();
		const float riverFftAtten = fluidRiverActive ? 0.03 : 0.14;
		const float w1Inland = (HasSurfaceAssets() || fluidRiverActive) ? (w1InlandBase * lerp(1.0, riverFftAtten, flowDominance)) : w1InlandBase;
		float w1 = lerp(w1Inland, w1Ocean, oceanMask);

		// Unified shallow-water wave dissipation matching DS_Main 1:1 via shared wave-depth helpers.
		w0 *= ComputeOceanSwellDepthWeight(a_vertDepthM, a_shoreAlpha);
		w1 *= ComputeCapillaryDepthWeight(a_vertDepthM);

		const float env = (oceanMask > 0.01) ? SwellGroupEnvelope(worldM, SharedData::Timer) : 1.0;
		w0 *= env;

		// Use native upscaler MipBias only (never blur 512x512 FFT by legacy static-texture WaterNormalMipBias).
		const float mipScale = exp2(max(SharedData::MipBias, 0.0));
		const float2 ddxGrad = a_ddxRelUnits * mipScale;
		const float2 ddyGrad = a_ddyRelUnits * mipScale;

		float flowPhase0 = 0.0;
		float flowPhase1 = 0.5;
		float flowBlend = 0.0;
		float flowVarNorm = 1.0;
		const float kFlowCycle = 3.2;
		if (useFlow) {
			w1 *= (1.0 + a_outWakeBoost * (1.0 - smoothstep(20.0, 75.0, a_distM)));
			const float pNoise = SmoothFlowNoise(worldM);
			flowPhase0 = frac(SharedData::Timer / kFlowCycle + pNoise);
			flowPhase1 = frac(flowPhase0 + 0.5);
			flowBlend = abs(2.0 * flowPhase0 - 1.0);
			flowVarNorm = rsqrt(max(flowBlend * flowBlend + (1.0 - flowBlend) * (1.0 - flowBlend), 0.25));
		}

		float2 totalSlope = 0.0;
		if (w0 > 1e-4) {
			const float2 s0 = SampleCellBombedSlopeC0(
				a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, ddxGrad, ddyGrad, a_distM, a_explicitLod0);
			totalSlope += s0 * w0;
		}
		if (w1 > 1e-4) {
			float2 s1;
			if (useFlow) {
				s1 = SampleFlowAdvectedCascade(
					a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, ddxGrad, ddyGrad, kInvDomainUnits.y, 1.0,
					a_outFlowVel, flowPhase0, flowPhase1, flowBlend, flowVarNorm, kFlowCycle, a_explicitLod0);
			} else {
				const float2 uv1 = WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, kInvDomainUnits.y);
				s1 = a_explicitLod0 ?
				         WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(uv1, 1.0), 0.0).xy :
				         WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(uv1, 1.0), ddxGrad * kInvDomainUnits.y, ddyGrad * kInvDomainUnits.y).xy;
			}
			totalSlope += s1 * w1;
		}

		if (!a_isLod && a_allowRainRipples) {
			// Also allow raindrop rings on sheltered shallow river/creek waters where ocean swells are damped out.
			const float effectiveOcean = oceanMask * ((a_vertDepthM >= 0.0) ? smoothstep(1.8, 4.5, a_vertDepthM) : 1.0);
			totalSlope += EvaluateRainRipples(worldM, a_distM, effectiveOcean, a_isInterior);
		}

		return totalSlope;
	}

	// Sample physical 3D ocean wave elevation (meters above mean sea level) for wave-crest SSS modulation.
	float SampleWaveHeightM(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float a_distM,
		float a_maxDepthUnits,
		float a_vertDepthM,
		bool a_isInterior,
		float a_siltAmount = 0.66,
		float a_openSeaFetch = -1.0,
		float a_rawShoreDistM = 60.0)
	{
		if (a_isInterior || !IsEnabled())
			return 0.0;

		const float rawMaxDepthM = a_maxDepthUnits * kUnitsToMeters;
		const float oceanMask = ComputeOceanMaskFromMaterial(rawMaxDepthM, a_siltAmount, a_isInterior, a_openSeaFetch);
		if (oceanMask <= 1e-3)
			return 0.0;

		const float coastCalm = IsShorelineActive() ? ComputeCoastlineCalm(a_rawShoreDistM) : 1.0;
		const float d0W = ComputeOceanSwellDepthWeight(a_vertDepthM) * coastCalm;
		if (d0W <= 1e-3)
			return 0.0;

		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * kUnitsToMeters;
		const float env = SwellGroupEnvelope(worldM, SharedData::Timer);
		// Sample 512x512 Slice 0 mip 0 at exact undisplaced Lagrangian XY matching DS_Main 1:1.
		return SampleCellBombedDisplacementC0(a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, a_distM, 0.0).z * (env * d0W * oceanMask);
	}

	// Evaluate full W2.5/W3B surface normal AND EasyWaterscape spatially-varying surface roughness:
	//   - Open ocean: 512^2 FFT swells + Sea Currents + Far Swells + Wind Gust ripples
	//   - Flowing rivers/creeks: 3-octave world-aligned dual-phase Vlachos current ripples strictly following WaterFlowMap (t114)
	//   - Calm ponds/lakes: gentle wind-rippled liquid mirror sheen
	void ComputeSurface(
		SamplerState a_wrapSampler,
		SamplerState a_clampSampler,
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
		bool a_explicitLod0,
		out float3 a_outNormal,
		out float a_outSurfaceRoughness,
		out float a_outRiverWaveCrest,
		float a_siltAmount = 0.66,
		bool a_sslrFast = false)
	{
		a_outRiverWaveCrest = 0.0;
		float openSeaFetch = 0.0;
		float shoreDistM = 50.0;
		float2 flowVel = 0.0;
		float wakeBoost = 0.0;
		float riverTurbulence = 0.0;
		float riffleMask = 0.0;
		const float2 slope = SampleWaveSlope(
			a_wrapSampler, a_clampSampler, a_relWorldUnits, a_posAdjustUnits, a_ddxRelUnits, a_ddyRelUnits, a_distM,
			a_maxDepthUnits, a_shoreAlpha, a_vertDepthM, a_obsGradWorld, a_obsProx, a_isInterior, a_isLod, a_explicitLod0,
			a_siltAmount, openSeaFetch, shoreDistM, flowVel, wakeBoost, riverTurbulence, riffleMask, !a_sslrFast);

		float3 N = normalize(float3(-slope.x, -slope.y, 1.0));

		const float rawMaxDepthM = a_maxDepthUnits * kUnitsToMeters;
		const float oceanMask = ComputeOceanMaskFromMaterial(rawMaxDepthM, a_siltAmount, a_isInterior, openSeaFetch);
		const float windSpeed = length(FO4SharedData::WeatherWindState.xy);
		const float seaState = saturate(FO4SharedData::WaterWeatherState.x);
		const float riverChop = saturate(FO4SharedData::WaterWeatherState.y);
		const float rainImp = saturate(FO4SharedData::WaterWeatherState.w);
		// Stage W4A + R4: Unified weather-driven roughness across ocean & inland rivers/creeks.
		// Clear shallow FluidFlux creeks use crisp glass-like liquid roughness (0.010..0.018 in calm/clear weather)
		// to eliminate broad waxy/oily specular sheen while ocean roughness stays 100% bit-identical.
		const bool fluidRiverActive = IsFluidRiverSurfaceActive();
		const float inlandRough = fluidRiverActive ?
		                              (lerp(0.010, 0.032, riverChop) + 0.012 * rainImp) :
		                              (lerp(0.016, 0.045, riverChop) + 0.014 * rainImp);
		const float oceanRough = lerp(0.020, 0.072, seaState) + 0.022 * rainImp;
		float baseRough = a_isInterior ? 0.032 : lerp(inlandRough, oceanRough, oceanMask);
		const float distRoughBlend = a_isInterior ? 0.0 : smoothstep(110.0, 560.0, a_distM);
		const float distantRough = lerp(lerp(0.14, 0.24, riverChop), lerp(0.18, 0.34, seaState), oceanMask) + 0.018 * rainImp;

		const bool hasSurfaceAssets = HasSurfaceAssets();
		if (a_isInterior || (!hasSurfaceAssets && !fluidRiverActive) || a_explicitLod0) {
			a_outNormal = N;
			a_outSurfaceRoughness = lerp(baseRough, distantRough, distRoughBlend);
			return;
		}

		const float openWaterMask = oceanMask;
		const float shallowFade = (a_vertDepthM >= 0.0) ? smoothstep(0.03, 0.18, a_vertDepthM) : (1.0 - smoothstep(0.55, 0.95, a_shoreAlpha));
		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * kUnitsToMeters;
		const float2 windXY = FO4SharedData::WeatherWindState.xy;
		const float2 windDir = (windSpeed > 0.25) ? (windXY / windSpeed) : float2(0.8660254, 0.5);
		const float2 windPerp = float2(-windDir.y, windDir.x);
		// Wind-aligned UV coordinates (in meters): u = cross-wind, v = along-wind.
		const float2 worldWindM = float2(dot(worldM, windPerp), dot(worldM, windDir));
		const float t = SharedData::Timer;

		const float flowSpeed = length(flowVel);
		const float flowDominance = saturate(flowSpeed / 0.22) * (1.0 - openWaterMask);
		const float mipScale = exp2(max(SharedData::MipBias, 0.0));
		const float2 ddxGrad = a_ddxRelUnits * mipScale;
		const float2 ddyGrad = a_ddyRelUnits * mipScale;

		// --- Non-Ocean River / Creek Current Surface (Stage R2 FluidFlux 3-Phase OR Stage W3B Legacy Fallback) ---
		const float riverMaxDistM = fluidRiverActive ? 185.0 : 130.0;
		float fluidRiverRoughBoost = 0.0;
		if (!a_isLod && openWaterMask < 0.99 && a_distM < riverMaxDistM) {
			const float riverDistFade = fluidRiverActive ?
			                                (1.0 - smoothstep(82.0, 182.0, a_distM)) :
			                                (1.0 - smoothstep(55.0, 128.0, a_distM));
			const float riverShare = (1.0 - openWaterMask) * riverDistFade * shallowFade;
			if (riverShare > 0.01) {
				if (flowSpeed > 0.025) {
					const float flowVis = saturate(flowSpeed / 0.35);
					const float rivWeatherAmp = lerp(0.60, 1.32, riverChop) * lerp(1.0, 1.15, rainImp);

					if (fluidRiverActive) {
						// Stage R2/R4: Exact UE 5.7 FluidFlux MF_FluidDetailWave 3-Phase continuous flow advection on
						// native T_DetailWaveTexture_02, phase-locked 1:1 with WaterFoam (3.2 s cycle, same flowVel).
						// Calibrated to hydraulic energy (MI_RiverSurfaceOver DetailWaveLength=8.0 m, DetailWaveHeight=18 cm):
						//   - Calm wide rivers (Charles River) & quiet pools: gentle silky ripples preserving mirror reflections
						//   - Brisk forest creeks & shallow cobble rapids (Sanctuary Creek): crisp glistening turbulent ridges
						//     that feed synchronized WaveDetailFastFoam directly to WaterFoam so foam sits on real wave crests.
						const float wideShare = smoothstep(7.0, 22.0, shoreDistM);
						const float rapidFactor = max(riffleMask, riverTurbulence * 0.75);
						const float speedDrive = smoothstep(0.12, 0.72, flowSpeed);

						// Layer A: Calibrated to UE 5.7 MI_RiverSurfaceOver (DetailWaveLength=800cm, DetailWaveHeight=18cm,
						// StateVelocityMax=4.0 m/s -> MF_WaveSampleDecode): calm shallow 0.7 m/s creeks keep ultra-taut,
						// crystal-clear liquid glass tension (~3-6 deg gentle slopes, zero chunky 1m Worley oil-blobs!),
						// while steep cobble rapids lift cleanly to ~10-13 deg sparkling crests, phase-locked 1:1 with WaterFoam (3.2 s).
						const float calmAmp = lerp(0.048, 0.034, wideShare);
						const float rapidAmp = lerp(0.118, 0.074, wideShare);
						const float mainAmp = lerp(calmAmp, rapidAmp, rapidFactor) * lerp(0.70, 1.15, speedDrive) *
						                      (1.0 + 0.32 * wakeBoost) * rivWeatherAmp * riverShare;
						float waveCrestA = 0.0;
						float2 fluidNormalXY = SampleFluidRiverDetailWave3Phase(
							a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, ddxGrad, ddyGrad,
							flowVel, 8.0, 3.2, t, mainAmp, waveCrestA);

						// Layer B: Fine sunlit streamwise micro-ripples (2.5 m tile, 2.2 s cycle; skipped in a_sslrFast).
						// Elongated gently along local current (aniso 1.45:1) to break up isotropic Worley roundness and
						// catch delicate crisp shallow-creek glints while leaving underwater cobbles & planks crystal-clear.
						float waveCrestB = 0.0;
						const float nearRiffleFade = a_sslrFast ? 0.0 : (riverShare * (1.0 - smoothstep(16.0, 52.0, a_distM)));
						if (nearRiffleFade > 0.01) {
							const float riffleEnergy = saturate(riffleMask * 0.85 + riverTurbulence * 0.40 + wakeBoost * 0.65 + (1.0 - wideShare) * 0.10);
							const float fineAmp = lerp(0.014, 0.068, riffleEnergy) * lerp(0.68, 1.12, speedDrive) * rivWeatherAmp * nearRiffleFade;
							if (fineAmp > 0.004) {
								float2 fineDeriv = SampleFluidRiverDetailWave3Phase(
									a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, ddxGrad, ddyGrad,
									flowVel, 2.5, 2.2, t, fineAmp, waveCrestB);
								const float2 fDir = flowVel / max(flowSpeed, 1e-4);
								const float fAlong = dot(fineDeriv, fDir);
								const float2 fCross = fineDeriv - fDir * fAlong;
								// Streamwise stretching: softer along-stream slope, crisp slender cross-stream flow filaments.
								fluidNormalXY += fDir * (fAlong * 0.72) + fCross * 1.12;
							}
						}

						// Synchronized WaveDetailFastFoam (MF_FluidDetailWave.T3D:35) driven by the exact wave crests shaded above.
						const float crestBlend = saturate(waveCrestA * 0.65 + waveCrestB * 0.55);
						a_outRiverWaveCrest = crestBlend * saturate(speedDrive * lerp(0.35, 1.0, rapidFactor)) * riverShare;

						N = normalize(float3(N.xy + fluidNormalXY * N.z, N.z));
						fluidRiverRoughBoost = (0.004 * riffleMask + 0.002 * riverTurbulence) * riverShare;
					} else if (hasSurfaceAssets) {
						const float pNoise = WaterWindNoise.Sample(a_wrapSampler, worldM / 18.0).a;

						// Octave A: Medium river current boils (T_SwellWaves_N_02, 8.5 m scale, 4.6 s cycle).
						const float pA0 = frac(t / 4.6 + pNoise);
						const float pA1 = frac(pA0 + 0.5);
						const float bA = abs(2.0 * pA0 - 1.0);
						const float vA = rsqrt(max(bA * bA + (1.0 - bA) * (1.0 - bA), 0.25));
						const float3 boilN = SampleFlowAdvectedDetailNormal(
							a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, 0.0, 8.5,
							float2(1.0, 0.0), float2(0.0, 1.0), flowVel, pA0, pA1, bA, vA, 4.6,
							(0.14 + 0.12 * flowVis) * rivWeatherAmp * riverShare);
						N = BlendRNM(N, boilN);

						// Octave B: Primary directional river ripples (T_SwellWaves_N_03, 3.4 m scale, +37 deg, 3.2 s cycle).
						const float pB0 = frac(t / 3.2 + pNoise * 1.37 + 0.23);
						const float pB1 = frac(pB0 + 0.5);
						const float bB = abs(2.0 * pB0 - 1.0);
						const float vB = rsqrt(max(bB * bB + (1.0 - bB) * (1.0 - bB), 0.25));
						const float3 streamN = SampleFlowAdvectedDetailNormal(
							a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, 1.0, 3.4,
							float2(0.7986, 0.6018), float2(-0.6018, 0.7986), flowVel, pB0, pB1, bB, vB, 3.2,
							(0.18 + 0.18 * flowVis) * (1.0 + 0.65 * wakeBoost) * rivWeatherAmp * riverShare);
						N = BlendRNM(N, streamN);

						// Octave C: Fine close-up creek & bridge-pier wake ripples (T_SwellWaves_N_03, 1.75 m, -28 deg, 2.3 s).
						const float nearShare = a_sslrFast ? 0.0 : (riverShare * (1.0 - smoothstep(18.0, 58.0, a_distM)));
						if (nearShare > 0.01) {
							const float pC0 = frac(t / 2.3 + pNoise * 1.73 + 0.61);
							const float pC1 = frac(pC0 + 0.5);
							const float bC = abs(2.0 * pC0 - 1.0);
							const float vC = rsqrt(max(bC * bC + (1.0 - bC) * (1.0 - bC), 0.25));
							const float3 fineN = SampleFlowAdvectedDetailNormal(
								a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, 1.0, 1.75,
								float2(0.8829, -0.4695), float2(0.4695, 0.8829), flowVel, pC0, pC1, bC, vC, 2.3,
								(0.12 + 0.14 * flowVis) * (1.0 + 0.90 * wakeBoost) * rivWeatherAmp * nearShare);
							N = BlendRNM(N, fineN);
						}
					}
				} else if (hasSurfaceAssets) {
					// Stagnant pond/lake (flowSpeed ~ 0): mirror-calm in fog, lively wind-driven capillary ripples in storms.
					const float2 pondUv = worldWindM / 3.8;
					const float2 pondRG = Sample2WayChaosNormalRG(a_wrapSampler, pondUv, 1.0, t, lerp(0.08, 0.34, riverChop));
					const float pondStr = lerp(0.04, 0.26, riverChop) * riverShare;
					const float3 pondN = DecodeAndRotateDetailNormal(pondRG, pondStr, windDir);
					N = BlendRNM(N, pondN);
				}
			}
		}

		if (a_sslrFast) {
			a_outNormal = N;
			a_outSurfaceRoughness = saturate(lerp(baseRough, distantRough, distRoughBlend) + fluidRiverRoughBoost);
			return;
		}

		// --- Layer 3: Macro Sea Currents & Stage R2 Wide-River Calm Slick Ribbons ---
		// Broad glassy current bands flourish in calm/foggy weather and break up under turbulent storm seas.
		float seaCurrentsMask = 0.0;
		float riverSlickMask = 0.0;
		if (hasSurfaceAssets && openWaterMask > 0.01) {
			const float curNearFade = smoothstep(8.0, 45.0, a_distM);
			const float curFarFade = 1.0 - smoothstep(650.0, 1400.0, a_distM);
			const float2 curDistUv = worldM / 420.0;
			const float2 curDist = (WaterSeaCurrentNoise.Sample(a_wrapSampler, curDistUv).rg * 2.0 - 1.0) * float2(0.018, -0.028);
			// Rotate ~19 deg off wind and stretch 0.3 x 3.0 (BP_EasyWaterscape CurrentsStretchX/Y).
			const float2 curPos = float2(worldWindM.x * 0.945 - worldWindM.y * 0.326, worldWindM.x * 0.326 + worldWindM.y * 0.945);
			const float2 curUv = curPos * float2(0.3, 3.0) / 1450.0 + curDist;
			const float4 curSample = WaterSeaCurrentNoise.Sample(a_wrapSampler, curUv);
			const float ridge = lerp(curSample.b, (1.0 - abs(curSample.b - 0.76)) * 2.0, 1.35);
			const float curField = ridge + (curSample.a * 2.0 - 1.0) * 0.35;
			const float slickShare = lerp(0.85, 0.28, seaState);
			seaCurrentsMask = (1.0 - smoothstep(0.32, 1.15, curField)) * (curNearFade * curFarFade * openWaterMask * slickShare);
			// Gently flatten macro wave normal inside calm sea-current slicks (Master t60).
			N = normalize(lerp(N, float3(0.0, 0.0, 1.0), seaCurrentsMask * lerp(0.42, 0.22, seaState)));
		} else if (fluidRiverActive && hasSurfaceAssets && !a_isLod && openWaterMask < 0.99 && shoreDistM > 8.0 && a_distM < 420.0) {
			// Stage R2: Gentle macro calm-slick ribbons on wide rivers (Charles River, shoreDistM > 8 m)
			// break up mid-channel tonal uniformity while leaving narrow creeks (Sanctuary) untouched.
			const float wideMask = (1.0 - openWaterMask) * smoothstep(8.0, 26.0, shoreDistM) *
			                       (1.0 - smoothstep(140.0, 400.0, a_distM)) * shallowFade * (1.0 - riffleMask * 0.75);
			if (wideMask > 0.01) {
				const float2 rDistUv = worldM / 95.0 - windDir * (t * 0.004);
				const float2 rDist = (WaterSeaCurrentNoise.Sample(a_wrapSampler, rDistUv).rg * 2.0 - 1.0) * 0.035;
				const float4 rSample = WaterSeaCurrentNoise.Sample(a_wrapSampler, worldM / 115.0 + rDist);
				const float rRidge = lerp(rSample.b, (1.0 - abs(rSample.b - 0.72)) * 1.85, 1.25);
				const float rField = rRidge + (rSample.a * 2.0 - 1.0) * 0.30;
				riverSlickMask = (1.0 - smoothstep(0.35, 1.12, rField)) * wideMask * lerp(0.75, 0.30, riverChop);
				N = normalize(lerp(N, float3(0.0, 0.0, 1.0), riverSlickMask * lerp(0.46, 0.24, riverChop)));
			}
		}

		// --- Layer 1: Far Swell Normal Overlay (M_EasyWaterscape_Master_01 AddSwellWaves t51..t59) ---
		// Uses T_SwellWaves_N_02 (slice 0) with Motion_2WayChaos + wind-aligned RNM strictly on mid/far ocean
		// (> 35 m) so close-up 3D swells stay silky-smooth with zero artificial micro-pitting.
		if (hasSurfaceAssets && openWaterMask > 0.01 && a_distM > 35.0) {
			const float swellFade = smoothstep(35.0, 145.0, a_distM) * (1.0 - smoothstep(700.0, 1500.0, a_distM));
			const float2 swellUv = worldWindM / 220.0;
			const float2 swellRG = Sample2WayChaosNormalRG(a_wrapSampler, swellUv, 0.0, t, lerp(0.035, 0.075, seaState));
			const float swellStr = lerp(0.06, 0.26, seaState) * swellFade * openWaterMask * (1.0 - seaCurrentsMask * 0.55);
			const float3 swellN = DecodeAndRotateDetailNormal(swellRG, swellStr, windDir);
			N = BlendRNM(N, swellN);
		}

		// --- Layer 2: Wind Gusts ("Cat's Paws") + Anisotropic Wind-Ripple Normals (Master t15..t20, t61..t71) ---
		// Quiet in calm fog, vivid drifting wind-scuffed patches across BOTH ocean and wide river basins in windy/stormy weather.
		float gustRoughLift = 0.0;
		const float gustEnv = lerp(riverChop, seaState, openWaterMask);
		if (hasSurfaceAssets && !a_isLod && a_distM < 360.0 && gustEnv > 0.03) {
			const float gustDistFade = 1.0 - smoothstep(140.0, 350.0, a_distM);
			const float2 gustBaseUv = worldM / 28.0;
			const float2 gustDist = (WaterWindNoise.Sample(a_wrapSampler, gustBaseUv * 0.45 - windDir * (t * 0.035)).rg * 2.0 - 1.0) * 0.18;
			const float2 gustUv = (gustBaseUv + gustDist) * 0.32 - windDir * (t * lerp(0.014, 0.030, gustEnv));
			const float c0 = WaterWindNoise.Sample(a_wrapSampler, gustUv).b;
			const float c1 = WaterWindNoise.Sample(a_wrapSampler, gustUv * 1.85 + float2(0.37, 0.61)).b - 0.10;
			const float gustMask = smoothstep(lerp(0.28, 0.12, gustEnv), 0.88, saturate(c0 - c1 * 0.55)) * gustDistFade * shallowFade;

			// Roughness contrast between wind-scuffed matte gust patches and silky water between gusts.
			// On sheltered clear FluidFlux creeks, suppress fair-weather waxy gust haze (re-engaging only on wide basins or windy overcast/storms)
			// so shallow creek specular stays crystal-sharp; ocean wind-gust patches remain 100% bit-identical.
			const float creekGustGate = fluidRiverActive ?
			                                lerp(saturate(smoothstep(7.0, 22.0, shoreDistM) * 0.65 + smoothstep(0.45, 0.88, riverChop)), 1.0, openWaterMask) :
			                                1.0;
			gustRoughLift = gustMask * lerp(0.012, 0.165, gustEnv) * creekGustGate;

			// Anisotropic wind-ripple capillary chop inside wind-gust patches:
			// When FluidRiverSurface is active, suppress bumpy T_SwellWaves_N_03 wind overlay on calm/fair rivers
			// so liquid FluidFlux river waves stay clean, re-engaging lightly only in strong storm gusts.
			const float riverWindShare = fluidRiverActive ?
			                                 lerp(0.0, 0.22, smoothstep(0.45, 0.95, riverChop)) :
			                                 lerp(0.16, 0.52, riverChop);
			const float rippleFade = (1.0 - smoothstep(22.0, 82.0, a_distM)) * gustMask * lerp(1.0, riverWindShare, flowDominance);
			if (rippleFade > 0.01) {
				const float2 ripDist = (WaterWindNoise.Sample(a_wrapSampler, worldM / 22.0 - windDir * (t * 0.06)).rg * 2.0 - 1.0) * 0.06;
				const float2 ripUv = worldWindM / 2.8 + ripDist;
				const float2 ripRG = Sample2WayChaosNormalRG(a_wrapSampler, ripUv, 1.0, t, lerp(0.22, 0.60, gustEnv));
				const float ripStr = lerp(0.10, 0.44, gustEnv) * rippleFade;
				const float3 ripN = DecodeAndRotateDetailNormal(ripRG, ripStr, windDir);
				N = BlendRNM(N, ripN);
			}
		}

		// --- Layer 4: Spatially-Varying Surface Roughness (Master t34..t36 + Stage R2 River Slicks) ---
		// Sea/river current slicks lower roughness to glassy calm; distant water ramps smoothly to satin;
		// wind gusts add localized matte cat's-paw patches on top.
		float nearRough = lerp(baseRough, lerp(0.022, 0.052, seaState), seaCurrentsMask);
		if (riverSlickMask > 0.0) {
			nearRough = lerp(nearRough, lerp(0.012, 0.024, riverChop), riverSlickMask);
		}
		a_outSurfaceRoughness = saturate(lerp(nearRough, distantRough, distRoughBlend) + gustRoughLift + fluidRiverRoughBoost);
		a_outNormal = N;
	}

	// Backward-compatible wrapper for callers that do not consume river wave-crest foam (LOD / UNDERWATER).
	void ComputeSurface(
		SamplerState a_wrapSampler,
		SamplerState a_clampSampler,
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
		bool a_explicitLod0,
		out float3 a_outNormal,
		out float a_outSurfaceRoughness,
		float a_siltAmount = 0.66,
		bool a_sslrFast = false)
	{
		float unusedCrest;
		ComputeSurface(
			a_wrapSampler, a_clampSampler, a_relWorldUnits, a_posAdjustUnits, a_ddxRelUnits, a_ddyRelUnits, a_distM,
			a_maxDepthUnits, a_shoreAlpha, a_vertDepthM, a_obsGradWorld, a_obsProx, a_isInterior, a_isLod, a_explicitLod0,
			a_outNormal, a_outSurfaceRoughness, unusedCrest, a_siltAmount, a_sslrFast);
	}

	// Backward-compatible wrapper for SSLR and LOD passes that only need the world-space normal.
	float3 ComputeNormal(
		SamplerState a_wrapSampler,
		SamplerState a_clampSampler,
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
		bool a_explicitLod0,
		float a_siltAmount = 0.66,
		bool a_sslrFast = false)
	{
		float3 N;
		float unusedRough;
		ComputeSurface(
			a_wrapSampler, a_clampSampler, a_relWorldUnits, a_posAdjustUnits, a_ddxRelUnits, a_ddyRelUnits, a_distM,
			a_maxDepthUnits, a_shoreAlpha, a_vertDepthM, a_obsGradWorld, a_obsProx, a_isInterior, a_isLod, a_explicitLod0,
			N, unusedRough, a_siltAmount, a_sslrFast);
		return N;
	}
}

#endif
