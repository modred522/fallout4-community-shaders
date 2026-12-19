// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_WATER_WAVES_HLSLI
#define FO4_WATER_EFFECTS_WATER_WAVES_HLSLI

// Stage W2.1 + W2.2 + W2.3 + W2.5:
//   - 3-Cascade coprime 256x256 GPU FFT Wave Consumer (131 m / 29 m / 5.3 m, t67/t68)
//   - EasyWaterscape (UE 5.7) MF_TextureCellBombing distance tile-breaking (t107 WaterVoronoiLut)
//   - EasyWaterscape 4-layer surface detail & spatially-varying roughness (t106/t108/t109):
//       1) Far Swell Normal overlay (T_SwellWaves_N_02, Motion_2WayChaos + wind rotation + RNM)
//       2) Wind Gusts ("cat's paws") roughness modulation + anisotropic wind ripples (T_SwellWaves_N_03)
//       3) Macro Sea Currents / calm slick ribbons (T_SeaCurrent_Noises_01 ridged mask)
//       4) Distance-driven roughness ramp (DistantWaterRoughness)
//   - Dual-phase variance-preserving river FlowMap + real-time depth-gradient obstacle deflection
//   - Full-field concentric raindrop ripples (Lagarde 2013)

#include "FO4/FO4ShaderData.hlsli"

namespace WaterWaves
{
	static const uint kFlagDynamicWaves = 1u << 1;
	static const uint kFlagWaterFlow = 1u << 2;
	static const uint kFlagSurfaceAssetsReady = 1u << 4;
	static const float kUnitsToMeters = 0.0142857;
	// Must match WaterEffects.cpp cbData.domainLengthsAndChop (Slice 0 = 64.0 m full-spectrum ocean, Slice 1 = 11.3 m glitter/river).
	static const float2 kDomainLengthsM = float2(64.0, 11.3);
	static const float2 kInvDomainUnits = kUnitsToMeters / kDomainLengthsM;

	Texture2DArray<float4> WaterWaveDisplacement : register(t67);
	Texture2DArray<float4> WaterWaveDerivatives : register(t68);

	// Optional local EasyWaterscape DDS assets (guarded by HasSurfaceAssets()):
	//   t106: Texture2DArray R8G8_UNORM (0=T_SwellWaves_N_02, 1=T_SwellWaves_N_03, 2=T_FoamTile_01_N_02)
	//   t107: Texture2D RGBA8_UNORM unfiltered (T_Voronoi_Perturbed_1k_RGBA8_nonVT: RG=offset, B=scale, A=blend)
	//   t108: Texture2D RGBA8_UNORM (T_SeaCurrent_Noises_01: RG=distort, B=ridge, A=detail)
	//   t109: Texture2D RGBA8_UNORM (RG=T_smoothNoise_02, B=T_smoothCloudsNoise_02_D, A=T_PerlinNoise_01)
	Texture2DArray<float2> WaterDetailNormals : register(t106);
	Texture2D<float4> WaterVoronoiLut : register(t107);
	Texture2D<float4> WaterSeaCurrentNoise : register(t108);
	Texture2D<float4> WaterWindNoise : register(t109);

	bool IsEnabled()
	{
		return (FO4SharedData::WaterEffectsFlags & kFlagDynamicWaves) != 0u;
	}

	bool IsFlowEnabled()
	{
		return (FO4SharedData::WaterEffectsFlags & kFlagWaterFlow) != 0u;
	}

	bool HasSurfaceAssets()
	{
		return (FO4SharedData::WaterEffectsFlags & kFlagSurfaceAssetsReady) != 0u;
	}

	// Open-ocean mask combining WATR DNAM physics (ExtOceanWater 42.96 m / silt 0.663) with real-time 5x5
	// terrain open-sea fetch exposure (FO4SharedData::WaterOpenSeaFetch: 0 on land-enclosed rivers like the
	// urban Charles River even when they inherit ExtOceanWater, 0.92-1.00 on open coasts and Boston Harbor).
	float ComputeOceanMaskFromMaterial(float a_rawMaxDepthM, float a_siltAmount, bool a_isInterior)
	{
		if (a_isInterior)
			return 0.0;
		const float formMask = smoothstep(22.0, 32.0, a_rawMaxDepthM) * (1.0 - smoothstep(0.76, 0.90, saturate(a_siltAmount)));
		return formMask * saturate(FO4SharedData::WaterOpenSeaFetch);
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
	// Shared between Domain Shader (WPO displacement) and Pixel Shader (FFT slope) for 1:1 geometry/normal sync.
	float3 SampleCellBombedDisplacementC0(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float a_distM,
		float a_mip)
	{
		const float2 baseUv = WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, kInvDomainUnits.x);
		const float3 dBase = WaterWaveDisplacement.SampleLevel(a_wrapSampler, float3(baseUv, 0.0), a_mip).xyz;
		if (!HasSurfaceAssets() || a_distM < 45.0)
			return dBase;

		// TileBreakStartOffset -> +TileBreakBlendRange (EasyWaterscape StormySea metric ~45..135 m).
		const float distBlend = smoothstep(45.0, 135.0, a_distM);
		// Voronoi cell grid covers ~16x macro patch (~1.1 km macro Voronoi tiling).
		const float2 vorUv = baseUv * 0.065;
		const float4 vor = WaterVoronoiLut.SampleLevel(a_wrapSampler, vorUv, 0.0);
		const float scaleVar = lerp(1.32, 0.72, vor.b);
		const float2 bombUv = baseUv * scaleVar + vor.rg * 0.85;
		const float3 dBomb = WaterWaveDisplacement.SampleLevel(a_wrapSampler, float3(bombUv, 0.0), a_mip).xyz;
		return lerp(dBase, lerp(dBase, dBomb, vor.a), distBlend);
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
		const float2 baseUv = WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, kInvDomainUnits.x);
		const float2 ddxUv = a_ddxGrad * kInvDomainUnits.x;
		const float2 ddyUv = a_ddyGrad * kInvDomainUnits.x;
		const float2 sBase = a_explicitLod0 ?
		                         WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(baseUv, 0.0), 0.0).xy :
		                         WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(baseUv, 0.0), ddxUv, ddyUv).xy;
		if (!HasSurfaceAssets() || a_distM < 45.0)
			return sBase;

		const float distBlend = smoothstep(45.0, 135.0, a_distM);
		const float2 vorUv = baseUv * 0.065;
		const float4 vor = WaterVoronoiLut.SampleLevel(a_wrapSampler, vorUv, 0.0);
		const float scaleVar = lerp(1.32, 0.72, vor.b);
		const float2 bombUv = baseUv * scaleVar + vor.rg * 0.85;
		// Pass shared analytic ddx/ddy derivatives (MF_TextureCellBombing) to eliminate Voronoi cell-edge mip seams.
		const float2 sBomb = a_explicitLod0 ?
		                         WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(bombUv, 0.0), 0.0).xy :
		                         WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(bombUv, 0.0), ddxUv, ddyUv).xy;
		return lerp(sBase, lerp(sBase, sBomb, vor.a), distBlend);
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

	// Compute world-space river/coastal flow velocity (m/s) with real-time depth-gradient potential-flow
	// deflection around bridge piers, rocks, sunken vehicles, and curved shorelines (W2.2).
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

		const float2 windXY = FO4SharedData::WeatherWindState.xy;
		const float windLen = length(windXY);
		const float2 baseDir = (windLen > 0.25) ? (windXY / windLen) : float2(0.78, -0.62);

		const float riverMask = 1.0 - smoothstep(4.2, 6.2, a_maxDepthM);
		const float baseSpeed = lerp(0.20, 0.78, riverMask);
		float2 vel = baseDir * baseSpeed;

		const float gradLen = length(a_obsGradWorld);
		const float deflectW = saturate(a_obsProx) * saturate(gradLen * 1.35);
		if (deflectW > 1e-3 && gradLen > 1e-4) {
			const float2 obsN = a_obsGradWorld / gradLen;
			const float vn = dot(vel, obsN);
			vel -= obsN * (vn * 0.92 * deflectW);

			const float align = dot(baseDir, obsN);
			const float flank = (1.0 - abs(align)) * deflectW;
			vel *= (1.0 + 0.42 * flank);

			const float2 obsT = float2(-obsN.y, obsN.x);
			const float sideSign = (sin(a_worldM.x * 0.55 + a_worldM.y * 0.55) >= 0.0) ? 1.0 : -1.0;
			const float headOn = saturate(-align - 0.55) * deflectW;
			const float leeWake = saturate(align - 0.25) * deflectW;
			vel += obsT * (baseSpeed * (0.35 * headOn * sideSign + 0.28 * leeWake * sin(SharedData::Timer * 1.4 + a_worldM.x * 0.9)));

			a_wakeBoost = deflectW * (0.30 + 0.45 * saturate(-align + 0.35));
		}

		return vel;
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

	// Ultra-low-frequency swell-group envelope (~430 m + ~690 m rotated 37 deg) adds organic wave-set modulation.
	float SwellGroupEnvelope(float2 a_worldM, float a_timeSec)
	{
		const float2 p0 = a_worldM * (6.2831853 / 431.0) + float2(a_timeSec * 0.045, a_timeSec * 0.025);
		const float2 p1 = float2(a_worldM.x * 0.7986 - a_worldM.y * 0.6018, a_worldM.x * 0.6018 + a_worldM.y * 0.7986) *
		                      (6.2831853 / 691.0) -
		                  float2(a_timeSec * 0.032, -a_timeSec * 0.018);
		const float env = 0.5 * (sin(p0.x) * cos(p0.y) + sin(p1.x) * cos(p1.y));
		return 1.0 + 0.22 * env;
	}

	float3 Hash23(float2 p)
	{
		float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
		p3 += dot(p3, p3.yzx + 33.33);
		return frac((p3.xxy + p3.yzz) * p3.zyx);
	}

	// Single layer of expanding concentric raindrop rings (Sebastien Lagarde 2013 "Water Drop 2a").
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

				const float t = frac(a_timeSec * 0.95 + rnd.z + a_phaseOffset);
				const float maxRadius = 0.46;
				if (dist < maxRadius && dist > 1e-4) {
					const float waveFront = t * maxRadius;
					const float ringDist = dist - waveFront;
					const float band = exp(-ringDist * ringDist * 340.0);
					const float life = (1.0 - t) * (1.0 - t) * smoothstep(0.0, 0.07, t);
					const float radialFade = 1.0 - smoothstep(maxRadius * 0.62, maxRadius, dist);
					const float dRing = -sin(ringDist * 72.0) * band * life * radialFade;
					slope += (delta / dist) * dRing;
				}
			}
		}
		return slope;
	}

	// 3-layer world-space raindrop ripples driven by W6.2 rainRippleRate / rainIntensity.
	// Physically disrupted by open-ocean wind waves so stormy seas don't look like giant oil bubbles,
	// while rivers, creeks, sheltered ponds, and marshes receive crisp concentric raindrop rings.
	float2 EvaluateRainRipples(float2 a_worldM, float a_distM, float a_oceanMask, bool a_isInterior)
	{
		if (a_isInterior || a_distM > 36.0)
			return 0.0;

		const float rainRate = max(FO4SharedData::WeatherWetnessState.z, FO4SharedData::WeatherWindState.w);
		if (rainRate <= 0.01)
			return 0.0;

		const float distFade = 1.0 - smoothstep(8.0, 32.0, a_distM);
		// Raindrop rings appear on calm rivers, creeks, ponds, and sheltered shores; suppressed on open-ocean wind swells.
		const float chopDisruption = 1.0 - saturate(a_oceanMask);
		if (chopDisruption <= 1e-3)
			return 0.0;
		const float t = SharedData::Timer;

		float2 slope = 0.0;
		slope += RainRippleLayer(a_worldM, 1.45, t * 0.96, 0.00);
		slope += RainRippleLayer(a_worldM + float2(4.1, 7.3), 2.25, t * 1.12, 0.37);
		if (a_distM < 18.0) {
			slope += 0.65 * RainRippleLayer(a_worldM + float2(-6.7, 2.9), 3.35, t * 1.28, 0.71);
		}
		return slope * (0.20 * saturate(rainRate) * distFade * chopDisruption);
	}

	// Sample waves cleanly separated by water-body physics (Stage W3A 2-slice 512x512 FFT):
	//   - Open ocean (oceanMask=1): Slice 0 (64.0 m, 0.125 m/texel, ~25,000 coupled Fourier modes) synchronized
	//     1:1 with DS 4x4 sub-patch 3D WPO + subtle Slice 1 (11.3 m) micro-glitter overlay.
	//   - Inland rivers, creeks, lakes, marshes (oceanMask=0): zero ocean Slice 0 swells; gentle dual-phase
	//     FlowMap-advected Slice 1 (11.3 m, 2.2 cm/texel) ripples + obstacle wakes + concentric raindrop rings.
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
		bool a_explicitLod0,
		float a_siltAmount = 0.66)
	{
		const float rawMaxDepthM = a_maxDepthUnits * kUnitsToMeters;
		const float maxDepthM = clamp(rawMaxDepthM, 0.35, 25.0);
		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * kUnitsToMeters;
		const float oceanMask = ComputeOceanMaskFromMaterial(rawMaxDepthM, a_siltAmount, a_isInterior);
		const float windSpeed = length(FO4SharedData::WeatherWindState.xy);
		const float windT = saturate(windSpeed / 14.0);

		// Strict open-ocean gating: rivers, creeks, lakes, marshes, and interior pools NEVER run 64 m ocean swells.
		float w0 = oceanMask;
		const float distFade1Ocean = a_isLod ? 0.0 : (1.0 - smoothstep(22.0, 85.0, a_distM));
		const float distFade1Inland = a_isLod ? 0.0 : (1.0 - smoothstep(35.0, 130.0, a_distM));
		const float w1Ocean = lerp(0.16, 0.26, windT) * distFade1Ocean;
		const float w1Inland = (a_isInterior ? 0.14 : lerp(0.36, 0.58, smoothstep(0.4, 4.5, maxDepthM))) * distFade1Inland;
		float w1 = lerp(w1Inland, w1Ocean, oceanMask);

		// Physical shallow-water dissipation matching DS_Main 1:1 (TMA bottom friction + McCowan breaking limit):
		//   - Full-spectrum 512^2 Slice 0 tapers across 0.55..3.20 m coastal depth
		//   - High-frequency Slice 1 glitter / flow ripples persist down to shoreline (~3 cm)
		if (a_vertDepthM >= 0.0) {
			w0 *= smoothstep(0.55, 3.20, a_vertDepthM);
			w1 *= lerp(0.15, 1.0, smoothstep(0.03, 0.50, a_vertDepthM));
		} else {
			const float deepMask = 1.0 - smoothstep(0.55, 0.96, a_shoreAlpha);
			w0 *= deepMask;
		}

		const float env = (oceanMask > 0.01) ? SwellGroupEnvelope(worldM, SharedData::Timer) : 1.0;
		w0 *= env;

		// Use native upscaler MipBias only (never blur 512x512 FFT by legacy static-texture WaterNormalMipBias).
		const float mipScale = exp2(max(SharedData::MipBias, 0.0));
		const float2 ddxGrad = a_ddxRelUnits * mipScale;
		const float2 ddyGrad = a_ddyRelUnits * mipScale;

		// Restrict dual-phase FlowMap advection strictly to non-ocean rivers/creeks, shallow estuaries (vertDepth < 4.0 m),
		// and emergent obstacle deflection zones; open deep ocean Slice 0 stays 100% single-phase synchronized with DS 3D swells.
		const float shallowRiverEstuary = (a_vertDepthM >= 0.0) ? (1.0 - smoothstep(2.2, 4.2, a_vertDepthM)) : 0.0;
		const float riverFlowMask = max(1.0 - oceanMask, shallowRiverEstuary * 0.65);
		const bool useFlow = IsFlowEnabled() && !a_isInterior && !a_isLod && (a_distM < 130.0) &&
		                     (riverFlowMask > 0.01 || a_obsProx > 0.01);
		float2 flowVel = 0.0;
		float flowPhase0 = 0.0;
		float flowPhase1 = 0.5;
		float flowBlend = 0.0;
		float flowVarNorm = 1.0;
		const float kFlowCycle = 3.2;
		if (useFlow) {
			float wakeBoost = 0.0;
			flowVel = ComputeFlowVelocity(worldM, maxDepthM, a_obsGradWorld, a_obsProx, a_isInterior, wakeBoost);
			w1 *= (1.0 + wakeBoost * (1.0 - smoothstep(20.0, 75.0, a_distM)));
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
					flowVel, flowPhase0, flowPhase1, flowBlend, flowVarNorm, kFlowCycle, a_explicitLod0);
			} else {
				const float2 uv1 = WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, kInvDomainUnits.y);
				s1 = a_explicitLod0 ?
				         WaterWaveDerivatives.SampleLevel(a_wrapSampler, float3(uv1, 1.0), 0.0).xy :
				         WaterWaveDerivatives.SampleGrad(a_wrapSampler, float3(uv1, 1.0), ddxGrad * kInvDomainUnits.y, ddyGrad * kInvDomainUnits.y).xy;
			}
			totalSlope += s1 * w1;
		}

		if (!a_isLod) {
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
		float a_siltAmount = 0.66)
	{
		if (a_isInterior || !IsEnabled())
			return 0.0;

		const float rawMaxDepthM = a_maxDepthUnits * kUnitsToMeters;
		const float oceanMask = ComputeOceanMaskFromMaterial(rawMaxDepthM, a_siltAmount, a_isInterior);
		if (oceanMask <= 1e-3)
			return 0.0;

		const float d0W = (a_vertDepthM >= 0.0) ? smoothstep(0.55, 3.20, a_vertDepthM) : 1.0;
		if (d0W <= 1e-3)
			return 0.0;

		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * kUnitsToMeters;
		const float env = SwellGroupEnvelope(worldM, SharedData::Timer);
		// Sample 512x512 Slice 0 mip 0 at exact undisplaced Lagrangian XY matching DS_Main 1:1.
		return SampleCellBombedDisplacementC0(a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, a_distM, 0.0).z * (env * d0W * oceanMask);
	}

	// Evaluate full W2.5 surface normal AND EasyWaterscape spatially-varying surface roughness:
	//   - Open ocean: FFT Jacobian-blended swells + Sea Currents + Far Swells + Wind Gust ripples
	//   - Inland rivers/creeks/lakes: clean flow-advected micro-ripples (T_SwellWaves_N_03) + glossy liquid sheen
	void ComputeSurface(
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
		bool a_explicitLod0,
		out float3 a_outNormal,
		out float a_outSurfaceRoughness,
		float a_siltAmount = 0.66)
	{
		const float2 slope = SampleWaveSlope(
			a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, a_ddxRelUnits, a_ddyRelUnits, a_distM,
			a_maxDepthUnits, a_shoreAlpha, a_vertDepthM, a_obsGradWorld, a_obsProx, a_isInterior, a_isLod, a_explicitLod0, a_siltAmount);

		float3 N = normalize(float3(-slope.x, -slope.y, 1.0));

		const float rawMaxDepthM = a_maxDepthUnits * kUnitsToMeters;
		const float oceanMask = ComputeOceanMaskFromMaterial(rawMaxDepthM, a_siltAmount, a_isInterior);
		const float windSpeed = length(FO4SharedData::WeatherWindState.xy);
		const float windT = saturate(windSpeed / 14.0);
		// Inland rivers/creeks keep a slightly smoother mirror sheen (0.030..0.056) for crisp bank/tree reflections;
		// open ocean uses EasyWaterscape silky glossy near-surface (0.032..0.058) ramping to satin horizon (0.24..0.30).
		const float inlandRough = lerp(0.030, 0.056, windT);
		const float oceanRough = lerp(0.032, 0.058, windT);
		float baseRough = a_isInterior ? 0.032 : lerp(inlandRough, oceanRough, oceanMask);
		const float distRoughBlend = a_isInterior ? 0.0 : smoothstep(110.0, 560.0, a_distM);
		const float distantRough = lerp(0.18, lerp(0.24, 0.30, windT), oceanMask);

		if (a_isInterior || !HasSurfaceAssets() || a_explicitLod0) {
			a_outNormal = N;
			a_outSurfaceRoughness = lerp(baseRough, distantRough, distRoughBlend);
			return;
		}

		const float openWaterMask = oceanMask;
		const float shallowFade = (a_vertDepthM >= 0.0) ? smoothstep(0.08, 0.65, a_vertDepthM) : (1.0 - smoothstep(0.55, 0.95, a_shoreAlpha));
		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * kUnitsToMeters;
		const float2 windXY = FO4SharedData::WeatherWindState.xy;
		const float2 windDir = (windSpeed > 0.25) ? (windXY / windSpeed) : float2(0.8660254, 0.5);
		const float2 windPerp = float2(-windDir.y, windDir.x);
		// Wind-aligned UV coordinates (in meters): u = cross-wind, v = along-wind.
		const float2 worldWindM = float2(dot(worldM, windPerp), dot(worldM, windDir));
		const float t = SharedData::Timer;

		// --- Non-Ocean River / Creek / Lake Fine Flow Ripples (T_SwellWaves_N_03, slice 1) ---
		// Replaces inappropriate ocean FFT swells on rivers/creeks with fine, organic current-aligned ripples.
		if (!a_isLod && openWaterMask < 0.99 && a_distM < 120.0) {
			const float riverShare = (1.0 - openWaterMask) * (1.0 - smoothstep(45.0, 115.0, a_distM)) * shallowFade;
			if (riverShare > 0.01) {
				const float2 streamUv = worldWindM / 3.6;
				const float2 streamRG = Sample2WayChaosNormalRG(a_wrapSampler, streamUv, 1.0, t, lerp(0.22, 0.42, windT));
				const float streamStr = lerp(0.14, 0.24, windT) * riverShare;
				const float3 streamN = DecodeAndRotateDetailNormal(streamRG, streamStr, windDir);
				N = BlendRNM(N, streamN);
			}
		}

		// --- Layer 3: Macro Sea Currents / Calm Slick Ribbons (M_EasyWaterscape_Master_01 t21..t33) ---
		// Anisotropically stretched ridged noise creates large-scale glossy current bands across open water.
		float seaCurrentsMask = 0.0;
		if (openWaterMask > 0.01) {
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
			seaCurrentsMask = (1.0 - smoothstep(0.32, 1.15, curField)) * (curNearFade * curFarFade * openWaterMask * 0.65);
			// Gently flatten macro wave normal inside calm sea-current slicks (Master t60).
			N = normalize(lerp(N, float3(0.0, 0.0, 1.0), seaCurrentsMask * 0.32));
		}

		// --- Layer 1: Far Swell Normal Overlay (M_EasyWaterscape_Master_01 AddSwellWaves t51..t59) ---
		// Uses T_SwellWaves_N_02 (slice 0) with Motion_2WayChaos + wind-aligned RNM strictly on mid/far ocean
		// (> 35 m) so close-up 3D swells stay silky-smooth with zero artificial micro-pitting.
		if (openWaterMask > 0.01 && a_distM > 35.0) {
			const float swellFade = smoothstep(35.0, 145.0, a_distM) * (1.0 - smoothstep(700.0, 1500.0, a_distM));
			const float2 swellUv = worldWindM / 220.0;
			const float2 swellRG = Sample2WayChaosNormalRG(a_wrapSampler, swellUv, 0.0, t, 0.06);
			const float swellStr = lerp(0.14, 0.24, windT) * swellFade * openWaterMask * (1.0 - seaCurrentsMask * 0.55);
			const float3 swellN = DecodeAndRotateDetailNormal(swellRG, swellStr, windDir);
			N = BlendRNM(N, swellN);
		}

		// --- Layer 2: Wind Gusts ("Cat's Paws") + Anisotropic Wind-Ripple Normals (Master t15..t20, t61..t71) ---
		// Distorted drifting cloud patches simultaneously raise roughness (+0.07..0.18) AND add crisp anisotropic
		// capillary ripples (T_SwellWaves_N_03, slice 1) — the signature photorealistic texture of EasyWaterscape.
		float gustRoughLift = 0.0;
		if (!a_isLod && a_distM < 360.0) {
			const float gustDistFade = 1.0 - smoothstep(140.0, 350.0, a_distM);
			const float2 gustBaseUv = worldM / 28.0;
			const float2 gustDist = (WaterWindNoise.Sample(a_wrapSampler, gustBaseUv * 0.45 - windDir * (t * 0.035)).rg * 2.0 - 1.0) * 0.18;
			const float2 gustUv = (gustBaseUv + gustDist) * 0.32 - windDir * (t * 0.022);
			const float c0 = WaterWindNoise.Sample(a_wrapSampler, gustUv).b;
			const float c1 = WaterWindNoise.Sample(a_wrapSampler, gustUv * 1.85 + float2(0.37, 0.61)).b - 0.10;
			const float gustMask = smoothstep(0.14, 0.88, saturate(c0 - c1 * 0.55)) * gustDistFade * shallowFade;

			// Roughness contrast between matte wind-gust patches and silky water between gusts.
			gustRoughLift = gustMask * lerp(0.065, 0.145, windT);

			// Subtle anisotropic wind-ripple normal strictly localized to wind-gust patches
			// (matches EasyWaterscape Master t70) without pitting smooth swell faces.
			const float rippleFade = (1.0 - smoothstep(22.0, 75.0, a_distM)) * gustMask;
			if (rippleFade > 0.01) {
				const float2 ripDist = (WaterWindNoise.Sample(a_wrapSampler, worldM / 22.0 - windDir * (t * 0.06)).rg * 2.0 - 1.0) * 0.06;
				const float2 ripUv = worldWindM / 2.8 + ripDist;
				const float2 ripRG = Sample2WayChaosNormalRG(a_wrapSampler, ripUv, 1.0, t, lerp(0.30, 0.55, windT));
				const float ripStr = lerp(0.22, 0.40, windT) * rippleFade;
				const float3 ripN = DecodeAndRotateDetailNormal(ripRG, ripStr, windDir);
				N = BlendRNM(N, ripN);
			}
		}

		// --- Layer 4: Spatially-Varying Surface Roughness (Master t34..t36) ---
		// Sea current slicks lower roughness to 0.05; distant water ramps smoothly to satin (0.24..0.34);
		// wind gusts add localized matte patches on top.
		const float nearRough = lerp(baseRough, 0.048, seaCurrentsMask);
		a_outSurfaceRoughness = saturate(lerp(nearRough, distantRough, distRoughBlend) + gustRoughLift);
		a_outNormal = N;
	}

	// Backward-compatible wrapper for SSLR and LOD passes that only need the world-space normal.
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
		bool a_explicitLod0,
		float a_siltAmount = 0.66)
	{
		float3 N;
		float unusedRough;
		ComputeSurface(
			a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, a_ddxRelUnits, a_ddyRelUnits, a_distM,
			a_maxDepthUnits, a_shoreAlpha, a_vertDepthM, a_obsGradWorld, a_obsProx, a_isInterior, a_isLod, a_explicitLod0,
			N, unusedRough, a_siltAmount);
		return N;
	}
}

#endif
