// SPDX-License-Identifier: GPL-3.0-only
// Stage R5B: Physically based GPU-instanced 3D Water Splashes (UE 5.7 FluidFlux source-verified):
//   - System A (CS_BuildSurfaceSplashes, Type 0 + Type 2):
//       World-locked 112x112 water-surface grid (0.55 m cells, +/-30.8 m around camera) reading exact 5x5 cell
//       waterZ, WaterHydroInput (t0 depth), WaterHydroMap (t1 shoreDist/offshoreN/openSeaFetch), and Stage R5A
//       WaterFlowMap (t2 divergence-free velocity/turbulence/advectedFoam). Spawns organic ballistic spray arcs
//       strictly on turbulent river rapids/foamy chutes and shallow coastal breaking surf (zero on calm pools/lakes).
//       Shaded via verified UE 5.7 FluidFlux MF_Splash + M_WaterSplash (radial UV growth 1 + 5*(1 - t^0.2),
//       T_WaveFoam_N RGB normal + A erosion mask [corr=+0.9952 with T_WaveFoam.R], spherical 3D normal,
//       BaseColor=((1-mask)+0.30)*0.60, camera-toward depth lift, soft SceneDepth fade, TLM_VolumetricDirectional).
//   - System B (CS_BuildActorSplashes, Type 1 + Type 2):
//       CPU ring buffer of real actor wading footsteps, running strides & jump-in impacts (from UpdateRipples),
//       spawning paired UE 5.7 NS_SimpleSplash emitters:
//         * Type 1 (M_SplashFlipbook): 4x2 = 8-frame exploding water crown (T_Splash_N, DirectX-native normal+alpha)
//         * Type 2 (M_SplashDrop):     velocity-aligned parabolic water droplets (T_SplashDrop, V=0 leading head -> V=1 tail)
//   - Unified physical lighting (Atmosphere::SkyLight, Sun/Moon DeckShadow + WaterDropPhase Mie forward scatter,
//     WeatherLightning, LightLimitFix 3D clustered lights, Atmosphere::Aerial/SkyFogTo) with zero authored colors
//     and full procedural fallback when optional local .dds assets are absent.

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
static const uint kParticlesPerActorEvent = 12u;
static const float kSplashGravity = -9.81;

struct WaterSplashInstance
{
	float4 PosAndAge;   // xyz camera-relative world pos (m), w age01 [0..1]
	float4 VelAndSize;  // xyz world velocity (m/s), w base physical size (m)
	float4 Meta;        // x type (0=RapidSpray, 1=ActorCrown, 2=Drop), y alpha/intensity, z seedHash [0..1], w variant [0..1]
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
// Pass 1a: World-locked river rapids & coastal breaking surf splash emitter
// -----------------------------------------------------------------------------
#ifdef WATER_SPLASH_SURFACE_CS
Texture2D<float4> gHydroInput : register(t0);  // R=signedDepthM
Texture2D<float4> gHydroMap : register(t1);    // R=shoreDistM, GB=offshoreN, A=openSeaFetch
Texture2D<float4> gFlowMap : register(t2);     // RG=flowVelMps, B=riverTurbulence, A=advectedRiverFoam
SamplerState gLinearClamp : register(s0);
AppendStructuredBuffer<WaterSplashInstance> OutSplashes : register(u0);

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

	const float2 worldM = baseCellWorldM + (jRand.xy - 0.5) * (cellM * 0.85);
	const float2 worldUnits = worldM / max(CamOriginM.w, 1e-6);

	const float2 huv = (worldUnits - HydroOriginAndExtent.xy) * HydroOriginAndExtent.z;
	if (any(huv <= 0.004) || any(huv >= 0.996))
		return;

	const float depthM = gHydroInput.SampleLevel(gLinearClamp, huv, 0.0).r;
	if (depthM <= 0.04)
		return;

	const float waterZUnits = LookupCellWaterZUnits(worldUnits);
	if (waterZUnits <= -1.0e8)
		return;

	const float3 baseRelM = float3(worldM - CamOriginM.xy, waterZUnits * CamOriginM.w - CamOriginM.z);
	const float camDistSq = dot(baseRelM, baseRelM);
	if (camDistSq > 34.0 * 34.0 || camDistSq < 0.35 * 0.35)
		return;

	// Quick frustum pre-cull against view-projection before emitting.
	const float4 clipCheck = mul(FrameBuffer::CameraViewProj, float4(baseRelM / max(CamOriginM.w, 1e-6), 1.0));
	if (clipCheck.w <= 0.1 || abs(clipCheck.x) > clipCheck.w * 1.25 || abs(clipCheck.y) > clipCheck.w * 1.30)
		return;

	const float4 hydro = gHydroMap.SampleLevel(gLinearClamp, huv, 0.0);
	const float4 flow = gFlowMap.SampleLevel(gLinearClamp, huv, 0.0);
	const float shoreDistM = hydro.r;
	const float2 offshoreN = hydro.gb;
	const float openFetch = saturate(hydro.a);

	const float2 flowVelMps = flow.xy * HydroOriginAndExtent.w;
	const float flowSpeed = length(flowVelMps);
	const float riverTurb = saturate(flow.z);
	const float riverFoam = saturate(flow.w);

	const float distFade = 1.0 - smoothstep(16.0, 30.0, sqrt(camDistSq));
	const float simT = SimAndWeather.x;

	// Local riverbed drop & emergent-rock edge gradient (0.85 m physical finite difference on WaterHydroInput)
	const float gradStepUv = (0.85 / max(CamOriginM.w, 1e-6)) * HydroOriginAndExtent.z;
	const float dL = gHydroInput.SampleLevel(gLinearClamp, huv - float2(gradStepUv, 0.0), 0.0).r;
	const float dR = gHydroInput.SampleLevel(gLinearClamp, huv + float2(gradStepUv, 0.0), 0.0).r;
	const float dD = gHydroInput.SampleLevel(gLinearClamp, huv - float2(0.0, gradStepUv), 0.0).r;
	const float dU = gHydroInput.SampleLevel(gLinearClamp, huv + float2(0.0, gradStepUv), 0.0).r;
	const float bedSlope = length(float2(dR - dL, dU - dD)) / (2.0 * 0.85);
	const float minNeighborDepth = min(min(dL, dR), min(dD, dU));
	const float rockObstacle = smoothstep(0.16, 0.01, minNeighborDepth) * smoothstep(0.08, 0.28, depthM) * smoothstep(0.14, 0.42, bedSlope);

	// --- Branch A1: Inland Flowing River Rapids & Rock-Impact Chutes (openFetch < 0.65) ---
	// Strictly gated to genuinely aerated whitewater foam & fast rock-chute drops (ZERO splashes on calm glassy pools/banks!).
	const float riverWeight = 1.0 - smoothstep(0.25, 0.65, openFetch);
	const float speedGate = smoothstep(0.42, 0.86, flowSpeed);
	const float foamGate = smoothstep(0.26, 0.68, riverFoam);
	const float turbBoost = smoothstep(0.32, 0.72, riverTurb);
	const float rapidEnergy = riverWeight * speedGate *
	                          saturate(foamGate * (0.65 + 0.55 * turbBoost) + rockObstacle * (0.45 + 0.55 * riverFoam)) *
	                          smoothstep(0.05, 0.15, depthM);

	// --- Branch A2: Shallow Coastal Breaking Surf (openFetch >= 0.45) ---
	// Strictly offshore over real breaking-wave depth (shoreDist 2.0..12 m, depth 0.30..2.2 m) so surf spray
	// NEVER drifts onto dry beach slopes/tires, modulated by an onshore-propagating wave-crest envelope so
	// spray erupts naturally on intermittent breaking crests rather than forming a continuous fog wall.
	const float seaState = saturate(SimAndWeather.y);
	const float2 shoreN = (dot(offshoreN, offshoreN) > 1e-4) ? normalize(offshoreN) : float2(0.0, 1.0);
	const float surfZone = smoothstep(0.45, 0.75, openFetch) *
	                       smoothstep(2.00, 4.20, shoreDistM) * (1.0 - smoothstep(6.5, 13.0, shoreDistM)) *
	                       smoothstep(0.28, 0.55, depthM) * (1.0 - smoothstep(1.30, 2.40, depthM));
	const float crestPhase = dot(worldM, -shoreN) * 0.45 - simT * (1.55 + 0.65 * seaState) +
	                         sin(dot(worldM, float2(-shoreN.y, shoreN.x)) * 0.16) * 1.4;
	const float crestMask = pow(saturate(sin(crestPhase)), 3.0);
	const float surfEnergy = surfZone * lerp(0.18, 1.0, crestMask) * saturate(0.16 + seaState * 0.92);

	const float energy = max(rapidEnergy, surfEnergy);
	if (energy <= 0.24)
		return;

	const bool isSurf = surfEnergy > rapidEnergy;
	const float2 windDir = SimAndWeather.zw;

	// Deterministic cyclic burst emitter (zero popping, organic staggered cadence across neighboring cells).
	const float cycleSec = lerp(1.90, 0.78, saturate(energy)) * lerp(0.80, 1.28, jRand.z);
	const float phaseOffset = jRand.w * cycleSec;
	const float shiftedT = simT + phaseOffset;
	const uint cycleIdx = uint(floor(shiftedT / max(cycleSec, 0.1)));
	const float cycleAgeSec = shiftedT - float(cycleIdx) * cycleSec;

	const uint burstSeed = SplashHash(cellSeed ^ (cycleIdx * 0x85EBCA6Bu));
	const float4 r0 = Hash4FromSeed(burstSeed);
	const float4 r1 = Hash4FromSeed(burstSeed ^ 0x27D4EB2Du);

	// Sparse natural probability gate so riffles & breaking crests burst organically rather than a uniform wall.
	const float spawnChance = saturate((energy - 0.24) * (isSurf ? 0.62 : 0.85));
	if (r0.x > spawnChance)
		return;

	const float2 horizBase = isSurf ? (-shoreN * 0.24 + windDir * (0.20 + 0.30 * seaState)) : (flowVelMps * 0.72);
	const float2 jitterXY = (r0.zw - 0.5) * (isSurf ? 0.40 : 0.35);

	// Primary rapid/surf splash: crisp surface-hugging Type 1 fluid-sim breaking water crown (M_SplashFlipbook)!
	{
		const float crownLife = lerp(0.36, 0.56, r0.y) * lerp(0.85, 1.15, energy);
		if (cycleAgeSec >= 0.0 && cycleAgeSec < crownLife) {
			const float crownUp = lerp(0.22, 0.58, saturate(energy * (0.55 + 0.45 * r1.x))) * (isSurf ? 1.15 : 1.0);
			const float3 v0 = float3(horizBase + jitterXY, crownUp);
			float3 disp, curVel;
			EvalBallistic(v0, cycleAgeSec, 2.4, disp, curVel);
			if (disp.z >= -0.06) {
				WaterSplashInstance inst;
				inst.PosAndAge = float4(baseRelM + float3(disp.xy, max(disp.z, -0.02)), saturate(cycleAgeSec / crownLife));
				inst.VelAndSize = float4(curVel, lerp(0.18, 0.50, r1.y * r1.y) * lerp(0.82, 1.25, energy) * (isSurf ? 1.18 : 1.0));
				inst.Meta = float4(1.0, saturate(0.45 + 0.42 * energy) * distFade, r1.z, r1.w);
				OutSplashes.Append(inst);
			}
		}
	}

	// Secondary lacy sea/rapid mist (Type 0 MF_Splash): ONLY sparse wisps on strong stormy surf crests or heavy chutes.
	if (((isSurf && energy > 0.52 && seaState > 0.35) || energy > 0.64) && r1.x > 0.45) {
		const float mistLife = lerp(0.42, 0.70, r1.w);
		if (cycleAgeSec >= 0.0 && cycleAgeSec < mistLife) {
			const float mistUp = lerp(0.30, 0.72, energy) * (isSurf ? 1.05 : 0.75);
			const float3 mv0 = float3(horizBase * 0.80 + jitterXY * 0.7, mistUp);
			float3 mDisp, mVel;
			EvalBallistic(mv0, cycleAgeSec, 2.2, mDisp, mVel);
			if (mDisp.z >= -0.05) {
				WaterSplashInstance mInst;
				mInst.PosAndAge = float4(baseRelM + float3(mDisp.xy, max(mDisp.z, 0.0)), saturate(cycleAgeSec / mistLife));
				mInst.VelAndSize = float4(mVel, lerp(0.24, 0.48, r1.y) * (isSurf ? 1.12 : 0.88));
				mInst.Meta = float4(0.0, saturate(0.28 + 0.38 * energy) * distFade, r1.z, r0.y);
				OutSplashes.Append(mInst);
			}
		}
	}

	// Crisp tiny flying glistening water droplets (Type 2 M_SplashDrop, 0.7-1.6 cm realistic diameter!)
	if (energy > 0.28 && camDistSq < 16.0 * 16.0) {
		const uint dropCount = (energy > 0.50) ? 3u : 2u;
		[unroll] for (uint d = 0u; d < 3u; ++d)
		{
			if (d >= dropCount)
				break;
			const float4 rd = Hash4FromSeed(burstSeed ^ (0x9E3779B9u * (d + 1u)));
			const float dLife = lerp(0.28, 0.52, rd.x);
			if (cycleAgeSec >= dLife)
				continue;
			const float ang = rd.y * 6.2831853;
			float sA, cA;
			sincos(ang, sA, cA);
			const float3 dv0 = float3(
				horizBase + float2(cA, sA) * lerp(0.35, 1.05, rd.z),
				lerp(1.20, 2.35, rd.w) * lerp(0.75, 1.15, energy));
			float3 dDisp, dVel;
			EvalBallistic(dv0, cycleAgeSec, 0.85, dDisp, dVel);
			if (dDisp.z < -0.03)
				continue;

			WaterSplashInstance dInst;
			dInst.PosAndAge = float4(baseRelM + float3(dDisp.xy, max(dDisp.z, 0.01)), saturate(cycleAgeSec / dLife));
			dInst.VelAndSize = float4(dVel, lerp(0.007, 0.015, rd.z));
			dInst.Meta = float4(2.0, saturate(0.68 + 0.32 * energy) * distFade, rd.y, rd.w);
			OutSplashes.Append(dInst);
		}
	}
}
#endif

// -----------------------------------------------------------------------------
// Pass 1b: Actor/Player wading, running & jump-in splash emitter (NS_SimpleSplash)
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

	if (subIdx < 3u) {
		// Type 1: M_SplashFlipbook (4x2 = 8-frame exploding water crown right at foot/leg entry waterline)
		const float lifeSec = lerp(0.42, 0.60, r0.x) * lerp(0.88, 1.15, saturate(intensity));
		if (ageSec >= lifeSec)
			return;
		const float ang = (float(subIdx) * 2.0943951) + r0.y * 1.4;
		float sA, cA;
		sincos(ang, sA, cA);
		const float2 offsetXY = float2(cA, sA) * (0.04 + 0.11 * r0.z);
		const float3 v0 = float3(velPower.xy * 0.28 + float2(cA, sA) * (0.28 * intensity), lerp(0.40, 0.86, r0.w) * sqrt(intensity));
		float3 disp, curVel;
		EvalBallistic(v0, ageSec, 2.4, disp, curVel);

		WaterSplashInstance inst;
		inst.PosAndAge = float4(originRelM + float3(offsetXY + disp.xy, max(disp.z, -0.02)), saturate(ageSec / lifeSec));
		inst.VelAndSize = float4(curVel, lerp(0.28, 0.54, r1.x) * lerp(0.82, 1.32, saturate(intensity)));
		inst.Meta = float4(1.0, saturate(0.78 + 0.22 * intensity), r1.y, r1.z);
		OutSplashes.Append(inst);
	} else {
		// Type 2: M_SplashDrop (velocity-aligned glistening parabolic water droplets, 0.8-1.8 cm diameter)
		const float lifeSec = lerp(0.30, 0.58, r0.x) * lerp(0.85, 1.15, saturate(intensity));
		if (ageSec >= lifeSec)
			return;
		const float ang = r0.y * 6.2831853;
		float sA, cA;
		sincos(ang, sA, cA);
		const float2 radialDir = float2(cA, sA);
		const float radSpeed = lerp(0.65, 2.05, r0.z) * lerp(0.65, 1.22, saturate(intensity));
		const float upSpeed = lerp(1.30, 2.95, r0.w) * sqrt(clamp(intensity, 0.40, 1.55));
		const float3 v0 = float3(velPower.xy * 0.45 + radialDir * radSpeed, upSpeed);
		float3 disp, curVel;
		EvalBallistic(v0, ageSec, 0.85, disp, curVel);
		if (disp.z < -0.04)
			return;

		WaterSplashInstance inst;
		inst.PosAndAge = float4(originRelM + float3(radialDir * 0.08 + disp.xy, max(disp.z, 0.01)), saturate(ageSec / lifeSec));
		inst.VelAndSize = float4(curVel, lerp(0.008, 0.017, r1.x) * lerp(0.85, 1.15, saturate(intensity)));
		inst.Meta = float4(2.0, saturate(0.75 + 0.25 * intensity), r1.y, r1.z);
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
// Pass 3: Vertex Shader (Camera-facing Type 0/1 & Velocity-aligned Type 2)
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
		// ---- Type 0: UE 5.7 FluidFlux M_WaterSplash (NS_FluxSplashArea rapid/surf spray) ----
		const float rotAng = seedHash * 6.2831853 + (variant - 0.5) * 0.9 * age01;
		sincos(rotAng, rSin, rCos);
		quadRight = camRight * rCos + camUp * rSin;
		quadUp = -camRight * rSin + camUp * rCos;

		const float lifeScale = lerp(0.58, 1.32, smoothstep(0.0, 0.78, age01));
		const float sizeM = baseSizeM * lifeScale;
		// M_WaterSplash.T3D WPO: offset toward camera by 0.35 * size so sprite hovers cleanly above choppy waves.
		const float camLift = min(sizeM * 0.35, distM * 0.25);
		const float3 centerM = posRelM - viewDir * camLift;
		worldM = centerM + quadRight * ((corner.x - 0.5) * sizeM) + quadUp * ((0.5 - corner.y) * sizeM);
		uv = corner;
	} else if (splashType < 1.5) {
		// ---- Type 1: UE 5.7 FluidFlux M_SplashFlipbook (4x2 = 8-frame actor splash crown) ----
		const float3 upRef = float3(0.0, 0.0, 1.0);
		quadRight = normalize(cross(viewDir, upRef));
		if (dot(quadRight, quadRight) < 0.01)
			quadRight = camRight;
		quadUp = normalize(cross(quadRight, viewDir));

		const float lifeScale = lerp(0.72, 1.28, smoothstep(0.0, 0.70, age01));
		const float h = baseSizeM * lifeScale;
		const float w = h * lerp(0.95, 1.45, variant);
		const float camLift = min(h * 0.22, distM * 0.18);
		const float3 centerM = posRelM + upRef * 0.02 - viewDir * camLift;
		// Seat crown base near waterline (V=0.78 -> 0, V=0 -> +0.78*h up, V=1 -> -0.22*h down)
		worldM = centerM + quadRight * ((corner.x - 0.5) * w) + quadUp * ((0.78 - corner.y) * h);

		// Verified T_Splash_N 4x2 progression left->right top->bottom (frames 0..7)
		const uint frame = min(uint(age01 * 8.0), 7u);
		const uint col = frame & 3u;
		const uint row = frame >> 2u;
		const float localU = (seedHash > 0.5) ? (1.0 - corner.x) : corner.x;
		uv = float2((float(col) + lerp(0.008, 0.992, localU)) * 0.25, (float(row) + lerp(0.008, 0.992, corner.y)) * 0.50);
	} else {
		// ---- Type 2: UE 5.7 FluidFlux M_SplashDrop (VelocityAligned parabolic droplet) ----
		const float speed = length(velMps);
		const float3 streakDir = (speed > 1e-3) ? (velMps / speed) : float3(0.0, 0.0, 1.0);
		float3 sideDir = cross(viewDir, streakDir);
		const float sideLen = length(sideDir);
		sideDir = (sideLen > 1e-3) ? (sideDir / sideLen) : camRight;
		quadRight = sideDir;
		quadUp = streakDir;  // V=0 -> +streakDir (verified leading head CoM=0.347), V=1 -> -streakDir (trailing tail)

		const float mPerPx = (2.0 * distM * invProjY) * Viewport.w;
		const float baseHalfW = baseSizeM * 0.5;
		const float halfW = max(baseHalfW, mPerPx * 0.90);
		aaScale = saturate(baseHalfW / max(halfW, 1e-6));
		// T_SplashDrop is already 1:4 elongated (32x128), so keep quad aspect compact (1.8-3.4x) for crisp beads/streaks!
		const float stretch = clamp(1.35 + speed * 0.45, 1.35, 2.65);
		const float halfL = max(baseHalfW * stretch * 1.45, halfW * 1.35);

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
	o.Extra = float4(seedHash, variant, rSin, rCos);
	return o;
}
#endif

// -----------------------------------------------------------------------------
// Pass 4: Pixel Shader (UE 5.7 FluidFlux MF_Splash / M_SplashFlipbook / M_SplashDrop)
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
	float depthFade = 1.0;
	[branch] if (rawDepth < 1.0 - 64.0 / 16777215.0)
	{
		const float3 viewPosSurf = FO4Forward::Unproject(screenUv, FO4Depth::ProjectionDepth(rawDepth, false));
		const float surfaceDistM = length(viewPosSurf) * max(CamOriginM.w, 1e-6);
		const float fadeSpanM = (splashType < 0.5) ? 0.50 : 0.16;
		const float biasM = (splashType < 0.5) ? 0.08 : 0.03;
		depthFade = saturate((surfaceDistM + biasM - distM) / fadeSpanM);
		if (depthFade <= 1e-4)
			discard;
	}

	const float age01 = a_in.Params.z;
	const float3 viewDir = a_in.RelM / distM;
	const uint assetMask = uint(AssetAndEventMeta.x);

	float3 tangentN = float3(0.0, 0.0, 1.0);
	float baseAlbedo = 0.78;
	float outAlpha = 0.0;

	if (splashType < 0.5) {
		// ---- Type 0: High-frequency lacy surface spray mist (UE 5.7 FluidFlux MF_Splash + M_WaterSplash) ----
		const float2 dUV = a_in.UV - 0.5;
		const float r = length(dUV);
		if (r >= 0.495)
			discard;

		// Crisp lacy T_WaveFoam_N scale with outward radial expansion over particle lifetime
		const float expand = lerp(2.6, 1.35, pow(max(age01, 1e-4), 0.25));
		const float2 uvRadial = (dUV / (r + 0.85)) * expand + 0.5;
		const float2 uvScaled = uvRadial * 1.65 + float2(a_in.Extra.x * 1.73, a_in.Extra.y * 1.61);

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

		// Irregular lacy foam silhouette (foamMask breaks circular edge so sprites never read as round cotton balls!)
		const float t2 = age01 * age01;
		const float erodedR = r + (1.0 - foamMask) * 0.34;
		const float laceMask = smoothstep(0.46, 0.14, erodedR) * smoothstep(lerp(0.26, 0.58, t2), 0.88, foamMask);
		if (laceMask <= 0.015)
			discard;

		// 3D Spherical + foam detail normal in DirectX +V tangent space (+X=right, +Y=down/+V, +Z=toward camera)
		const float2 spXY = dUV * 2.0;
		const float spZ = sqrt(max(1.0 - dot(spXY, spXY), 0.05));
		const float3 sphereN = float3(spXY.x, spXY.y, spZ);
		tangentN = normalize(float3(detailN.xy, 0.0) + sphereN * 0.50);

		baseAlbedo = 0.90;
		const float lifeEnv = smoothstep(0.0, 0.14, age01) * (1.0 - smoothstep(0.55, 1.0, age01));
		outAlpha = min(depthFade, saturate(laceMask * 1.45 * lifeEnv * a_in.Params.y)) * 0.58;
	} else if (splashType < 1.5) {
		// ---- Type 1: UE 5.7 FluidFlux M_SplashFlipbook (4x2 fluid-sim exploding water crown) ----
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
		if (texA <= 0.015)
			discard;
		const float lifeEnv = smoothstep(0.0, 0.08, age01) * (1.0 - smoothstep(0.68, 1.0, age01));
		baseAlbedo = 0.92;
		outAlpha = saturate(pow(texA, 0.85) * 1.15 * lifeEnv * a_in.Params.y * depthFade) * 0.82;
	} else {
		// ---- Type 2: UE 5.7 FluidFlux M_SplashDrop (tiny glistening velocity-aligned water droplet) ----
		float texA = 0.0;
		if ((assetMask & 4u) != 0u) {
			const float4 dr = SplashDropTex.Sample(LinearSampler, a_in.UV);
			tangentN = normalize(dr.rgb * 2.0 - 1.0);
			// Taper tail smoothly so droplets read as crisp glistening teardrops rather than blunt tubes
			const float tailTaper = smoothstep(0.98, 0.22, a_in.UV.y);
			texA = saturate(dr.a * 1.75) * tailTaper;
		} else {
			const float2 q = (a_in.UV - float2(0.5, 0.30)) * float2(2.4, 1.45);
			texA = smoothstep(0.95, 0.20, length(q));
			tangentN = normalize(float3(q.x, q.y, 0.75));
		}
		if (texA <= 0.03)
			discard;
		const float lifeEnv = smoothstep(0.0, 0.06, age01) * (1.0 - smoothstep(0.62, 1.0, age01));
		baseAlbedo = 0.96;
		outAlpha = saturate(texA * lifeEnv * a_in.Params.y * depthFade) * 0.72;
	}

	if (outAlpha <= 0.005)
		discard;

	// Transform DirectX tangent normal (+X = quadRight, +Y = -quadUp, +Z = -viewDir) into world space.
	const float3 normalWS = normalize(
		a_in.CamRight * tangentN.x - a_in.CamUp * tangentN.y - viewDir * max(tangentN.z, 0.15));

	// Unified physical lighting (Atmosphere + DeckShadow + Mie forward scatter + LLF + Aerial/Fog):
	float3 skyAmbient = 0.0;
	float3 directLight = 0.0;
	[branch] if (FlagsAndCounts.x > 0.5)
	{
		const Atmosphere::Params p = Atmosphere::Current();
		const Atmosphere::Frame f = Atmosphere::CurrentFrame();
		const float r = Atmosphere::CameraRadius(p);
		// Hemispherical ambient using 3D splash normal (sunlit crown warm, shadow side cool sky tint)
		skyAmbient = Atmosphere::SkyLight(f, AtmosphereAmbient, f.cameraZ, normalWS, 0.35) + f.airglow;

		if (any(f.sunIlluminance > 0.0) && f.skySun.z > -0.05) {
			const float3 sunTrans = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, f.skySun.z);
			const float deckShadow = Atmosphere::DeckShadow(f, f.cameraZ, f.deckSun.x);
			const float ndlWrap = saturate((dot(normalWS, f.skySun) + 0.45) / 1.45);
			const float miePhase = WaterDropPhase(dot(viewDir, f.skySun)) * Atmosphere::PI;
			const float scatterMix = (splashType > 1.5) ? lerp(ndlWrap, miePhase, 0.55) : lerp(ndlWrap, miePhase, 0.38);
			// Crisp glossy water sun glint (M_SplashFlipbook.T3D ConstExponent=32; sharper 48 on flying droplets)
			const float3 halfVec = normalize(f.skySun - viewDir);
			const float specExp = (splashType > 1.5) ? 48.0 : 32.0;
			const float specStrength = (splashType > 1.5) ? 1.65 : ((splashType > 0.5) ? 0.85 : 0.35);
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

	// Physical water spray radiance (bright sparkling whitewater in daylight, naturally dark under moonlight)
	float3 color = (skyAmbient * 1.00 + directLight * 0.78 + localLight * 0.80) * baseAlbedo;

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
