// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_WATER_SHORELINE_HLSLI
#define FO4_WATER_EFFECTS_WATER_SHORELINE_HLSLI

// Stage W3C: World-Space WaterHydroMap-Driven 3D Cnoidal Shoreline Breaking Waves & Swash
// Strictly aligned to William Faucher, EasyWaterscape (UE 5.7):
//   - MF_EasyWater_CnoidalHeight_01: T_CnoidalWaveProfile (slice 0) & T_CnoidalHorizontal (slice 1) in WaterCnoidalLut (t112),
//     FaceweightMask = 6.0, WakeFoam trail = 0.75, finite-difference slope with horizontal steepening divisor.
//   - MF_EasyWater_Coastline + BP_EasyWaterscape: world-space 2D JFA shoreDistM & Gaussian-smoothed offshoreNormalXY
//     from WaterHydroMap (t113), real T_smoothCloudsNoise_02_D CoastlineDistortion (-0.5 strength, shared 1:1 in DS & PS
//     via WaterWindNoise t109), dispersive group-velocity WaveGroupEnvelope (0.16..1.28 genuine sets, lulls & shifting
//     breaking pockets), dual-harmonic incommensurate shoreward swell interference + non-periodic phase wander (eliminates
//     metronomic fixed-interval wave stepping), continuous non-wrapping Perlin/cloud foam advection (eliminates once-per-wave
//     frac() teleport snaps), full 3D horizontal shoreward curling + vertical lift + swash runup, and WindwardMasking.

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

	struct CoastState
	{
		bool active;
		float rawShoreDistM;
		float shoreDistM;
		float coastDistM;
		float shoreProx;      // 0 offshore -> 1 at beach waterline
		float shoalCurve;     // non-linear shoaling steepening envelope
		float shoreBandMask;  // 0 at waterline & offshore outer edge, 1 across active surf zone
		float lutV;           // 0 sharp Cnoidal breaking crest at beach -> 1 smooth offshore sine swell
		float uPhase;         // [0, 1) primary advancing shoreward wave phase
		float uPhase2;        // [0, 1) incommensurate secondary shoreward harmonic phase (breaks metronomic repetition)
		float groupEnv;       // dispersive group-velocity wave-set & calm-lull envelope [0.16, 1.28]
		float exposure;       // windward/leeward coastal wave exposure
		float stormT;
		float2 offshoreN;     // unit world vector pointing offshore (away from beach)
		float2 shorewardDir;  // -offshoreN (points straight onto the beach)
		float2 tangentDir;    // along-shore unit tangent perpendicular to shorewardDir
	};

	struct SurfEval
	{
		float2 slopeXY;      // asymmetric shoreward-steepening Cnoidal wave slope contribution
		float breakingFoam;  // breaking crest & swash trailing foam mask [0, 1]
		float coastFftMask;  // UE 5.7 CoastlineFoamMask (0 on active Cnoidal beaches -> zero wind-crossed foam)
	};

	// Unified CoastlineCalm factor (delegates to single physical model in WaterWaves::ComputeCoastlineCalm).
	float ComputeCoastlineCalm(float a_rawShoreDistM)
	{
		return WaterWaves::ComputeCoastlineCalm(a_rawShoreDistM);
	}

	// Sample smooth multi-octave cloud noise identically in DS and PS (SampleLevel 0 -> 100% DS/PS geometry sync).
	float SampleCoastCloudNoise(SamplerState a_wrapSampler, float2 a_uv)
	{
		if (WaterWaves::HasSurfaceAssets()) {
			return WaterWaves::WaterWindNoise.SampleLevel(a_wrapSampler, a_uv, 0.0).b;
		}
		const float2 p = a_uv * 6.2831853;
		return 0.5 + 0.25 * sin(p.x + cos(p.y * 1.13)) + 0.25 * cos(p.y * 0.91 - sin(p.x * 0.87));
	}

	// Shared bit-identical world-space coastline state evaluated identically by DS (3D WPO) and PS (normal + foam)
	// directly from WaterHydroMap (t113: R=shoreDistM, GB=offshoreNormalXY, A=openSeaFetch) + WaterWindNoise (t109).
	CoastState ComputeCoastlineState(
		SamplerState a_wrapSampler,
		float4 a_hydro,
		float2 a_worldM)
	{
		CoastState st;
		st.active = false;
		st.rawShoreDistM = a_hydro.r;
		st.shoreDistM = a_hydro.r;
		st.coastDistM = 36.0;
		st.shoreProx = 0.0;
		st.shoalCurve = 0.0;
		st.shoreBandMask = 0.0;
		st.lutV = 1.0;
		st.uPhase = 0.0;
		st.uPhase2 = 0.0;
		st.groupEnv = 1.0;
		st.exposure = 1.0;
		st.stormT = 0.0;
		st.offshoreN = float2(0.0, 1.0);
		st.shorewardDir = float2(0.0, -1.0);
		st.tangentDir = float2(1.0, 0.0);

		const float openFetch = saturate(a_hydro.a);
		if (!IsEnabled() || !WaterWaves::HasHydroMap() || openFetch <= 0.05)
			return st;

		const float2 windXY = FO4SharedData::WeatherWindState.xy;
		const float rawWind = length(windXY);
		const float2 windDir = (rawWind > 0.25) ? (windXY / rawWind) : float2(0.8660254, 0.5);
		// Stage W4A: Single unified Beaufort marine sea-state index shared 1:1 with WaterWaveCS, WaterWaves & WaterFoam.
		st.stormT = saturate(FO4SharedData::WaterWeatherState.x);
		// Surf zone width scales smoothly across Fog/Calm (24 m) -> Clear (33 m) -> Overcast (40 m) -> Storm (48 m).
		st.coastDistM = lerp(24.0, 48.0, st.stormT);

		if (a_hydro.r >= st.coastDistM * 1.38)
			return st;

		const float nLen = length(a_hydro.gb);
		if (nLen <= 0.10)
			return st;
		st.offshoreN = a_hydro.gb / nLen;
		st.shorewardDir = -st.offshoreN;
		st.tangentDir = float2(-st.shorewardDir.y, st.shorewardDir.x);

		const float t = SharedData::Timer;

		// 1. Real UE 5.7 T_smoothCloudsNoise_02_D organic coastline distortion (MF_EasyWater_Coastline:64-65,
		//    BP_EasyWaterscape CoastlineDistortionStrength = -0.5, CoastlineDistortionTiling = 6.0 -> ~33 m scale):
		//    slowly drifts onshore & alongshore at incommensurate rates so consecutive wave fronts curve into
		//    unique advancing lobes & lagging bays rather than following one static rigid track.
		const float distCloudA = SampleCoastCloudNoise(
			a_wrapSampler, a_worldM / 34.0 - st.shorewardDir * (t * 0.012) + st.tangentDir * (t * 0.005));
		const float distCloudB = SampleCoastCloudNoise(
			a_wrapSampler, a_worldM / 58.0 - st.shorewardDir * (t * 0.007) - st.tangentDir * (t * 0.006) + float2(0.37, 0.61));
		const float distCloud = distCloudA * 0.65 + distCloudB * 0.35;
		// UE 5.7 lerp(1.0, cloud, -0.5) centered around 1.0 -> organic +-26% wavefront warp.
		const float distortFactor = lerp(0.76, 1.28, distCloud);
		st.shoreDistM = a_hydro.r / max(distortFactor, 0.70);
		if (st.shoreDistM >= st.coastDistM)
			return st;

		// Smooth shoaling progress: 0 at outer surf edge -> 1 at dry beach waterline.
		const float cnoidalGrad = saturate(1.0 - st.shoreDistM / st.coastDistM);
		st.shoreProx = 1.0 - smoothstep(0.0, st.coastDistM, st.shoreDistM);
		// Non-linear shoaling curve (MF_EasyWater_Coastline CoastlineShoalingCurve): waves stay modest offshore,
		// then steepen & peak as they enter the inner 18 m breaking zone.
		st.shoalCurve = pow(st.shoreProx, 2.2);
		st.shoreBandMask = smoothstep(0.0, 1.8, st.rawShoreDistM) * (1.0 - smoothstep(st.coastDistM * 0.48, st.coastDistM, st.shoreDistM));

		// 2. WKB shallow-water phase compression (c = sqrt(g*h) -> wavelengths visibly compress & decelerate as
		//    waves shoal onto the beach) + non-periodic spatiotemporal phase wander & incommensurate secondary
		//    shoreward swell harmonic (breaks rigid monochromatic metronome timing while keeping 100% shoreward
		//    propagation with zero 90-degree cross-hatching).
		const float wkbGrad = pow(cnoidalGrad, 1.28);
		const float waveCount1 = lerp(3.4, 5.6, st.stormT);
		// Aligns with BP_EasyWaterscape CoastwaveSpeed: lazy ~9 s calm fog lapping -> ~6.3 s clear -> ~4.5 s storm surf.
		const float waveSpeed1 = lerp(0.11, 0.22, st.stormT);
		const float phaseNoiseA = SampleCoastCloudNoise(
			a_wrapSampler, a_worldM / 36.0 - st.shorewardDir * (t * 0.016) + st.tangentDir * (t * 0.009) + float2(0.19, 0.73));
		const float phaseNoiseB = SampleCoastCloudNoise(
			a_wrapSampler, a_worldM / 64.0 - st.shorewardDir * (t * 0.009) - st.tangentDir * (t * 0.007) + float2(0.53, 0.29));
		const float phaseWander = ((phaseNoiseA - 0.5) * 0.44 + (phaseNoiseB - 0.5) * 0.28);
		st.uPhase = frac(wkbGrad * waveCount1 - t * waveSpeed1 + phaseWander);

		// Secondary detuned shoreward swell (incommensurate 0.69x wavenumber / 0.73x frequency): interferes
		// constructively into surging sets and destructively into gentler/asymmetric crests, never repeating.
		const float waveCount2 = waveCount1 * 0.69;
		const float waveSpeed2 = waveSpeed1 * 0.73;
		const float phaseWander2 = (phaseNoiseB - 0.5) * 0.42 - (phaseNoiseA - 0.5) * 0.18;
		st.uPhase2 = frac(wkbGrad * waveCount2 - t * waveSpeed2 + phaseWander2 + 0.37);

		// 3. Dispersive group-velocity WaveGroupEnvelope (MF_EasyWater_Coastline:85-87, T_smoothCloudsNoise_02_D):
		//    packets advance shoreward at c_g ~ 0.5 * c_phase while shifting laterally along the beach so individual
		//    crests grow as they enter an active surf packet, break in localized organic arcs, and subside into calm
		//    lulls — never uniform full-beach stripes marching in lockstep.
		const float setPacket = SampleCoastCloudNoise(
			a_wrapSampler, a_worldM / 42.0 - st.shorewardDir * (t * 0.016) + st.tangentDir * (t * 0.008) + float2(0.71, 0.13));
		const float setPocket = SampleCoastCloudNoise(
			a_wrapSampler, a_worldM / 22.0 - st.shorewardDir * (t * 0.014) - st.tangentDir * (t * 0.015) + float2(0.23, 0.89));
		const float groupField = saturate(setPacket * 0.62 + setPocket * 0.54 - 0.10);
		st.groupEnv = lerp(0.18, 1.28, smoothstep(0.14, 0.86, groupField));

		// Windward exposure (MF_EasyWater_Coastline:90-91): onshore wind drives stronger breakers, sheltered coves stay gentler.
		const float windDot = dot(st.shorewardDir, windDir);
		st.exposure = lerp(0.58, 1.15, saturate(windDot * 0.5 + 0.5)) * openFetch;

		// Verified against T_CnoidalWaveProfile.png & MF_EasyWater_CnoidalHeight_01:17:
		//   V = 0 -> sharp peaked breaking Cnoidal crest at beach, V = 1 -> smooth sinusoidal swell offshore.
		st.lutV = saturate(1.0 - cnoidalGrad);
		st.active = true;
		return st;
	}

	// Domain Shader full 3D Cnoidal shoreline breaking-wave displacement (meters: XY horizontal forward curling + Z crest lift + swash runup).
	float3 ComputeDisplacement3D(
		SamplerState a_wrapSampler,
		float4 a_hydro,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float a_localDepthM,
		float a_distM)
	{
		if (a_distM > 165.0 || a_localDepthM <= 0.14)
			return 0.0;

		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * WaterWaves::kUnitsToMeters;
		const CoastState st = ComputeCoastlineState(a_wrapSampler, a_hydro, worldM);
		if (!st.active)
			return 0.0;

		const float distFade = 1.0 - smoothstep(105.0, 165.0, a_distM);
		const float common = st.groupEnv * st.exposure * distFade;
		if (common * st.shoreBandMask <= 1e-3)
			return 0.0;

		// 1. Vertical dual-harmonic Cnoidal crest lift (T_CnoidalWaveProfile, slice 0) with safe shallow-beach taper.
		const float prof1 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(st.uPhase, st.lutV, 0.0), 0.0);
		const float prof2 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(st.uPhase2, saturate(st.lutV + 0.25), 0.0), 0.0);
		const float heightSigned = ((prof1 * 2.0 - 1.0) * 0.78 + (prof2 * 2.0 - 1.0) * 0.28) * st.shoreBandMask;
		const float depthSafeZ = smoothstep(0.28, 1.05, a_localDepthM);
		const float ampZ = lerp(0.10, 0.60, st.stormT) * (0.42 + 0.90 * st.shoalCurve) * common * depthSafeZ;
		float dispZ = heightSigned * ampZ;

		// 2. Beach swash runup surge (MF_EasyWater_Coastline:101-103, UprushPhaseFrac = 0.32):
		//    gentle uprush/backwash pulse modulated by dual-harmonic phase & wave-set envelope in 0.22..1.5 m shallows.
		const float runupPhase1 = 1.0 - frac(st.uPhase - 0.20);
		const float runupPulse1 = min(smoothstep(0.0, 0.32, runupPhase1), 1.0 - smoothstep(0.32, 1.0, runupPhase1));
		const float runupPhase2 = 1.0 - frac(st.uPhase2 - 0.20);
		const float runupPulse2 = min(smoothstep(0.0, 0.32, runupPhase2), 1.0 - smoothstep(0.32, 1.0, runupPhase2));
		const float runupPulse = runupPulse1 * 0.74 + runupPulse2 * 0.32;
		const float runupBand = smoothstep(0.18, 0.48, a_localDepthM) * (1.0 - smoothstep(0.85, 1.75, a_localDepthM)) * st.shoreProx;
		dispZ += runupPulse * runupBand * lerp(0.02, 0.13, st.stormT) * common;

		// Cap vertical surf displacement strictly below McCowan breaking depth to avoid beach terrain poke-through.
		const float maxSafeZ = a_localDepthM * 0.40;
		dispZ = clamp(dispZ, -maxSafeZ * 0.45, maxSafeZ);

		// 3. 3D Horizontal shoreward wave curling (T_CnoidalHorizontal, slice 1, MF_EasyWater_Coastline:93-96):
		//    pitches wave crests forward into asymmetric steep-front curling rollers without foldback.
		const float horiz1 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(st.uPhase, st.lutV, 1.0), 0.0);
		const float horiz2 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(st.uPhase2, saturate(st.lutV + 0.25), 1.0), 0.0);
		const float horizSigned = ((horiz1 * 2.0 - 1.0) * 0.78 + (horiz2 * 2.0 - 1.0) * 0.28) * st.shoreBandMask;
		const float sharpenMask = smoothstep(st.coastDistM * 0.85, 2.5, st.shoreDistM);
		const float depthSafeXY = smoothstep(0.42, 1.35, a_localDepthM);
		const float ampXY = min(lerp(0.10, 0.72, st.stormT) * sharpenMask * common * depthSafeXY, 0.76);
		const float2 dispXY = st.shorewardDir * (horizSigned * ampXY);

		return float3(dispXY, dispZ);
	}

	// Pixel Shader synchronized dual-harmonic asymmetric Cnoidal wave slope + non-repeating lacy breaking surf foam.
	SurfEval EvaluateSurface(
		SamplerState a_wrapSampler,
		float4 a_hydro,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float a_distM,
		float a_oceanMask,
		float a_vertDepthM,
		bool a_isInterior)
	{
		SurfEval res;
		res.slopeXY = 0.0;
		res.breakingFoam = 0.0;
		res.coastFftMask = 0.0;

		if (a_isInterior || a_oceanMask <= 0.01 || a_distM > 195.0 || a_vertDepthM <= 0.02)
			return res;

		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * WaterWaves::kUnitsToMeters;
		const CoastState st = ComputeCoastlineState(a_wrapSampler, a_hydro, worldM);
		if (!st.active)
			return res;

		const float distFade = 1.0 - smoothstep(115.0, 185.0, a_distM);
		const float gate = a_oceanMask * distFade;
		const float common = st.groupEnv * st.exposure * gate;
		const float t = SharedData::Timer;

		// 1. Asymmetric shoreward-steepening dual-harmonic Cnoidal wave normal (matches DS_Main 1:1):
		//    since cnoidalGrad increases shoreward, (pMinus - pPlus) tilts the steep breaking face toward the beach.
		const float pPlus1 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(st.uPhase + 0.045), st.lutV, 0.0), 0.0);
		const float pMinus1 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(st.uPhase - 0.045), st.lutV, 0.0), 0.0);
		const float hPlus1 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(st.uPhase + 0.045), st.lutV, 1.0), 0.0);
		const float hMinus1 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(st.uPhase - 0.045), st.lutV, 1.0), 0.0);
		const float slope1 = ((pMinus1 - pPlus1) * st.shoreBandMask) / max(1.0 + (hPlus1 - hMinus1) * st.shoreBandMask * 1.25, 0.25);

		const float lutV2 = saturate(st.lutV + 0.25);
		const float pPlus2 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(st.uPhase2 + 0.045), lutV2, 0.0), 0.0);
		const float pMinus2 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(st.uPhase2 - 0.045), lutV2, 0.0), 0.0);
		const float slope2 = (pMinus2 - pPlus2) * st.shoreBandMask;

		const float slopeRaw = slope1 * 0.78 + slope2 * 0.24;
		const float depthSlopeFade = smoothstep(0.05, 0.42, a_vertDepthM);
		const float slopeAmp = lerp(0.24, 0.92, st.stormT) * (0.45 + 0.80 * st.shoalCurve) * common * depthSlopeFade;
		res.slopeXY = st.offshoreN * clamp(slopeRaw * slopeAmp, -0.68, 0.68);

		// 2. Non-repeating UE 5.7 MF_EasyWater_Coastline breaking crest + trailing swash foam:
		//    replaces the wrapping frac(uPhase + 1.7) UV offset (which snapped once per wave cycle) with continuous
		//    dual-scale shoreward + longshore Perlin/cloud advection so foam stretches, shears, and dissolves fluidly
		//    with zero wrap jumps and unique breaking pockets on every wave.
		const float prof1 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(st.uPhase, st.lutV, 0.0), 0.0);
		const float prof2 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(st.uPhase2, lutV2, 0.0), 0.0);
		const float profComb = saturate(prof1 * 0.80 + prof2 * 0.26);
		const float heightSigned = (profComb * 2.0 - 1.0) * st.shoreBandMask;

		const float wakePhase1 = frac(st.uPhase + 0.85);
		const float leadingFeather1 = smoothstep(0.992, 0.88, wakePhase1);
		const float wakeFoam1 = leadingFeather1 * (1.0 - smoothstep(0.0, 0.72, 1.0 - wakePhase1));

		const float wakePhase2 = frac(st.uPhase2 + 0.85);
		const float leadingFeather2 = smoothstep(0.992, 0.88, wakePhase2);
		const float wakeFoam2 = leadingFeather2 * (1.0 - smoothstep(0.0, 0.68, 1.0 - wakePhase2));

		// Blend primary & secondary breaking trails so constructive sets produce rich swash trails while
		// out-of-phase secondary crests create subtle organic secondary surf lips instead of rigid periodicity.
		const float wakeFoam = saturate(max(wakeFoam1, wakeFoam2 * 0.55) + 0.20 * min(wakeFoam1, wakeFoam2));
		const float waveFace = saturate(heightSigned * max(wakePhase1, wakePhase2 * 0.65) * 6.0 + 1.0);

		float perlinDetail = 0.58;
		if (WaterWaves::HasSurfaceAssets()) {
			const float2 swirlUv = worldM / 26.0 - st.shorewardDir * (t * 0.045) + st.tangentDir * (t * 0.020);
			const float2 swirl = (WaterWaves::WaterWindNoise.Sample(a_wrapSampler, swirlUv).rg * 2.0 - 1.0) * 0.14;
			const float2 fineUv = worldM / 6.5 - st.shorewardDir * (t * 0.14) + st.tangentDir * (t * 0.035) + swirl;
			const float2 midUv = worldM / 15.5 - st.shorewardDir * (t * 0.075) - st.tangentDir * (t * 0.040) - swirl * 0.5;
			const float pFine = WaterWaves::WaterWindNoise.Sample(a_wrapSampler, fineUv).a;
			const float pMid = WaterWaves::WaterWindNoise.Sample(a_wrapSampler, midUv).b;
			perlinDetail = smoothstep(0.14, 1.26, pFine * 0.64 + pMid * 0.56);
		}

		// Suppress breaking surf inside flat < 8 cm stagnant beach puddles (eliminates "snow in puddles").
		const float swashDepthGate = smoothstep(0.04, 0.18, a_vertDepthM);
		// CoastwaveFoamThreshold: outer shoaling rollers stay glassy emerald-blue while breaking white foam forms
		// strictly in the inner plunge/swash belt (< 18 m) where offshore FFT whitecaps have already subsided to 0.
		const float foamProx = pow(st.shoreProx, lerp(2.05, 1.38, st.stormT));
		const float trailCore = foamProx * smoothstep(1.0 - foamProx, 1.0, wakeFoam * perlinDetail * 1.30) * waveFace;
		const float plungeLip = smoothstep(0.60, 0.90, profComb) * pow(st.shoreProx, 1.95) * smoothstep(0.20, 0.76, perlinDetail);
		res.breakingFoam = saturate(max(trailCore, plungeLip * 0.88) * swashDepthGate * common * lerp(0.42, 1.32, smoothstep(0.05, 0.95, st.stormT)));

		// Coastal surf foam inside the active Cnoidal beach zone comes strictly from shore-aligned Cnoidal
		// breakingFoam + lacy swash (zero cross-directional wind FFT f0.y overlay).
		res.coastFftMask = 0.0;
		return res;
	}
}

#endif
