// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_WATER_SHORELINE_HLSLI
#define FO4_WATER_EFFECTS_WATER_SHORELINE_HLSLI

// Stage W3.2: EasyWaterscape Cnoidal Shoreline Breaking Waves
// References:
//   - William Faucher, EasyWaterscape (UE 5.7): MF_EasyWater_CnoidalHeight_01 & MF_EasyWater_Coastline
//     using T_CnoidalWaveProfile (slice 0) and T_CnoidalHorizontal (slice 1) packed into WaterCnoidalLut.dds (t112).
//   - Real-time local water depth & depth-gradient offshore normal drive rhythmic shoaling & breaking waves
//     strictly along open-ocean shallow coasts (0.06 m .. 4.2 m depth); rivers, creeks, lakes, and interiors stay flat.

#include "FO4/FO4ShaderData.hlsli"
#include "FO4/WaterEffects/WaterWaves.hlsli"

namespace WaterShoreline
{
	static const uint kFlagShorelineWaves = 1u << 7;
	static const uint kFlagCnoidalLutReady = 1u << 8;

	// t112: 512x64x2 R16_UNORM (slice 0 = T_CnoidalWaveProfile, slice 1 = T_CnoidalHorizontal).
	Texture2DArray<float> WaterCnoidalLut : register(t112);

	bool IsEnabled()
	{
		return (FO4SharedData::WaterEffectsFlags & (kFlagShorelineWaves | kFlagCnoidalLutReady)) ==
		       (kFlagShorelineWaves | kFlagCnoidalLutReady);
	}

	struct SurfEval
	{
		float2 slopeXY;      // asymmetric shoreward-steepening wave slope contribution
		float breakingFoam;  // breaking crest & swash whitecap foam mask [0, 1]
		float swashBubble;   // trailing aerated swash bubble veil [0, 1]
	};

	// Shared analytic wave-group phase & shoaling coordinate used identically by DS (3D WPO) and PS (normal + foam)
	// so shoreline crests and breaking foam stay 1:1 synchronized without extra textures in DS.
	// Uses WKB shallow-water dispersion phase: since local celerity c = sqrt(g * h), spatial phase scales as
	// integral(dh / sqrt(h)) ~ sqrt(h) -> waves naturally DECELERATE and compress as they shoal onto the beach
	// (avoiding smoothstep's zero-derivative near-shore acceleration bug).
	void ComputePhase(
		float2 a_worldM,
		float a_depthM,
		out float a_shoreProx,
		out float a_uPhase,
		out float a_groupEnv,
		out float a_stormT)
	{
		const float rawWind = length(FO4SharedData::WeatherWindState.xy);
		a_stormT = saturate((rawWind - 3.0) / 6.0);
		const float t = SharedData::Timer;

		// WKB shallow-water shoaling progress: 0 at outer surf zone (4.2 m depth) -> 1 at beach edge (0.02 m).
		// d(shoreProx)/dh ~ -1 / sqrt(h) -> constant du/dt produces physical shoreward velocity v ~ sqrt(g * h).
		const float normDepth = saturate((a_depthM - 0.02) / 4.18);
		a_shoreProx = 1.0 - sqrt(normDepth);

		// Slow organic coastline phase breakup & ~40-55 s ocean wave-set envelope (EasyWaterscape R_PhaseBreakup / R_WaveGroupEnvelope).
		const float breakup =
			0.18 * sin(a_worldM.x * 0.072 + a_worldM.y * 0.055 + t * 0.014) +
			0.11 * cos(a_worldM.x * 0.145 - a_worldM.y * 0.122 - t * 0.010);
		const float setWave =
			0.5 + 0.5 * sin(a_worldM.x * 0.028 - a_worldM.y * 0.024 - t * 0.042) *
					  cos(a_worldM.x * 0.019 + a_worldM.y * 0.033 + t * 0.028);
		a_groupEnv = lerp(0.58, 1.12, setWave);

		// Asymmetric shoreward wave progression (MF_EasyWater_CnoidalHeight_01: frac(grad * tiling - time * speed + breakup)).
		// Calibrated to EasyWaterscape CoastMaker live reference (~0.10-0.145 Hz) & real Atlantic surf period (T = 6.9..10.5 s).
		const float speed = lerp(0.095, 0.145, a_stormT);
		a_uPhase = frac(a_shoreProx * 2.25 - t * speed + breakup);
	}

	// Domain Shader 3D Cnoidal surf elevation (meters), capped strictly below McCowan breaking depth to prevent clipping.
	float ComputeDisplacementZ(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float a_localDepthM,
		float a_distM)
	{
		if (!IsEnabled() || a_distM > 140.0 || a_localDepthM <= 0.10 || a_localDepthM >= 4.2)
			return 0.0;

		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * WaterWaves::kUnitsToMeters;
		float shoreProx, uPhase, groupEnv, stormT;
		ComputePhase(worldM, a_localDepthM, shoreProx, uPhase, groupEnv, stormT);

		const float distFade = 1.0 - smoothstep(85.0, 140.0, a_distM);
		// Keep 3D vertex lift strictly off the < 42 cm beach lip so coarse beach terrain never pokes triangles through dry gravel.
		const float bandEnv = smoothstep(0.42, 1.05, a_localDepthM) * (1.0 - smoothstep(2.4, 4.2, a_localDepthM));
		if (bandEnv * distFade <= 1e-3)
			return 0.0;

		// Verified against T_CnoidalWaveProfile.png & MF_EasyWater_CnoidalHeight_01:17:
		//   V = 0 -> sharp peaked Cnoidal breaking crest (beach), V = 1 -> smooth deep-water sine swell (offshore).
		const float lutV = saturate(1.0 - shoreProx);
		const float prof = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(uPhase, lutV, 0.0), 0.0);
		const float heightSigned = prof * 2.0 - 1.0;
		const float ampM = lerp(0.16, 0.40, stormT) * groupEnv * bandEnv * distFade;
		const float maxSafeZ = a_localDepthM * 0.34;
		return clamp(heightSigned * ampM, -maxSafeZ * 0.45, maxSafeZ);
	}

	// Pixel Shader asymmetric Cnoidal wave slope + rhythmic breaking surf foam & swash bubble veil.
	SurfEval EvaluateSurface(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float a_distM,
		float a_oceanMask,
		float a_vertDepthM,
		float2 a_obsGradWorld,
		bool a_isInterior)
	{
		SurfEval res;
		res.slopeXY = 0.0;
		res.breakingFoam = 0.0;
		res.swashBubble = 0.0;

		if (a_isInterior || !IsEnabled() || a_oceanMask <= 0.01 || a_distM > 165.0 || a_vertDepthM <= 0.04 || a_vertDepthM >= 4.4)
			return res;

		const float distFade = 1.0 - smoothstep(105.0, 165.0, a_distM);
		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * WaterWaves::kUnitsToMeters;
		float shoreProx, uPhase, groupEnv, stormT;
		ComputePhase(worldM, a_vertDepthM, shoreProx, uPhase, groupEnv, stormT);

		const float bandEnv = smoothstep(0.06, 0.36, a_vertDepthM) * (1.0 - smoothstep(2.5, 4.3, a_vertDepthM));
		const float swashBand = smoothstep(0.03, 0.14, a_vertDepthM) * (1.0 - smoothstep(1.4, 3.6, a_vertDepthM));
		const float gate = a_oceanMask * distFade;

		// Offshore normal from depth gradient (falls back to wind direction if depth gradient is flat in wide shoals).
		const float gradLen = length(a_obsGradWorld);
		const float2 windXY = FO4SharedData::WeatherWindState.xy;
		const float windLen = length(windXY);
		const float2 fallbackDir = (windLen > 0.25) ? (-windXY / windLen) : float2(-0.8660254, -0.5);
		const float2 offshoreDir = (gradLen > 0.04) ? (a_obsGradWorld / gradLen) : fallbackDir;
		const float dirConf = lerp(0.45, 1.0, saturate(gradLen * 2.5));

		// MF_EasyWater_CnoidalHeight_01:17-19: V = 1 - shoreProx (0 = sharp breaking crest at shore, 1 = offshore sine).
		// Since shoreProx decreases offshore, dH/d(offshore) ~ (pMinus - pPlus), tilting the front breaking face shoreward.
		const float lutV = saturate(1.0 - shoreProx);
		const float pPlus = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(uPhase + 0.045), lutV, 0.0), 0.0);
		const float pMinus = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(uPhase - 0.045), lutV, 0.0), 0.0);
		const float hPlus = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(uPhase + 0.045), lutV, 1.0), 0.0);
		const float hMinus = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(uPhase - 0.045), lutV, 1.0), 0.0);
		const float slopeSigned = (pMinus - pPlus) / max(1.0 + (hPlus - hMinus) * 1.4, 0.30);

		const float slopeAmp = lerp(0.32, 0.58, stormT) * groupEnv * bandEnv * gate * dirConf;
		res.slopeXY = offshoreDir * clamp(slopeSigned * slopeAmp, -0.52, 0.52);

		// MF_EasyWater_CnoidalHeight_01 WakeFoam & waveFace (lines 20-26):
		//   Sharp breaking lip right at the peaked Cnoidal crest (uPhase ~ 0, V -> 0), with a smooth continuous
		//   leading-edge feather (eliminating wrap discontinuities) and a trailing aerated swash foam curtain behind it.
		const float prof = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(uPhase, lutV, 0.0), 0.0);
		const float wakePhase = frac(uPhase + 0.85);
		const float leadingFeather = smoothstep(0.995, 0.86, wakePhase);
		const float trailDecay = 1.0 - smoothstep(0.10, lerp(0.46, 0.72, stormT), 1.0 - wakePhase);
		const float wakeTrail = leadingFeather * trailDecay;
		const float crestLip = smoothstep(0.58, 0.90, prof) * smoothstep(0.18, 0.72, shoreProx);

		// Modulate by slow continuous shoreward-drifting Perlin breakup (zero frac(uPhase) wrap snapping).
		float surfBreakup = 0.75;
		if (WaterWaves::HasSurfaceAssets()) {
			const float2 breakupUv = worldM / 9.5 + offshoreDir * (SharedData::Timer * 0.022);
			surfBreakup = lerp(0.45, 1.15, WaterWaves::WaterWindNoise.Sample(a_wrapSampler, breakupUv).a);
		}
		const float surfScale = swashBand * groupEnv * gate * surfBreakup * lerp(0.62, 1.10, stormT);
		res.breakingFoam = saturate(max(crestLip * 1.05, wakeTrail * shoreProx * 0.82) * surfScale);
		res.swashBubble = saturate(wakeTrail * shoreProx * surfScale * 0.72);
		return res;
	}
}

#endif
