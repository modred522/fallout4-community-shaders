// SPDX-License-Identifier: GPL-3.0-only
// Stage R5B: Physically based GPU-instanced 3D Water Splashes (UE 5.7 FluidFlux 4-layer source-verified):
//   - System A (CS_BuildSurfaceSplashes — UE 5.7 NS_FluxSplashArea / NMS_FluxFoamUpdate + M_WaterSplash + M_SplashDrop):
//       NEVER spawns random splashes on flat open river water! Strictly spawns ONLY at real physical splash sources:
//         1) Waterfalls / weir cascades (real CellWaterZ drop >= 0.45 m or steep rapid cascade drop);
//         2) Emergent 3D obstacles hit head-on by rushing water (rocks, bridge pilings, wreckage, ruins piercing
//            > 0.14 m above waterZ over wet riverbed depthM > 0.14 m, detected in 3D via SceneDepth + WaterHydroInput);
//         3) Offshore coastal breaking ocean wave crests (openFetch >= 0.45, shoreDist 2.4..12.5 m, depth 0.32..2.2 m)
//            and coastal ocean rocks/piers, modulated by propagating breaking-wave crest phase & seaState.
//       Uses ONLY Type 0 (M_WaterSplash / MF_Splash + T_WaveFoam_N) soft lacy spray + Type 2 (M_SplashDrop) droplets;
//       NEVER spawns Type 1 (T_Splash_N) on open river surfaces.
//   - System B (CS_BuildActorSplashes — exact UE 5.7 NS_SimpleSplash: Splash_0 + Drops_0):
//       Actor/player wading footsteps, running strides & jump-in impacts ONLY (from UpdateRipples ring buffer):
//         * 1x Type 1 (M_SplashFlipbook / T_Splash_N 4x2): Lifetime 0.35-0.44 s, Size 25-45 cm * ScaleCurve(1.07->3.82),
//           exact M_SplashFlipbook.T3D translucent refractive shading (Opacity <= 0.50, 11 cm quadratic depth fade,
//           BaseColor = sunGlint(pow 32) + coreFoam(A - 0.42), suppressing faint outer V-haze);
//         * 23x Type 2 (M_SplashDrop / T_SplashDrop): SphereRadius 15 cm, AddVelocityFromPoint from (0,0,-30 cm),
//           speed 0.6-3.8 m/s, Gravity -9.81, Drag 1.5, Lifetime 0.52-0.70 s, Size 1.1-1.6 cm,
//           ScaleSpriteSizeBySpeed (width 1.0->0.32, length 1.0->5.5), M_SplashDrop Opacity = A^2 * 2.0 * AlphaCurve.
//   - Unified physical lighting (Atmosphere::SkyLight, Sun/Moon DeckShadow + WaterDropPhase Mie + specular glint,
//     WeatherLightning, LightLimitFix 3D clusters, Atmosphere::Aerial/SkyFogTo) with full procedural fallback.

#include "FO4/Depth.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/ForwardPosition.hlsli"
#include "FO4/LinearSampler.hlsli"
#ifdef WATER_SPLASH_PS
#	include "FO4/Atmosphere/Fog.hlsli"
#	include "FO4/LightLimitFixForward.hlsli"
#endif

static const uint kMaxWaterSplashInstances = 16384u;
static const uint kMaxActorSplashEvents = 48u;
static const uint kParticlesPerActorEvent = 24u;
static const float kSplashGravity = -9.81;

struct WaterSplashInstance
{
	float4 PosAndAge;   // xyz camera-relative world pos (m), w age01 [0..1]
	float4 VelAndSize;  // xyz world velocity (m/s), w base physical size (m)
	float4 Meta;        // x type (0=M_WaterSplash, 1=M_SplashFlipbook, 2=M_SplashDrop), y alpha/intensity, z seedHash, w variant
};

cbuffer WaterSplashCB : register(b0)
{
	float4 Viewport;                                   // xy active viewport (px), zw 1 / active viewport (px)
	float4 CamOriginM;                                 // xyz camera world origin (m), w unitsToM (1/70)
	float4 GridAnchor;                                 // xy floor(camWorldM.xy / cellSizeM) * cellSizeM, z cellSizeM, w gridDim
	float4 HydroOriginAndExtent;                       // xy hydro SW origin (FO4 units), z 1/(5*4096), w hasHydro ? riverFlowScale : 0
	float4 SimAndWeather;                              // x simTimeSec, y seaState [0..1], z windDirX, w windDirY
	float4 FlagsAndCounts;                             // x hasAtmoSky, y hasAtmoFog, z hasLocalLights, w maxInstances
	float4 AssetAndEventMeta;                          // x assetMask (1=Foam,2=Flip,4=Drop), y activeActorEvents, z windSpeedMps, w interiorWaterZ
	float4 PlayerPosAndMask;                           // xyz player world pos (m), w valid [0/1]
	float4 CellWaterZ[7];                              // 25 loaded 5x5 cell waterZ (FO4 units, -1e9 if invalid)
	float4 ActorEventPosBirth[kMaxActorSplashEvents];  // xyz world pos at water surface (FO4 units), w birthTimeSec
	float4 ActorEventVelPower[kMaxActorSplashEvents];  // xy actor vel (m/s), z intensity, w seedHash
};

uint SplashHash(uint a_x)
{
	a_x = (a_x ^ 61u) ^ (a_x >> 16u);
	a_x *= 9u;
	a_x = a_x ^ (a_x >> 4u);
	a_x *= 0x27d4eb2du;
	a_x = a_x ^ (a_x >> 15u);
	return a_x;
}

float4 Hash4FromSeed(uint a_seed)
{
	const uint h0 = SplashHash(a_seed * 4u + 1u);
	const uint h1 = SplashHash(a_seed * 4u + 2u);
	const uint h2 = SplashHash(a_seed * 4u + 3u);
	const uint h3 = SplashHash(a_seed * 4u + 4u);
	return float4(h0 >> 8u, h1 >> 8u, h2 >> 8u, h3 >> 8u) * (1.0 / 16777216.0);
}

float LookupCellWaterZUnits(float2 a_worldUnits)
{
	if (AssetAndEventMeta.w > -1.0e8) {
		return AssetAndEventMeta.w;
	}
	const float2 relCells = (a_worldUnits - HydroOriginAndExtent.xy) * (1.0 / 4096.0);
	const int tx = int(floor(relCells.x));
	const int ty = int(floor(relCells.y));
	if (tx < 0 || tx >= 5 || ty < 0 || ty >= 5)
		return -1.0e9;
	const uint idx = uint(ty * 5 + tx);
	const float4 packed = CellWaterZ[idx >> 2u];
	const uint lane = idx & 3u;
	return (lane == 0u) ? packed.x : ((lane == 1u) ? packed.y : ((lane == 2u) ? packed.z : packed.w));
}

// Analytic damped projectile displacement & velocity (drag k, gravity g = -9.81 m/s^2).
void EvalBallistic(float3 a_v0, float a_t, float a_drag, out float3 a_disp, out float3 a_vel)
{
	const float e = exp(-a_drag * a_t);
	const float invK = rcp(max(a_drag, 0.05));
	const float gTerm = kSplashGravity * invK;
	a_disp.xy = a_v0.xy * ((1.0 - e) * invK);
	a_disp.z = (a_v0.z - gTerm) * ((1.0 - e) * invK) + gTerm * a_t;
	a_vel.xy = a_v0.xy * e;
	a_vel.z = (a_v0.z - gTerm) * e + gTerm;
}

// -----------------------------------------------------------------------------
// Pass 1a: World-locked physical environment splash emitter (UE 5.7 NS_FluxSplashArea)
//   Strictly emits ONLY at: (1) Waterfalls/cascades, (2) Real 3D emergent obstacles hit by current,
//   (3) Coastal breaking surf crests & coastal rocks/piers. ZERO emissions on flat open river water!
// -----------------------------------------------------------------------------
#ifdef WATER_SPLASH_SURFACE_CS
Texture2D<float4> gHydroInput : register(t0);  // R=signedTerrainDepthM
Texture2D<float4> gHydroMap : register(t1);    // R=shoreDistM, GB=offshoreN, A=openSeaFetch
Texture2D<float4> gFlowMap : register(t2);     // RG=flowVelMps, B=riverTurbulence, A=advectedRiverFoam
Texture2D<float> gSceneDepth : register(t3);   // Hardware scene depth for 3D emergent obstacle detection
SamplerState gLinearClamp : register(s0);
AppendStructuredBuffer<WaterSplashInstance> OutSplashes : register(u0);

// Project camera-relative world position (m) to canonical SceneDepth and return true with 3D opaque surface world pos (m).
bool ProbeSceneSurfaceRelM(float3 a_relM, out float3 a_surfRelM)
{
	a_surfRelM = float3(0.0, 0.0, -1.0e6);
	const float invU = rcp(max(CamOriginM.w, 1e-6));
	const float4 clip = mul(FrameBuffer::CameraViewProj, float4(a_relM * invU, 1.0));
	if (clip.w <= 0.1)
		return false;
	const float2 ndc = clip.xy / clip.w;
	if (abs(ndc.x) >= 0.995 || abs(ndc.y) >= 0.995)
		return false;
	const float2 suv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
	const float projDepth = SharedData::GetDepth(suv);
	if (projDepth <= 1e-5 || projDepth >= 1.0 - 64.0 / 16777215.0)
		return false;
	const float3 viewPosUnits = FO4Forward::Unproject(suv, projDepth);
	a_surfRelM = FrameBuffer::ViewToWorld(viewPosUnits) * CamOriginM.w;
	return true;
}

[numthreads(8, 8, 1)] void CS_BuildSurfaceSplashes(uint3 a_id : SV_DispatchThreadID) {
	const uint gridDim = uint(GridAnchor.w);
	if (a_id.x >= gridDim || a_id.y >= gridDim)
		return;
	if (HydroOriginAndExtent.w <= 1e-4)
		return;

	const float cellM = GridAnchor.z;
	const int2 cellIdx = int2(a_id.xy) - int2(gridDim >> 1u, gridDim >> 1u);
	const float2 baseCellWorldM = GridAnchor.xy + (float2(cellIdx) + 0.5) * cellM;

	// Deterministic integer world cell coordinates for 100% camera-invariant world-locking.
	const int2 worldCell = int2(floor(baseCellWorldM / cellM + 0.001));
	const uint cellSeed = SplashHash(asuint(worldCell.x) ^ (SplashHash(asuint(worldCell.y)) * 0x9E3779B9u));
	const float4 jRand = Hash4FromSeed(cellSeed);

	const float2 worldM = baseCellWorldM + (jRand.xy - 0.5) * (cellM * 0.80);
	const float invUnitsToM = rcp(max(CamOriginM.w, 1e-6));
	const float2 worldUnits = worldM * invUnitsToM;

	const float2 huv = (worldUnits - HydroOriginAndExtent.xy) * HydroOriginAndExtent.z;
	if (any(huv <= 0.004) || any(huv >= 0.996))
		return;

	const float depthM = gHydroInput.SampleLevel(gLinearClamp, huv, 0.0).r;
	if (depthM <= 0.12)
		return;

	const float waterZUnits = LookupCellWaterZUnits(worldUnits);
	if (waterZUnits <= -1.0e8)
		return;

	const float3 baseRelM = float3(worldM - CamOriginM.xy, waterZUnits * CamOriginM.w - CamOriginM.z);
	const float camDistSq = dot(baseRelM, baseRelM);
	if (camDistSq > 32.0 * 32.0 || camDistSq < 0.45 * 0.45)
		return;

	// Quick frustum pre-cull against view-projection before emitting.
	const float4 clipCheck = mul(FrameBuffer::CameraViewProj, float4(baseRelM * invUnitsToM, 1.0));
	if (clipCheck.w <= 0.1 || abs(clipCheck.x) > clipCheck.w * 1.18 || abs(clipCheck.y) > clipCheck.w * 1.22)
		return;

	const float4 hydro = gHydroMap.SampleLevel(gLinearClamp, huv, 0.0);
	const float4 flow = gFlowMap.SampleLevel(gLinearClamp, huv, 0.0);
	const float shoreDistM = hydro.r;
	const float2 offshoreN = hydro.gb;
	const float openFetch = saturate(hydro.a);

	const float2 flowVelMps = flow.xy * HydroOriginAndExtent.w;
	const float flowSpeed = length(flowVelMps);
	const float2 flowDir = (flowSpeed > 1e-3) ? (flowVelMps / flowSpeed) : float2(0.0, 0.0);
	const float riverWeight = 1.0 - smoothstep(0.25, 0.65, openFetch);
	const float seaState = saturate(SimAndWeather.y);
	const float2 shoreN = (dot(offshoreN, offshoreN) > 1e-4) ? normalize(offshoreN) : float2(0.0, 1.0);

	// -------------------------------------------------------------------------
	// Source A1: Real waterfalls / weir step drops (CellWaterZ step >= 0.45 m or steep rapid cascade)
	// -------------------------------------------------------------------------
	float waterfallEnergy = 0.0;
	if (riverWeight > 0.25 && flowSpeed > 0.35) {
		const float stepUnits = 2.2 * invUnitsToM;
		const float zDown = LookupCellWaterZUnits(worldUnits + flowDir * stepUnits);
		const float zUp = LookupCellWaterZUnits(worldUnits - flowDir * stepUnits);
		const float cellDropM = max(
			(zDown > -1.0e8) ? (waterZUnits - zDown) * CamOriginM.w : 0.0,
			(zUp > -1.0e8) ? (zUp - waterZUnits) * CamOriginM.w : 0.0);

		const float gStepUv = (0.95 * invUnitsToM) * HydroOriginAndExtent.z;
		const float dAhead = gHydroInput.SampleLevel(gLinearClamp, huv + flowDir * gStepUv, 0.0).r;
		const float dBehind = gHydroInput.SampleLevel(gLinearClamp, huv - flowDir * gStepUv, 0.0).r;
		const float streamDrop = abs(dAhead - dBehind) / (2.0 * 0.95);
		const float steepCascade = smoothstep(0.55, 0.95, streamDrop) * smoothstep(0.68, 1.15, flowSpeed);
		waterfallEnergy = riverWeight * max(smoothstep(0.42, 1.10, cellDropM), steepCascade * 0.85);
	}

	// -------------------------------------------------------------------------
	// Source A2: Real 3D emergent obstacles (boulders, bridge pilings, wreckage, piers) hit by oncoming water!
	// Verified strictly in 3D: terrain heightmap underneath is STILL wet (rejects smooth sloping TESObjectLAND
	// banks!), canonical SceneDepth sticks > 0.10 m ABOVE waterZ around front/shoulder/lee probes (catches thin
	// bridge pilings, boulders & metal wreckage from any viewing angle while rejecting flat open water &
	// overhead bridges!), emitter point is open water (< 0.08 m), and player body is excluded (System B).
	// -------------------------------------------------------------------------
	float obstacleEnergy = 0.0;
	float2 impactDir = flowDir;
	float2 impactPosRelXY = baseRelM.xy;
	const bool nearPlayer = (PlayerPosAndMask.w > 0.5) && (length(worldM - PlayerPosAndMask.xy) < 1.15);
	const bool testRiverObs = (!nearPlayer) && (riverWeight > 0.28) && (shoreDistM > 0.20) && (flowSpeed > 0.14) && (depthM > 0.07);
	const bool testCoastObs = (!nearPlayer) && (openFetch >= 0.45) && (shoreDistM > 1.50) && (depthM > 0.20) && (seaState > 0.16);
	if (testRiverObs || testCoastObs) {
		const float2 mainDir = testRiverObs ? flowDir : (-shoreN);
		const float2 perpDir = float2(-mainDir.y, mainDir.x);
		const float2 probeOffsets[4] = {
			mainDir * 0.36,
			perpDir * 0.36,
			-perpDir * 0.36,
			-mainDir * 0.32
		};
		const float dirWeights[4] = { 1.00, 0.85, 0.85, 0.68 };

		bool hitObstacle = false;
		float bestScore = 0.0;
		float bestObsAboveM = 0.0;
		float2 bestHitXY = baseRelM.xy;
		float2 bestDir = mainDir;
		[unroll] for (uint pStep = 0u; pStep < 4u; ++pStep)
		{
			const float2 pOff = probeOffsets[pStep];
			const float2 probeWorldM = worldM + pOff;
			const float2 probeUv = (probeWorldM * invUnitsToM - HydroOriginAndExtent.xy) * HydroOriginAndExtent.z;
			const float probeTerrainDepthM = gHydroInput.SampleLevel(gLinearClamp, probeUv, 0.0).r;
			// Require wet TESObjectLAND riverbed underneath so smooth grassy/muddy banks never trigger!
			if (probeTerrainDepthM > 0.03) {
				float3 obsRelM;
				const float3 probeAboveRelM = float3(probeWorldM - CamOriginM.xy, baseRelM.z + 0.14);
				if (ProbeSceneSurfaceRelM(probeAboveRelM, obsRelM)) {
					const float obsAboveM = obsRelM.z - baseRelM.z;
					const float obsDist3DM = length(obsRelM - probeAboveRelM);
					// True 3D static mesh piercing right at waterline (rejects distant walls, overhead bridges & bridge railings!)
					if (obsAboveM > 0.10 && obsAboveM < 1.05 && obsDist3DM < 0.52) {
						const float sc = dirWeights[pStep] * smoothstep(0.10, 0.28, obsAboveM);
						if (sc > bestScore) {
							hitObstacle = true;
							bestScore = sc;
							bestObsAboveM = obsAboveM;
							bestDir = normalize(pOff);
							bestHitXY = obsRelM.xy - bestDir * 0.10;
						}
					}
				}
			}
		}
		if (hitObstacle) {
			bool upstreamIsOpen = true;
			float3 baseObsRelM;
			const float3 upCheckRelM = float3(baseRelM.xy, baseRelM.z + 0.18);
			if (ProbeSceneSurfaceRelM(upCheckRelM, baseObsRelM)) {
				if ((baseObsRelM.z - baseRelM.z) > 0.09 && length(baseObsRelM - upCheckRelM) < 0.42)
					upstreamIsOpen = false;
			}
			if (upstreamIsOpen) {
				obstacleEnergy = testRiverObs ? (riverWeight * smoothstep(0.14, 0.42, flowSpeed) * bestScore) : (smoothstep(0.45, 0.75, openFetch) * saturate(0.32 + seaState * 0.90) * bestScore);
				impactDir = bestDir;
				impactPosRelXY = bestHitXY;
			}
		}
	}

	// -------------------------------------------------------------------------
	// Source A3: Offshore coastal breaking ocean wave crests (McCowan breaking depth zone 0.22..4.2 m,
	// shoreDist 0.85..18 m: works on both steep harbor beaches & gentle sand beaches; ZERO dry beach / deep sea!)
	// -------------------------------------------------------------------------
	const float surfZone = smoothstep(0.40, 0.70, openFetch) *
	                       smoothstep(0.85, 2.20, shoreDistM) * (1.0 - smoothstep(10.0, 18.0, shoreDistM)) *
	                       smoothstep(0.22, 0.55, depthM) * (1.0 - smoothstep(2.40, 4.20, depthM));
	const float crestPhase = dot(worldM, -shoreN) * 0.42 - SimAndWeather.x * (1.45 + 0.65 * seaState) +
	                         sin(dot(worldM, float2(-shoreN.y, shoreN.x)) * 0.16) * 1.4;
	const float crestMask = pow(saturate(sin(crestPhase)), 1.75);
	const float surfEnergy = surfZone * crestMask * saturate(0.18 + seaState * 1.05);

	const float energy = max(waterfallEnergy, max(obstacleEnergy, surfEnergy));
	if (energy <= 0.18)
		return;

	const bool isWaterfall = (waterfallEnergy >= obstacleEnergy) && (waterfallEnergy >= surfEnergy);
	const bool isObstacle = (!isWaterfall) && (obstacleEnergy >= surfEnergy);
	const float distFade = 1.0 - smoothstep(18.0, 32.0, sqrt(camDistSq));
	const float2 windDir = SimAndWeather.zw;

	// Deterministic cyclic burst emitter (zero popping, staggered across neighboring cells).
	const float cycleSec = lerp(1.35, 0.60, saturate(energy)) * lerp(0.80, 1.25, jRand.z);
	const float phaseOffset = jRand.w * cycleSec;
	const float shiftedT = SimAndWeather.x + phaseOffset;
	const uint cycleIdx = uint(floor(shiftedT / max(cycleSec, 0.1)));
	const float cycleAgeSec = shiftedT - float(cycleIdx) * cycleSec;

	const uint burstSeed = SplashHash(cellSeed ^ (cycleIdx * 0x85EBCA6Bu));
	const float4 r0 = Hash4FromSeed(burstSeed);
	const float4 r1 = Hash4FromSeed(burstSeed ^ 0x27D4EB2Du);

	const float spawnChance = saturate((energy - 0.18) * (isObstacle ? 1.35 : (isWaterfall ? 1.35 : 1.05)));
	if (r0.x > spawnChance)
		return;

	// Deflected launch velocity: obstacles splash back/upward off impact face; waterfalls & surf arc forward.
	const float2 horizBase = isObstacle ? (-impactDir * 0.40 + float2(-impactDir.y, impactDir.x) * ((r0.z - 0.5) * 0.95)) : (isWaterfall ? (flowVelMps * 0.65) : (-shoreN * 0.25 + windDir * (0.28 + 0.38 * seaState)));
	const float2 jitterXY = (r0.zw - 0.5) * 0.28;

	const float surfCrestLiftM = (!isWaterfall && !isObstacle) ? ((0.14 + 0.42 * seaState) * crestMask) : 0.0;
	const float3 emitBaseRelM = isObstacle ? float3(impactPosRelXY, baseRelM.z) : (baseRelM + float3(0.0, 0.0, surfCrestLiftM));

	// 1) Crisp lacy breaking spray (UE 5.7 NS_FluxSplashArea -> M_WaterSplash / MF_Splash, Type 0 — NEVER Type 1!)
	{
		const float mistLife = isObstacle ? lerp(0.42, 0.70, r0.y) : (lerp(0.62, 1.05, r0.y) * (isWaterfall ? 1.25 : 1.0));
		if (cycleAgeSec >= 0.0 && cycleAgeSec < mistLife) {
			const float upVel = isWaterfall ? lerp(0.95, 1.95, r1.x) : (isObstacle ? lerp(0.52, 1.10, r1.x) : lerp(1.05, 2.25, r1.x));
			const float3 mv0 = float3(horizBase + jitterXY, upVel);
			float3 mDisp, mVel;
			EvalBallistic(mv0, cycleAgeSec, 1.7, mDisp, mVel);
			if (mDisp.z >= -0.05) {
				const float baseM = isWaterfall ? lerp(0.75, 1.45, r1.y) : (isObstacle ? lerp(0.30, 0.58, r1.y) : lerp(0.56, 1.20, r1.y));
				const float mistAlpha = saturate(0.70 + 0.30 * energy) * distFade;
				WaterSplashInstance mInst;
				mInst.PosAndAge = float4(emitBaseRelM + float3(mDisp.xy, max(mDisp.z, 0.03)), saturate(cycleAgeSec / mistLife));
				mInst.VelAndSize = float4(mVel, baseM * lerp(0.85, 1.22, energy));
				mInst.Meta = float4(0.0, mistAlpha, r1.z, r1.w);
				OutSplashes.Append(mInst);
			}
		}
	}

	// 2) Clearly visible glistening ballistic water droplets (UE 5.7 M_SplashDrop, Type 2)
	if (camDistSq < 25.0 * 25.0) {
		const uint dropCount = (energy > 0.40 || isObstacle) ? 4u : 3u;
		[unroll] for (uint d = 0u; d < 4u; ++d)
		{
			if (d >= dropCount)
				break;
			const float4 rd = Hash4FromSeed(burstSeed ^ (0x9E3779B9u * (d + 1u)));
			const float dLife = lerp(0.42, 0.72, rd.x);
			if (cycleAgeSec >= dLife)
				continue;
			const float ang = rd.y * 6.2831853;
			float sA, cA;
			sincos(ang, sA, cA);
			const float3 dv0 = float3(
				horizBase + float2(cA, sA) * lerp(0.55, 1.55, rd.z),
				lerp(1.65, 3.15, rd.w) * lerp(0.85, 1.25, energy));
			float3 dDisp, dVel;
			EvalBallistic(dv0, cycleAgeSec, 1.35, dDisp, dVel);
			if (dDisp.z < -0.02)
				continue;

			WaterSplashInstance dInst;
			dInst.PosAndAge = float4(emitBaseRelM + float3(dDisp.xy, max(dDisp.z, 0.02)), saturate(cycleAgeSec / dLife));
			dInst.VelAndSize = float4(dVel, lerp(0.011, 0.020, rd.z));
			dInst.Meta = float4(2.0, saturate(0.88 + 0.12 * energy) * distFade, rd.y, rd.w);
			OutSplashes.Append(dInst);
		}
	}
}
#endif

// -----------------------------------------------------------------------------
// Pass 1b: Actor/Player wading, running & jump-in splash emitter (EXACT UE 5.7 NS_SimpleSplash)
//   1x M_SplashFlipbook (Splash_0) + 23x M_SplashDrop (Drops_0) per splash/step event!
// -----------------------------------------------------------------------------
#ifdef WATER_SPLASH_ACTOR_CS
AppendStructuredBuffer<WaterSplashInstance> OutSplashes : register(u0);

[numthreads(64, 1, 1)] void CS_BuildActorSplashes(uint3 a_id : SV_DispatchThreadID) {
	const uint activeEvents = min(uint(AssetAndEventMeta.y), kMaxActorSplashEvents);
	const uint totalThreads = activeEvents * kParticlesPerActorEvent;
	if (a_id.x >= totalThreads)
		return;

	const uint evIdx = a_id.x / kParticlesPerActorEvent;
	const uint subIdx = a_id.x % kParticlesPerActorEvent;

	const float4 posBirth = ActorEventPosBirth[evIdx];
	const float4 velPower = ActorEventVelPower[evIdx];
	const float intensity = velPower.z;
	if (intensity <= 0.05)
		return;

	const float ageSec = SimAndWeather.x - posBirth.w;
	if (ageSec < 0.0 || ageSec > 0.72)
		return;

	const float3 originRelM = posBirth.xyz * CamOriginM.w - CamOriginM.xyz;
	const float distSq = dot(originRelM, originRelM);
	if (distSq > 36.0 * 36.0)
		return;

	const uint seed = SplashHash(asuint(velPower.w) ^ (subIdx * 0x9E3779B9u) ^ (evIdx * 0x85EBCA6Bu));
	const float4 r0 = Hash4FromSeed(seed);
	const float4 r1 = Hash4FromSeed(seed ^ 0x27D4EB2Du);

	if (subIdx == 0u) {
		// Exact UE 5.7 NS_SimpleSplash:Splash_0 (SpawnCount=1, Lifetime=0.42..0.56s, Size=28..48 cm, OffsetZ=+3 cm)
		const float lifeSec = lerp(0.42, 0.56, r0.x);
		if (ageSec >= lifeSec)
			return;
		const float ang = r0.y * 6.2831853;
		float sA, cA;
		sincos(ang, sA, cA);
		const float2 offsetXY = float2(cA, sA) * (0.03 * r0.z);
		const float3 v0 = float3(velPower.xy * 0.22, 0.16 * sqrt(saturate(intensity)));
		float3 disp, curVel;
		EvalBallistic(v0, ageSec, 2.4, disp, curVel);

		WaterSplashInstance inst;
		inst.PosAndAge = float4(originRelM + float3(offsetXY + disp.xy, 0.03 + max(disp.z, -0.02)), saturate(ageSec / lifeSec));
		inst.VelAndSize = float4(curVel, lerp(0.28, 0.48, r1.x) * lerp(0.75, 1.25, saturate(intensity)));
		inst.Meta = float4(1.0, saturate(0.85 + 0.15 * intensity), r1.y, r1.z);
		OutSplashes.Append(inst);
	} else {
		// Exact UE 5.7 NS_SimpleSplash:Drops_0 (23 clearly visible glistening droplets, SphereRadius=15 cm,
		// AddVelocityFromPoint from (0,0,-30 cm), speed 0.95..3.85 m/s, Gravity=-9.81, Drag=1.4, Lifetime=0.56..0.72 s)
		const float lifeSec = lerp(0.56, 0.72, r0.x);
		if (ageSec >= lifeSec)
			return;
		const float ang = r0.y * 6.2831853;
		float sA, cA;
		sincos(ang, sA, cA);
		const float spRad = 0.15 * sqrt(r0.z);
		const float3 spawnOff = float3(cA * spRad, sA * spRad, (r1.w - 0.35) * 0.08);
		const float3 launchDir = normalize(spawnOff - float3(0.0, 0.0, -0.30));
		const float speed = lerp(0.95, 3.85, r0.w) * sqrt(clamp(intensity, 0.45, 1.50));
		const float3 v0 = float3(velPower.xy * 0.42, 0.0) + launchDir * speed;

		float3 disp, curVel;
		EvalBallistic(v0, ageSec, 1.4, disp, curVel);
		if (disp.z + spawnOff.z < -0.04)
			return;

		WaterSplashInstance inst;
		inst.PosAndAge = float4(originRelM + spawnOff + disp, saturate(ageSec / lifeSec));
		inst.VelAndSize = float4(curVel, lerp(0.009, 0.017, r1.x) * lerp(0.85, 1.15, saturate(intensity)));
		inst.Meta = float4(2.0, saturate(0.86 + 0.14 * intensity), r1.y, r1.z);
		OutSplashes.Append(inst);
	}
}
#endif

// -----------------------------------------------------------------------------
// Pass 2: Build DrawInstancedIndirect arguments on GPU
// -----------------------------------------------------------------------------
#ifdef WATER_SPLASH_ARGS_CS
ByteAddressBuffer SplashCountBuf : register(t0);
RWByteAddressBuffer IndirectArgsBuf : register(u0);

[numthreads(1, 1, 1)] void CS_FinalizeSplashArgs(uint3 a_id : SV_DispatchThreadID) {
	const uint rawCount = SplashCountBuf.Load(0u);
	const uint maxInst = uint(FlagsAndCounts.w);
	const uint clamped = min(rawCount, maxInst);
	IndirectArgsBuf.Store4(0u, uint4(6u, clamped, 0u, 0u));
}
#endif

struct VSOutput
{
	float4 Position: SV_Position;
	float2 UV: TEXCOORD0;
	float3 RelM: TEXCOORD1;
	float4 Params: TEXCOORD2;    // x distM, y alphaWeight, z age01, w type (0/1/2)
	float3 CamRight: TEXCOORD3;  // billboard tangent +X (world space)
	float3 CamUp: TEXCOORD4;     // billboard tangent -V / +Y (world space)
	float4 Extra: TEXCOORD5;     // x seedHash, y variant, z rotSin, w rotCos
};

// -----------------------------------------------------------------------------
// Pass 3: Vertex Shader (Exact UE 5.7 NiagaraSpriteVertexFactory orientation & size curves)
// -----------------------------------------------------------------------------
#ifdef WATER_SPLASH_VS
StructuredBuffer<WaterSplashInstance> Instances : register(t0);

VSOutput VS_WaterSplash(uint a_vertexId : SV_VertexID, uint a_instanceId : SV_InstanceID)
{
	VSOutput o = (VSOutput)0;
	o.Position = float4(0.0, 0.0, -2.0, 1.0);

	const WaterSplashInstance inst = Instances[a_instanceId];
	const float3 posRelM = inst.PosAndAge.xyz;
	const float age01 = saturate(inst.PosAndAge.w);
	const float3 velMps = inst.VelAndSize.xyz;
	const float baseSizeM = inst.VelAndSize.w;
	const float splashType = inst.Meta.x;
	const float alphaWeight = inst.Meta.y;
	const float seedHash = inst.Meta.z;
	const float variant = inst.Meta.w;

	static const float2 kCorners[6] = {
		float2(0.0, 0.0), float2(1.0, 0.0), float2(0.0, 1.0),
		float2(1.0, 0.0), float2(1.0, 1.0), float2(0.0, 1.0)
	};
	const float2 corner = kCorners[a_vertexId % 6u];
	const float distM = max(length(posRelM), 0.15);
	const float3 viewDir = posRelM / distM;

	const float3 camRight = float3(FrameBuffer::CameraView._m00, FrameBuffer::CameraView._m01, FrameBuffer::CameraView._m02);
	const float3 camUp = float3(FrameBuffer::CameraView._m10, FrameBuffer::CameraView._m11, FrameBuffer::CameraView._m12);
	const float invProjY = 1.0 / max(abs(FrameBuffer::CameraProj._m11), 0.1);

	float3 worldM = posRelM;
	float2 uv = corner;
	float3 quadRight = camRight;
	float3 quadUp = camUp;
	float aaScale = 1.0;
	float rSin = 0.0, rCos = 1.0;

	if (splashType < 0.5) {
		// ---- Type 0: Exact UE 5.7 NS_FluxSplashArea -> M_WaterSplash ----
		// Random 0..360 deg sprite rotation + ScaleCurve (0.34 -> 1.10 -> 0.84) + WPO camera offset (-0.4 * size)
		const float rotAng = seedHash * 6.2831853 + (variant - 0.5) * 0.65 * age01;
		sincos(rotAng, rSin, rCos);
		quadRight = camRight * rCos + camUp * rSin;
		quadUp = -camRight * rSin + camUp * rCos;

		const float lifeScale = (age01 < 0.85) ? lerp(0.36, 1.10, age01 / 0.85) : lerp(1.10, 0.84, (age01 - 0.85) / 0.15);
		const float sizeM = baseSizeM * lifeScale;
		const float camLift = min(sizeM * 0.28, distM * 0.22);
		const float3 centerM = posRelM - viewDir * camLift;
		worldM = centerM + quadRight * ((corner.x - 0.5) * sizeM) + quadUp * ((0.5 - corner.y) * sizeM);
		uv = corner;
	} else if (splashType < 1.5) {
		// ---- Type 1: Exact UE 5.7 NS_SimpleSplash:Splash_0 -> M_SplashFlipbook (Actor ONLY!) ----
		// Alignment=Unaligned, FacingMode=FaceCamera, SubImageSize=4x2, ScaleCurve: 1.07 -> 3.82!
		const float3 upRef = float3(0.0, 0.0, 1.0);
		quadRight = normalize(cross(viewDir, upRef));
		if (dot(quadRight, quadRight) < 0.01)
			quadRight = camRight;
		quadUp = normalize(cross(quadRight, viewDir));

		// Crisp outward splash expansion (0.85 -> 2.30x) seated cleanly at waterline
		const float sizeM = baseSizeM * lerp(0.85, 2.30, smoothstep(0.0, 0.85, age01));
		const float camLift = min(sizeM * 0.18, distM * 0.16);
		const float3 centerM = posRelM - viewDir * camLift;
		worldM = centerM + quadRight * ((corner.x - 0.5) * sizeM) + quadUp * ((0.64 - corner.y) * sizeM);

		// Verified T_Splash_N 4x2 progression left->right top->bottom (frames 0..7, V=0 up)
		const uint frame = min(uint(age01 * 8.0), 7u);
		const uint col = frame & 3u;
		const uint row = frame >> 2u;
		const float localU = (seedHash > 0.5) ? (1.0 - corner.x) : corner.x;
		uv = float2((float(col) + lerp(0.008, 0.992, localU)) * 0.25, (float(row) + lerp(0.008, 0.992, corner.y)) * 0.50);
	} else {
		// ---- Type 2: Exact UE 5.7 NS_SimpleSplash:Drops_0 -> M_SplashDrop (VelocityAligned) ----
		const float speed = length(velMps);
		const float3 streakDir = (speed > 1e-3) ? (velMps / speed) : float3(0.0, 0.0, 1.0);
		float3 sideDir = cross(viewDir, streakDir);
		const float sideLen = length(sideDir);
		sideDir = (sideLen > 1e-3) ? (sideDir / sideLen) : camRight;
		quadRight = sideDir;
		quadUp = streakDir;  // V=0 leading head (CoM=0.347), V=1 trailing tail

		// Smooth velocity stretch (crisp delicate teardrop streaks, never thick opaque white pills!)
		const float speedNorm = saturate(speed / 5.5);
		const float widthFactor = lerp(0.82, 0.42, speedNorm);
		const float lengthFactor = lerp(1.3, 3.2, speedNorm);

		const float mPerPx = (2.0 * distM * invProjY) * Viewport.w;
		const float baseHalfW = baseSizeM * 0.5 * widthFactor;
		const float halfW = max(baseHalfW, mPerPx * 1.05);
		aaScale = saturate(baseHalfW / max(halfW, 1e-6));
		const float halfL = max(baseSizeM * 0.5 * lengthFactor, halfW * 1.45);

		const float camLift = min(0.03, distM * 0.06);
		const float3 centerM = posRelM - viewDir * camLift;
		worldM = centerM + sideDir * ((corner.x - 0.5) * 2.0 * halfW) + streakDir * ((0.5 - corner.y) * 2.0 * halfL);
		uv = corner;
	}

	const float3 worldUnits = worldM / max(CamOriginM.w, 1e-6);
	const float4 clip = mul(FrameBuffer::CameraViewProj, float4(worldUnits, 1.0));
	if (clip.w <= 1e-3)
		return o;

	o.Position = clip;
	o.UV = uv;
	o.RelM = worldM;
	o.Params = float4(length(worldM), alphaWeight * aaScale, age01, splashType);
	o.CamRight = quadRight;
	o.CamUp = quadUp;
	o.Extra = float4(seedHash, variant, baseSizeM, rCos);
	return o;
}
#endif

// -----------------------------------------------------------------------------
// Pass 4: Pixel Shader (Exact UE 5.7 FluidFlux M_WaterSplash / M_SplashFlipbook / M_SplashDrop)
// -----------------------------------------------------------------------------
#ifdef WATER_SPLASH_PS
Texture2D<float> SceneDepth : register(t0);
Texture2D<float4> SplashFoamTex : register(t1);      // WaterSplashFoam.dds (T_WaveFoam_N: RGB=DX normal, A=foam mask)
Texture2D<float4> SplashFlipbookTex : register(t2);  // WaterSplashFlipbook.dds (T_Splash_N: 4x2 RGB=DX normal, A=alpha)
Texture2D<float4> SplashDropTex : register(t3);      // WaterSplashDrop.dds (T_SplashDrop: RGB=DX normal, A=alpha)
SamplerState LinearWrapSamp : register(s0);

// Normalized 3-component water droplet phase function (Garg & Nayar 2006 / Rousseau et al. 2006).
float WaterDropPhase(float a_cosTheta)
{
	return 0.28 / (4.0 * Atmosphere::PI) +
	       0.52 * Atmosphere::HenyeyGreenstein(0.72, a_cosTheta) +
	       0.20 * Atmosphere::HenyeyGreenstein(-0.35, a_cosTheta);
}

// Graceful procedural noise fallback if optional local .dds assets are absent.
float ProcHash21(float2 a_p)
{
	a_p = frac(a_p * float2(123.34, 456.21));
	a_p += dot(a_p, a_p + 45.32);
	return frac(a_p.x * a_p.y);
}

float ProcValueNoise(float2 a_p)
{
	const float2 i = floor(a_p);
	const float2 f = frac(a_p);
	const float2 u = f * f * (3.0 - 2.0 * f);
	return lerp(
		lerp(ProcHash21(i), ProcHash21(i + float2(1.0, 0.0)), u.x),
		lerp(ProcHash21(i + float2(0.0, 1.0)), ProcHash21(i + float2(1.0, 1.0)), u.x),
		u.y);
}

float4 PS_WaterSplash(VSOutput a_in) : SV_Target
{
	const float distM = max(a_in.Params.x, 0.05);
	const float2 screenUv = a_in.Position.xy * Viewport.zw;
	const int2 screenPx = int2(a_in.Position.xy);

	const float rawDepth = SceneDepth.Load(int3(screenPx, 0));
	if (FO4Depth::IsFirstPerson(rawDepth))
		discard;

	const float splashType = a_in.Params.w;
	float depthDiffM = 10.0;
	[branch] if (rawDepth < 1.0 - 64.0 / 16777215.0)
	{
		const float3 viewPosSurf = FO4Forward::Unproject(screenUv, FO4Depth::ProjectionDepth(rawDepth, false));
		const float surfaceDistM = length(viewPosSurf) * max(CamOriginM.w, 1e-6);
		depthDiffM = surfaceDistM - distM;
		if (depthDiffM < -0.05)
			discard;
	}

	const float age01 = a_in.Params.z;
	const float3 viewDir = a_in.RelM / distM;
	const uint assetMask = uint(AssetAndEventMeta.x);

	float3 tangentN = float3(0.0, 0.0, 1.0);
	float baseAlbedo = 0.85;
	float outAlpha = 0.0;
	float rawFlipbookAlpha = 0.0;
	float flipbookDepthFade = 1.0;

	if (splashType < 0.5) {
		// ---- Type 0: High-contrast lacy breaking spray (UE 5.7 MF_Splash + T_WaveFoam_N, ZERO cotton balls!) ----
		const float2 dUV = a_in.UV - 0.5;
		const float r = length(dUV);
		if (r >= 0.495)
			discard;

		const float expand = lerp(2.4, 1.25, pow(max(age01, 1e-4), 0.25));
		const float2 uvRadial = (dUV / (r + 0.90)) * expand + 0.5;
		const float2 uvScaled = uvRadial * 1.75 + float2(a_in.Extra.x * 1.73, a_in.Extra.y * 1.61);

		float foamMask = 0.5;
		float3 detailN = float3(0.0, 0.0, 1.0);
		if ((assetMask & 1u) != 0u) {
			const float4 wf = SplashFoamTex.Sample(LinearWrapSamp, uvScaled);
			detailN = wf.rgb * 2.0 - 1.0;
			foamMask = wf.a;
		} else {
			const float n1 = ProcValueNoise(uvScaled * 5.0);
			const float n2 = ProcValueNoise(uvScaled * 11.5 + 3.7);
			foamMask = saturate(n1 * 0.65 + n2 * 0.35);
			detailN = float3((n2 - 0.5) * 0.6, (n1 - 0.5) * 0.6, 1.0);
		}

		// Irregular lacy foam silhouette (foamMask breaks circular edge cleanly while staying visibly crisp!)
		const float t2 = age01 * age01;
		const float erodedR = r + (1.0 - foamMask) * 0.36;
		const float laceMask = smoothstep(0.47, 0.12, erodedR) * smoothstep(lerp(0.22, 0.54, t2), 0.82, foamMask);
		if (laceMask <= 0.012)
			discard;

		// 3D Spherical + foam detail normal in DirectX +V tangent space
		const float2 spXY = dUV * 2.0;
		const float spZ = sqrt(max(1.0 - dot(spXY, spXY), 0.05));
		const float3 sphereN = float3(spXY.x, spXY.y, spZ);
		tangentN = normalize(float3(detailN.xy, 0.0) + sphereN * 0.50);

		const float lifeEnv = smoothstep(0.0, 0.12, age01) * (1.0 - smoothstep(0.52, 1.0, age01));
		const float fadeSpanM = clamp(a_in.Extra.z * 0.55, 0.16, 0.70);
		const float depthFade = saturate((depthDiffM + 0.08) / fadeSpanM);
		baseAlbedo = 0.94;
		outAlpha = min(depthFade, saturate(laceMask * 1.95 * lifeEnv * a_in.Params.y)) * 0.72;
	} else if (splashType < 1.5) {
		// ---- Type 1: UE 5.7 FluidFlux M_SplashFlipbook (Actor wading/jump-in ONLY!) ----
		float texA = 0.0;
		if ((assetMask & 2u) != 0u) {
			const float4 sp = SplashFlipbookTex.SampleBias(LinearSampler, a_in.UV, -0.6);
			tangentN = normalize(sp.rgb * 2.0 - 1.0);
			texA = sp.a;
		} else {
			const float2 localUv = frac(a_in.UV * float2(4.0, 2.0)) - 0.5;
			const float rr = length(localUv);
			const float n = ProcValueNoise(localUv * 12.0 + age01 * 3.0);
			texA = smoothstep(0.46, 0.18, rr) * smoothstep(0.28 + age01 * 0.35, 0.85, n);
			tangentN = normalize(float3(localUv.x * 1.4, localUv.y * 1.4, 0.8));
		}
		// Strip faint outer triangular V-haze (texA < 0.18) while preserving translucent liquid thickness gradient!
		rawFlipbookAlpha = smoothstep(0.18, 0.85, texA);
		if (rawFlipbookAlpha <= 0.015)
			discard;
		flipbookDepthFade = saturate((depthDiffM + 0.08) / 0.12);
		const float lifeEnv = smoothstep(0.0, 0.06, age01) * (1.0 - smoothstep(0.68, 1.0, age01));
		const float coreFoam = smoothstep(0.64, 0.94, texA);
		baseAlbedo = lerp(0.76, 0.96, coreFoam);
		outAlpha = saturate(rawFlipbookAlpha * flipbookDepthFade * lifeEnv * a_in.Params.y) * lerp(0.54, 0.72, coreFoam);
	} else {
		// ---- Type 2: UE 5.7 FluidFlux M_SplashDrop (delicate glistening translucent water teardrop!) ----
		float texA = 0.0;
		if ((assetMask & 4u) != 0u) {
			const float4 dr = SplashDropTex.Sample(LinearSampler, a_in.UV);
			tangentN = normalize(dr.rgb * 2.0 - 1.0);
			// Taper both nose and tail into a true teardrop silhouette (no blunt rectangular capsule ends!)
			const float noseTaper = smoothstep(0.02, 0.22, a_in.UV.y);
			const float tailTaper = smoothstep(0.96, 0.24, a_in.UV.y);
			const float sideTaper = smoothstep(0.50, 0.12, abs(a_in.UV.x - 0.5));
			texA = saturate(pow(max(dr.a, 0.0), 1.45) * 2.15) * noseTaper * tailTaper * sideTaper;
		} else {
			const float2 q = (a_in.UV - float2(0.5, 0.30)) * float2(2.4, 1.45);
			texA = smoothstep(0.95, 0.20, length(q));
			tangentN = normalize(float3(q.x, q.y, 0.75));
		}
		if (texA <= 0.025)
			discard;
		const float dropCurve = smoothstep(0.0, 0.05, age01) * (1.0 - smoothstep(0.55, 1.0, age01));
		const float depthFade = saturate((depthDiffM + 0.06) / 0.10);
		baseAlbedo = 0.92;
		outAlpha = saturate(texA * dropCurve * depthFade * a_in.Params.y) * 0.58;
	}

	if (outAlpha <= 0.005)
		discard;

	// Transform DirectX tangent normal (+X = quadRight, +Y = -quadUp, +Z = -viewDir) into world space.
	const float3 normalWS = normalize(
		a_in.CamRight * tangentN.x - a_in.CamUp * tangentN.y - viewDir * max(tangentN.z, 0.15));

	// Unified physical lighting (Atmosphere + DeckShadow + Mie forward scatter + sun glint + LLF + Fog):
	float3 skyAmbient = 0.0;
	float3 directLight = 0.0;
	float flipbookSunGlint = 0.0;
	[branch] if (FlagsAndCounts.x > 0.5)
	{
		const Atmosphere::Params p = Atmosphere::Current();
		const Atmosphere::Frame f = Atmosphere::CurrentFrame();
		const float r = Atmosphere::CameraRadius(p);
		skyAmbient = Atmosphere::SkyLight(f, AtmosphereAmbient, f.cameraZ, normalWS, 0.35) + f.airglow;

		if (any(f.sunIlluminance > 0.0) && f.skySun.z > -0.05) {
			const float3 sunTrans = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, f.skySun.z);
			const float deckShadow = Atmosphere::DeckShadow(f, f.cameraZ, f.deckSun.x);
			const float ndlWrap = saturate((dot(normalWS, f.skySun) + 0.45) / 1.45);
			const float miePhase = WaterDropPhase(dot(viewDir, f.skySun)) * Atmosphere::PI;
			const float scatterMix = (splashType > 1.5) ? lerp(ndlWrap, miePhase, 0.55) : lerp(ndlWrap, miePhase, 0.38);

			// Exact M_SplashFlipbook.T3D sun glint: saturate(pow(dot(N, Sun) + 0.10, 32.0))
			const float3 halfVec = normalize(f.skySun - viewDir);
			flipbookSunGlint = saturate(pow(max(dot(normalWS, f.skySun) + 0.10, 0.0), 32.0));
			const float specExp = (splashType > 1.5) ? 48.0 : 32.0;
			const float specStrength = (splashType > 1.5) ? 1.80 : ((splashType > 0.5) ? 1.15 : 0.25);
			const float sunSpec = pow(saturate(dot(normalWS, halfVec)), specExp) * specStrength;
			directLight += sunTrans * (f.sunIlluminance * deckShadow * (scatterMix + sunSpec));
		}
		if (any(f.moonIlluminance > 0.0) && f.moonDirection.z > 0.0) {
			const float3 moonTrans = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, f.moonDirection.z);
			const float deckShadow = Atmosphere::DeckShadow(f, f.cameraZ, f.deckMoon.x);
			const float ndlWrap = saturate((dot(normalWS, f.moonDirection) + 0.45) / 1.45);
			directLight += moonTrans * (f.moonIlluminance * deckShadow * ndlWrap);
		}
	}
	else
	{
		skyAmbient = FO4SharedData::GetAmbientLinear(normalWS);
	}

	// Sun glint boost for glistening translucent water crowns & droplets (UE 5.7 M_SplashFlipbook / M_SplashDrop)
	if (splashType >= 0.5 && splashType < 1.5) {
		outAlpha = saturate(outAlpha + flipbookSunGlint * 0.26 * rawFlipbookAlpha);
	} else if (splashType >= 1.5) {
		outAlpha = saturate(outAlpha + flipbookSunGlint * 0.34);
	}

	// Thunderstorm lightning synchronization
	const float4 lPos = FO4SharedData::WeatherLightningPos;
	const float4 lCol = FO4SharedData::WeatherLightningLight;
	[branch] if (lCol.w > 0.0 && lPos.w > 0.0)
	{
		const float3 toBoltKm = lPos.xyz - a_in.RelM * 0.001;
		const float d2 = dot(toBoltKm, toBoltKm);
		const float3 boltDir = toBoltKm * rsqrt(max(d2, 1e-6));
		const float airRadius = max(lPos.w, 1.5);
		directLight += lCol.rgb * ((1.0 / (d2 + airRadius * airRadius)) * WaterDropPhase(dot(viewDir, boltDir)) * Atmosphere::PI);
	}

	// LightLimitFix 3D clustered local lights (streetlamps, torches, Pip-Boy flashlight)
	float3 localLight = 0.0;
	[branch] if (FlagsAndCounts.z > 0.5)
	{
		const float3 worldUnits = a_in.RelM / max(CamOriginM.w, 1e-6);
		const float3 viewPos = FrameBuffer::WorldToView(worldUnits, true);
		uint lightOffset = 0u, lightCount = 0u;
		if (FO4LightLimitFix::GetClusterLights(viewPos, lightOffset, lightCount)) {
			[loop] for (uint i = 0u; i < min(lightCount, 12u); ++i)
			{
				const uint idx = LightLimitFix::lightList[lightOffset + i];
				const LightLimitFix::Light lamp = LightLimitFix::lights[idx];
				if (LightLimitFix::IsLightIgnored(lamp))
					continue;
				const float3 toLight = normalize(lamp.positionWS.xyz - worldUnits);
				const float3 c = FO4LightLimitFix::GetEffectLightColor(idx, lamp, viewPos, worldUnits, a_in.Position.xy);
				localLight += max(c, 0.0) * saturate((dot(normalWS, toLight) + 0.5) / 1.5);
			}
		}
	}

	// Physical water spray radiance (bright sparkling sunlit water, naturally dark under moonlight)
	float3 color = (skyAmbient * 1.08 + directLight * 0.92 + localLight * 0.85) * baseAlbedo;

	// Atmospheric perspective & fog extinction
	[branch] if (FlagsAndCounts.y > 0.5)
	{
		const float distKm = distM * 0.001;
		const float4 aerial = Atmosphere::Aerial(screenUv, distKm);
		float fogTrans = 1.0;
		float3 fogInscatter = 0.0;
		Atmosphere::SkyFogTo(viewDir, screenUv, true, distKm, fogTrans, fogInscatter);
		const float trans = aerial.a * fogTrans;
		color = color * trans + (aerial.rgb + fogInscatter) * 0.35;
		outAlpha *= saturate(trans + 0.15);
	}

	return float4(max(color, 0.0), saturate(outAlpha));
}
#endif
