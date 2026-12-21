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
	// t112: 512x64x2 R16_UNORM (slice 0 = T_CnoidalWaveProfile, slice 1 = T_CnoidalHorizontal).
	Texture2DArray<float> WaterCnoidalLut : register(t112);

	bool IsEnabled()
	{
		return WaterFlags::HasAllFlags(WaterFlags::kFlagShorelineReady);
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
		float du1DsOffshore;  // analytic metric phase rate d(uPhase)/d(s_offshore) in cycles/m (< 0)
		float groupEnv;       // dispersive group-velocity wave-set & calm-lull envelope [0.18, 1.28]
		float exposure;       // windward/leeward coastal wave exposure
		float stormT;
		float2 offshoreN;     // unit world vector pointing offshore (away from beach)
		float2 shorewardDir;  // -offshoreN (points straight onto the beach)
		float2 tangentDir;    // along-shore unit tangent perpendicular to shorewardDir
	};

	struct SurfEval
	{
		float2 slopeXY;      // metric dZ/d(x,y) asymmetric Cnoidal wave slope matching DS displacement 1:1
		float breakingFoam;  // breaking crest & swash trailing foam mask [0, 1]
	};

	// Unified CoastlineCalm factor (delegates to single definition in WaterFlags).
	float ComputeCoastlineCalm(float a_rawShoreDistM)
	{
		return WaterFlags::ComputeCoastlineCalm(a_rawShoreDistM);
	}

	// Shared DS/PS shoreline displacement & slope amplitude contract (single height model, P1-7):
	// both DS 3D vertex displacement and PS metric finite-difference normal share identical depth gate,
	// distance fade, shoaling amplitude, and McCowan depth safety scaling.
	void ComputeCnoidalAmplitudes(
		CoastState a_st,
		float a_waveDepthM,
		float a_distM,
		out float a_outAmpZ,
		out float a_outAmpXY,
		out float a_outMaxSafeZ,
		out float a_outCommon)
	{
		const float distFade = 1.0 - smoothstep(105.0, 165.0, a_distM);
		a_outCommon = a_st.groupEnv * a_st.exposure * distFade;
		const float depthSafeZ = smoothstep(0.18, 0.90, a_waveDepthM);
		const float rawAmpZ = lerp(0.14, 0.62, a_st.stormT) * (0.42 + 0.90 * a_st.shoalCurve) * a_outCommon * depthSafeZ;
		a_outMaxSafeZ = max(a_waveDepthM, 0.0) * 0.40;
		const float clampScale = (rawAmpZ > 1e-4) ? min(1.0, a_outMaxSafeZ / rawAmpZ) : 0.0;
		a_outAmpZ = rawAmpZ * clampScale;

		const float sharpenMask = 1.0 - smoothstep(2.5, a_st.coastDistM * 0.85, a_st.shoreDistM);
		const float depthSafeXY = smoothstep(0.35, 1.25, a_waveDepthM);
		a_outAmpXY = min(lerp(0.10, 0.72, a_st.stormT) * sharpenMask * a_outCommon * depthSafeXY, 0.76);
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
		st.du1DsOffshore = 0.0;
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
		//    ultra-slow spatially-uniform phase evolution keeps consecutive wave fronts curving smoothly around bays
		//    with ZERO grad(shorewardDir) * t shear and ZERO sideways beach drift.
		const float2 windPerp = float2(-windDir.y, windDir.x);
		const float distCloudA = SampleCoastCloudNoise(
			a_wrapSampler, a_worldM / 34.0 + float2(t * 0.0018, -t * 0.0011));
		const float distCloudB = SampleCoastCloudNoise(
			a_wrapSampler, a_worldM / 58.0 + float2(-t * 0.0012, t * 0.0015) + float2(0.37, 0.61));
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
		st.shoalCurve = pow(max(st.shoreProx, 0.0), 2.2);
		st.shoreBandMask = smoothstep(0.0, 1.8, st.rawShoreDistM) * (1.0 - smoothstep(st.coastDistM * 0.48, st.coastDistM, st.shoreDistM));

		// 2. WKB shallow-water phase compression (c = sqrt(g*h) -> wavelengths visibly compress & decelerate as
		//    waves shoal onto the beach) + non-periodic spatiotemporal phase wander & incommensurate secondary
		//    shoreward swell harmonic (reuses the two drifting cloud octaves distCloudA/B to save 3 texture taps/px).
		const float wkbGrad = pow(cnoidalGrad, 1.28);
		const float waveCount1 = lerp(3.4, 5.6, st.stormT);
		// Aligns with BP_EasyWaterscape CoastwaveSpeed: lazy ~9 s calm fog lapping -> ~6.3 s clear -> ~4.5 s storm surf.
		const float waveSpeed1 = lerp(0.11, 0.22, st.stormT);
		const float phaseWander = ((distCloudA - 0.5) * 0.44 + (distCloudB - 0.5) * 0.28);
		st.uPhase = frac(wkbGrad * waveCount1 - t * waveSpeed1 + phaseWander);
		// Analytic metric phase gradient d(uPhase)/d(s_offshore) in cycles/m for 1:1 DS height <-> PS metric slope.
		st.du1DsOffshore = -1.28 * pow(max(cnoidalGrad, 1e-4), 0.28) * waveCount1 /
		                   max(st.coastDistM * max(distortFactor, 0.70), 1.0);

		// Secondary detuned shoreward swell (incommensurate 0.69x wavenumber / 0.73x frequency): interferes
		// constructively into surging sets and destructively into gentler/asymmetric crests, never repeating.
		const float waveCount2 = waveCount1 * 0.69;
		const float waveSpeed2 = waveSpeed1 * 0.73;
		const float phaseWander2 = (distCloudB - 0.5) * 0.42 - (distCloudA - 0.5) * 0.18;
		st.uPhase2 = frac(wkbGrad * waveCount2 - t * waveSpeed2 + phaseWander2 + 0.37);

		// 3. Dispersive group-velocity WaveGroupEnvelope (MF_EasyWater_Coastline:85-87, T_smoothCloudsNoise_02_D):
		//    bounded-cycle shoreward drift along st.shorewardDir advances wave-sets onto the beach with zero shear.
		static const float kSetCycleSec = 18.0;
		const float sp0 = frac(t / kSetCycleSec);
		const float sp1 = frac(sp0 + 0.5);
		const float sw0 = 0.5 - 0.5 * cos(sp0 * 6.2831853);
		const float sw1 = 1.0 - sw0;
		const float setSpeedMps = lerp(0.28, 0.55, st.stormT);
		const float setPocket0 = SampleCoastCloudNoise(
			a_wrapSampler, (a_worldM - st.shorewardDir * ((sp0 - 0.5) * kSetCycleSec * setSpeedMps)) / 22.0 + float2(0.23, 0.89));
		const float setPocket1 = SampleCoastCloudNoise(
			a_wrapSampler, (a_worldM - st.shorewardDir * ((sp1 - 0.5) * kSetCycleSec * setSpeedMps)) / 22.0 + float2(0.67, 0.31));
		const float setPocket = setPocket0 * sw0 + setPocket1 * sw1;
		const float groupField = saturate(distCloudB * 0.58 + setPocket * 0.56 - 0.08);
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

		float ampZ, ampXY, maxSafeZ, common;
		ComputeCnoidalAmplitudes(st, a_localDepthM, a_distM, ampZ, ampXY, maxSafeZ, common);
		if (common * st.shoreBandMask <= 1e-3)
			return 0.0;

		// 1. Vertical dual-harmonic Cnoidal crest lift (T_CnoidalWaveProfile, slice 0) using shared amplitude contract.
		const float prof1 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(st.uPhase, st.lutV, 0.0), 0.0);
		const float prof2 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(st.uPhase2, saturate(st.lutV + 0.25), 0.0), 0.0);
		const float heightSigned = ((prof1 * 2.0 - 1.0) * 0.78 + (prof2 * 2.0 - 1.0) * 0.28) * st.shoreBandMask;
		float dispZ = heightSigned * ampZ;

		// 2. Beach swash runup surge (MF_EasyWater_Coastline:101-103, UprushPhaseFrac = 0.32):
		//    gentle uprush/backwash pulse modulated by dual-harmonic phase & wave-set envelope in 0.18..1.75 m shallows.
		const float runupPhase1 = 1.0 - frac(st.uPhase - 0.20);
		const float runupPulse1 = min(smoothstep(0.0, 0.32, runupPhase1), 1.0 - smoothstep(0.32, 1.0, runupPhase1));
		const float runupPhase2 = 1.0 - frac(st.uPhase2 - 0.20);
		const float runupPulse2 = min(smoothstep(0.0, 0.32, runupPhase2), 1.0 - smoothstep(0.32, 1.0, runupPhase2));
		const float runupPulse = runupPulse1 * 0.74 + runupPulse2 * 0.32;
		const float runupBand = smoothstep(0.18, 0.48, a_localDepthM) * (1.0 - smoothstep(0.85, 1.75, a_localDepthM)) * st.shoreProx;
		dispZ += runupPulse * runupBand * lerp(0.02, 0.13, st.stormT) * common;

		// Cap vertical surf displacement strictly below McCowan breaking depth to avoid beach terrain poke-through.
		dispZ = clamp(dispZ, -maxSafeZ * 0.45, maxSafeZ);

		// 3. 3D Horizontal shoreward wave curling (T_CnoidalHorizontal, slice 1, MF_EasyWater_Coastline:93-96):
		//    pitches wave crests forward into asymmetric steep-front curling rollers without foldback.
		const float horiz1 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(st.uPhase, st.lutV, 1.0), 0.0);
		const float horiz2 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(st.uPhase2, saturate(st.lutV + 0.25), 1.0), 0.0);
		const float horizSigned = ((horiz1 * 2.0 - 1.0) * 0.78 + (horiz2 * 2.0 - 1.0) * 0.28) * st.shoreBandMask;
		const float2 dispXY = st.shorewardDir * (horizSigned * ampXY);

		return float3(dispXY, dispZ);
	}

	// Pixel Shader synchronized dual-harmonic asymmetric Cnoidal metric slope + non-repeating lacy breaking surf foam.
	// Uses the exact same world LAND depth (a_waveDepthM), depth gate, distance fade, and height amplitudes as DS_Main.
	SurfEval EvaluateSurface(
		SamplerState a_wrapSampler,
		float4 a_hydro,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float a_distM,
		float a_oceanMask,
		float a_waveDepthM,
		float a_contactDepthM,
		bool a_isInterior,
		bool a_needFoam = true)
	{
		SurfEval res;
		res.slopeXY = 0.0;
		res.breakingFoam = 0.0;

		if (a_isInterior || a_oceanMask <= 0.01 || a_hydro.r >= 66.5 || a_distM > 195.0 || max(a_waveDepthM, a_contactDepthM) <= 0.02)
			return res;

		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * WaterWaves::kUnitsToMeters;
		const CoastState st = ComputeCoastlineState(a_wrapSampler, a_hydro, worldM);
		if (!st.active)
			return res;

		const float t = SharedData::Timer;

		// 1. Metric finite-difference derivative of the shared DS Cnoidal displacement function (P1-7):
		//    dZ/ds_offshore = (dZ/du * du/ds_offshore) / max(1 - dHoriz/du * du/ds_offshore, 0.28).
		const float du = 0.045;
		const float invTwoDu = 1.0 / (2.0 * du);
		const float pPlus1 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(st.uPhase + du), st.lutV, 0.0), 0.0);
		const float pMinus1 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(st.uPhase - du), st.lutV, 0.0), 0.0);
		const float hPlus1 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(st.uPhase + du), st.lutV, 1.0), 0.0);
		const float hMinus1 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(st.uPhase - du), st.lutV, 1.0), 0.0);

		const float lutV2 = saturate(st.lutV + 0.25);
		const float pPlus2 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(st.uPhase2 + du), lutV2, 0.0), 0.0);
		const float pMinus2 = WaterCnoidalLut.SampleLevel(a_wrapSampler, float3(frac(st.uPhase2 - du), lutV2, 0.0), 0.0);

		float ampZ, ampXY, maxSafeZ, dispCommon;
		ComputeCnoidalAmplitudes(st, a_waveDepthM, a_distM, ampZ, ampXY, maxSafeZ, dispCommon);
		if (ampZ > 1e-4 && st.shoreBandMask > 1e-4) {
			const float dzDu1 = ((pPlus1 - pMinus1) * 2.0 * invTwoDu) * 0.78 * st.shoreBandMask * ampZ;
			const float dHorizDu1 = ((hPlus1 - hMinus1) * 2.0 * invTwoDu) * 0.78 * st.shoreBandMask * ampXY;
			const float dzDs1 = dzDu1 * st.du1DsOffshore;
			const float dxDs1 = max(1.0 - dHorizDu1 * st.du1DsOffshore, 0.28);

			const float dzDu2 = ((pPlus2 - pMinus2) * 2.0 * invTwoDu) * 0.28 * st.shoreBandMask * ampZ;
			const float dzDs2 = dzDu2 * (st.du1DsOffshore * 0.69);

			const float metricSlopeOffshore = (dzDs1 / dxDs1 + dzDs2) * a_oceanMask;
			res.slopeXY = st.offshoreN * clamp(metricSlopeOffshore, -0.68, 0.68);
		}
		if (!a_needFoam)
			return res;

		// 2. Non-repeating UE 5.7 MF_EasyWater_Coastline breaking crest + trailing swash foam:
		//    reuses midpoint of +/-0.045 Cnoidal LUT taps (saving 2 LUT fetches/px) and continuous dual-scale advection.
		const float foamDistFade = 1.0 - smoothstep(115.0, 185.0, a_distM);
		const float foamCommon = st.groupEnv * st.exposure * a_oceanMask * foamDistFade;
		const float prof1 = 0.5 * (pPlus1 + pMinus1);
		const float prof2 = 0.5 * (pPlus2 + pMinus2);
		const float profComb = saturate(prof1 * 0.80 + prof2 * 0.26);
		const float heightSigned = (profComb * 2.0 - 1.0) * st.shoreBandMask;

		const float wakePhase1 = frac(st.uPhase + 0.85);
		const float leadingFeather1 = 1.0 - smoothstep(0.88, 0.992, wakePhase1);
		const float wakeFoam1 = leadingFeather1 * (1.0 - smoothstep(0.0, 0.72, 1.0 - wakePhase1));

		const float wakePhase2 = frac(st.uPhase2 + 0.85);
		const float leadingFeather2 = 1.0 - smoothstep(0.88, 0.992, wakePhase2);
		const float wakeFoam2 = leadingFeather2 * (1.0 - smoothstep(0.0, 0.68, 1.0 - wakePhase2));

		// Blend primary & secondary breaking trails so constructive sets produce rich swash trails while
		// out-of-phase secondary crests create subtle organic secondary surf lips instead of rigid periodicity.
		const float wakeFoam = saturate(max(wakeFoam1, wakeFoam2 * 0.55) + 0.20 * min(wakeFoam1, wakeFoam2));
		const float waveFace = saturate(heightSigned * max(wakePhase1, wakePhase2 * 0.65) * 6.0 + 1.0);

		float perlinDetail = 0.58;
		if (WaterWaves::HasSurfaceAssets()) {
			// 2-Phase raised-cosine bounded-cycle shoreward advection strictly along st.shorewardDir
			// (aligned to UE 5.7 MF_EasyWater_Coastline:79 CoastwaveFoamAdvection = 0.5):
			//   - Strictly follows breaking waves ONTO the beach at physical swash speed (0.32..0.68 m/s)
			//   - Bounded displacement (+/-1.2 m) -> mathematically ZERO grad(shorewardDir)*t shear forever
			//   - Raised-cosine 2-phase blend -> mathematically ZERO frac() teleport snaps.
			static const float kSurfCycleSec = 6.0;
			const float p0 = frac(t / kSurfCycleSec);
			const float p1 = frac(p0 + 0.5);
			const float w0 = 0.5 - 0.5 * cos(p0 * 6.2831853);
			const float w1 = 1.0 - w0;
			const float surfAdvectMps = lerp(0.32, 0.68, st.stormT);
			const float2 adv0 = st.shorewardDir * ((p0 - 0.5) * kSurfCycleSec * surfAdvectMps);
			const float2 adv1 = st.shorewardDir * ((p1 - 0.5) * kSurfCycleSec * surfAdvectMps);

			const float2 fineUv0 = (worldM - adv0) / 6.5;
			const float2 fineUv1 = (worldM - adv1) / 6.5 + float2(0.37, 0.61);
			const float2 midUv0 = (worldM - adv0 * 0.65) / 15.5;
			const float2 midUv1 = (worldM - adv1 * 0.65) / 15.5 + float2(0.61, 0.29);

			const float pFine = WaterWaves::WaterWindNoise.Sample(a_wrapSampler, fineUv0).a * w0 +
			                    WaterWaves::WaterWindNoise.Sample(a_wrapSampler, fineUv1).a * w1;
			const float pMid = WaterWaves::WaterWindNoise.Sample(a_wrapSampler, midUv0).b * w0 +
			                   WaterWaves::WaterWindNoise.Sample(a_wrapSampler, midUv1).b * w1;
			perlinDetail = smoothstep(0.18, 1.18, pFine * 0.64 + pMid * 0.56);
		}

		// Suppress breaking surf inside flat < 8 cm stagnant beach puddles using optical contact depth.
		const float swashDepthGate = smoothstep(0.04, 0.18, a_contactDepthM);
		// CoastwaveFoamThreshold: outer shoaling rollers stay glassy emerald-blue while breaking white foam forms
		// strictly in the inner plunge/swash belt (< 18 m) where offshore FFT whitecaps have already subsided to 0.
		const float foamProx = pow(st.shoreProx, lerp(2.05, 1.38, st.stormT));
		const float trailCore = foamProx * smoothstep(1.0 - foamProx, 1.0, wakeFoam * perlinDetail * 1.30) * waveFace;
		const float plungeLip = smoothstep(0.60, 0.90, profComb) * pow(st.shoreProx, 1.95) * smoothstep(0.20, 0.76, perlinDetail);
		res.breakingFoam = saturate(max(trailCore, plungeLip * 0.88) * swashDepthGate * foamCommon * lerp(0.42, 1.32, smoothstep(0.05, 0.95, st.stormT)));

		return res;
	}
}

#endif
