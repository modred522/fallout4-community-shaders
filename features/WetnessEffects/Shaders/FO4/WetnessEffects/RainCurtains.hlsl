// Physically based distant wind-driven volumetric rain curtains (Stage B3 v2):
//   - Ported from UE 5.6 Easy Rain 5.6 (M_niagara_curtains + MF_WF_RainCurtains + MF_WF_MistLayers +
//     RainCurtains_1 Niagara emitter + T_Volume_Noise_Tiling_01..03_V + T_softCloud_01_Mask).
//   - Two nested forward-biased world-locked toroidal shells (Far 52..275 m drawn first, Mid 14..96 m drawn second)
//     with double-precision CPU-wrapped phases and integrated wind/fall scroll (zero swimming, popping or gust jumps).
//   - Pedestal-free multiplicative 3-layer 128^3 3D volume evaluation (R=Vol01 rain shafts, G=Vol02 silk vertical
//     streaks, B=Vol03 gust mist waves) with wind-slanted sampling, T_softCloud_01_Mask vignette, zenith fade
//     (M_niagara_curtains "Masks Z Vector"), soft SceneDepth fade, and fragment-level kRainOcclusion shelter culling.
//   - Unified physical lighting & Aerial/SkyFogTo haze evaluated per-vertex (~1,080 vertices instead of ~70M pixels)
//     while keeping 100% native 4K depth-softened edges (zero half-res haloing, ~5x faster GPU execution).

#include "FO4/Depth.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/ForwardPosition.hlsli"
#include "FO4/LinearSampler.hlsli"
#ifdef RAIN_CURTAIN_VS
#	include "FO4/Atmosphere/Fog.hlsli"
#endif

cbuffer RainCurtainsCB : register(b0)
{
	float4 FarShellPhase;  // xyz wrapped toroidal phase [0..1) far shell, w far boxXY (m)
	float4 MidShellPhase;  // xyz wrapped toroidal phase [0..1) mid shell, w mid boxXY (m)
	float4 ShellDims;      // x far boxZ (m), y mid boxZ (m), z far heightOffset (m), w mid heightOffset (m)
	float4 ShellCounts;    // x farCount, y totalCount, z camFwdXY.x, w camFwdXY.y
	float4 ShellBiases;    // x farFwdBias (m), y midFwdBias (m), z unitsToM (1/70), w rainIntensity [0..1]
	float4 WindAndSlant;   // xy clamped wind slant slope (windXY / fallSpeed), z windSpeedMps, w gustBreakup [0..1]
	float4 NoiseScroll;    // xy integrated 3D noise wind drift (m), z integrated fall scroll (m), w simTimeSec
	float4 CurtainParams;  // x opacityScale, y scaleMult, z densityScale, w speedScale
	float4 Viewport;       // xy main viewport (px), zw 1 / main viewport (px)
	float4 CamPosM;        // xyz camera world pos mod 10000 m (for 3D volume noise), w hasRainOcclusion (0/1)
	float4 OccRow0;        // RE::Precipitation::GetOcclusionMatrix() row 0
	float4 OccRow1;        // row 1
	float4 OccRow2;        // row 2
	float4 AtmoFlags;      // x hasAtmosphere (0/1), y hasAtmosphereFog (0/1), z unused, w unused
};

#if defined(RAIN_CURTAIN_VS) || defined(RAIN_CURTAIN_PS)
struct VSOutput
{
	float4 Position : SV_Position;
	float2 UV : TEXCOORD0;
	float3 RelM : TEXCOORD1;         // camera-relative world position (m)
	float4 Params : TEXCOORD2;       // x shellWeight * facingFade, y isFar (0/1), z varX, w varZ
	float3 FoggedColor : TEXCOORD3;  // physically lit & Aerial/SkyFogTo composited curtain radiance (linear HDR)
};
#endif

#ifdef RAIN_CURTAIN_VS
uint WangHash(uint a_x)
{
	a_x = (a_x ^ 61u) ^ (a_x >> 16u);
	a_x *= 9u;
	a_x = a_x ^ (a_x >> 4u);
	a_x *= 0x27d4eb2du;
	a_x = a_x ^ (a_x >> 15u);
	return a_x;
}

float3 Hash3(uint a_id)
{
	const uint h0 = WangHash(a_id * 3u + 17u);
	const uint h1 = WangHash(a_id * 3u + 19u);
	const uint h2 = WangHash(a_id * 3u + 23u);
	return float3(h0 >> 8u, h1 >> 8u, h2 >> 8u) * (1.0 / 16777216.0);
}

// Broad normalized mist/rain-curtain scattering phase (integrates to 1 over 4*pi sr): softer than single-drop
// WaterDropPhase due to multiple scattering across dense falling drops, with realistic solar/lunar backlit forward glow.
float RainCurtainPhase(float a_cosTheta)
{
	return 0.42 / (4.0 * Atmosphere::PI) +
	       0.46 * Atmosphere::HenyeyGreenstein(0.58, a_cosTheta) +
	       0.12 * Atmosphere::HenyeyGreenstein(-0.20, a_cosTheta);
}

// Evaluates unified physical lighting (Atmosphere SkyLight/Sun/Moon + W6.1 3D storm lightning) and Aerial/SkyFogTo
// haze extinction + in-scatter at each curtain quad vertex so distant curtains blend seamlessly into storm fog.
float3 EvaluateCurtainVertexRadiance(float3 a_relM, float2 a_screenUv, float a_cornerV)
{
	const float distM = max(length(a_relM), 1.0);
	const float3 viewDir = a_relM / distM;

	float3 skyAmbient = 0.0;
	float3 directLight = 0.0;
	[branch] if (AtmoFlags.x > 0.5)
	{
		const Atmosphere::Params p = Atmosphere::Current();
		const Atmosphere::Frame f = Atmosphere::CurrentFrame();
		const float r = Atmosphere::CameraRadius(p);
		skyAmbient = Atmosphere::SkyLight(f, AtmosphereAmbient, f.cameraZ, float3(0.0, 0.0, 1.0), 0.35) + f.airglow;
		if (any(f.sunIlluminance > 0.0) && f.skySun.z > -0.05) {
			const float3 sunTrans = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, f.skySun.z);
			const float deckShadow = Atmosphere::DeckShadow(f, f.cameraZ, f.deckSun.x);
			directLight += sunTrans * (f.sunIlluminance * deckShadow * RainCurtainPhase(dot(viewDir, f.skySun)) * Atmosphere::PI);
		}
		if (any(f.moonIlluminance > 0.0) && f.moonDirection.z > 0.0) {
			const float3 moonTrans = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, f.moonDirection.z);
			const float deckShadow = Atmosphere::DeckShadow(f, f.cameraZ, f.deckMoon.x);
			directLight += moonTrans * (f.moonIlluminance * deckShadow * RainCurtainPhase(dot(viewDir, f.moonDirection)) * Atmosphere::PI);
		}
	}
	else
	{
		skyAmbient = FO4SharedData::GetAmbientLinear(float3(0.0, 0.0, 1.0));
	}

	float3 lightningLight = 0.0;
	const float4 lPos = FO4SharedData::WeatherLightningPos;
	const float4 lCol = FO4SharedData::WeatherLightningLight;
	[branch] if (lCol.w > 0.0 && lPos.w > 0.0)
	{
		const float3 toBoltKm = lPos.xyz - a_relM * 0.001;
		const float d2 = dot(toBoltKm, toBoltKm);
		const float3 boltDir = toBoltKm * rsqrt(max(d2, 1e-6));
		const float airRadius = max(lPos.w, 1.5);
		const float atten = 1.0 / (d2 + airRadius * airRadius);
		lightningLight = lCol.rgb * (atten * RainCurtainPhase(dot(viewDir, boltDir)) * Atmosphere::PI);
	}

	// Physical rain-shaft albedo (~0.52 ambient so shafts read as grounded silver-grey curtains rather than milky fog
	// against dark trees, while sunlit shafts and lightning strikes catch bright physical forward scattering).
	const float heightShade = lerp(0.84, 1.05, saturate(1.0 - a_cornerV));
	const float3 curtainLit = (skyAmbient * 0.52 + directLight * 0.90 + lightningLight * 1.22) * heightShade;

	float3 outRgb = curtainLit;
	[branch] if (AtmoFlags.y > 0.5)
	{
		const float distKm = distM * 0.001;
		const float4 aerial = Atmosphere::Aerial(a_screenUv, distKm);
		float fogTrans = 1.0;
		float3 fogInscatter = 0.0;
		Atmosphere::SkyFogTo(viewDir, a_screenUv, true, distKm, fogTrans, fogInscatter);
		outRgb = (curtainLit * aerial.a + aerial.rgb) * fogTrans + fogInscatter;
	}
	return outRgb;
}

VSOutput VS_RainCurtain(uint a_vertexId : SV_VertexID)
{
	const uint instId = a_vertexId / 6u;
	const uint corner = a_vertexId % 6u;
	// Two triangles per curtain quad: (0,0), (1,0), (0,1), (0,1), (1,0), (1,1)
	const float cornerU = (corner == 1u || corner == 4u || corner == 5u) ? 1.0 : 0.0;
	const float cornerV = (corner == 2u || corner == 3u || corner == 5u) ? 1.0 : 0.0;

	VSOutput o = (VSOutput)0;
	o.Position = float4(0.0, 0.0, -2.0, 1.0);

	const uint totalCount = (uint)ShellCounts.y;
	if (instId >= totalCount)
		return o;

	const uint farCount = (uint)ShellCounts.x;
	const bool isFar = instId < farCount;

	const float boxXY = isFar ? FarShellPhase.w : MidShellPhase.w;
	const float boxZ = isFar ? ShellDims.x : ShellDims.y;
	const float heightOffset = isFar ? ShellDims.z : ShellDims.w;
	const float3 phase = isFar ? FarShellPhase.xyz : MidShellPhase.xyz;
	const float fwdBias = isFar ? ShellBiases.x : ShellBiases.y;

	const float3 seed = Hash3(instId);
	const float3 var = Hash3(instId ^ 0x517CC1B7u);
	// Gentle per-sheet vertical rate dispersion driven by integrated fall displacement (pause & speed-slider safe).
	const float dispZ = (var.y - 0.5) * 0.12 * NoiseScroll.z / max(boxZ, 1.0);
	const float3 cell = frac(seed - phase - float3(0.0, 0.0, dispZ));
	const float3 boxOffsetM = (cell - 0.5) * float3(boxXY, boxXY, boxZ);
	const float3 relM = boxOffsetM + float3(ShellCounts.zw * fwdBias, heightOffset);

	const float centerDist = length(relM);
	const float halfXY = boxXY * 0.5;
	const float halfZ = boxZ * 0.5;
	const float boxHoriz = length(boxOffsetM.xy);

	// Seamless radial + vertical box-edge fade + smooth Far/Mid distance handoff (zero popping or shell seams).
	float shellWeight = 1.0 - smoothstep(halfXY * 0.65, halfXY * 0.96, boxHoriz);
	shellWeight *= 1.0 - smoothstep(halfZ * 0.65, halfZ * 0.96, abs(boxOffsetM.z));
	if (isFar) {
		shellWeight *= smoothstep(52.0, 92.0, centerDist) * (1.0 - smoothstep(195.0, 275.0, centerDist));
	} else {
		shellWeight *= smoothstep(14.0, 28.0, centerDist) * (1.0 - smoothstep(62.0, 96.0, centerDist));
	}
	if (shellWeight <= 1e-4)
		return o;

	// Taller ribbon-like rain shaft aspect ratio (Far: 36..64 m W x 72..116 m H; Mid: 15..26 m W x 28..46 m H).
	const float halfW = isFar ? lerp(18.0, 32.0, var.x) : lerp(7.5, 13.0, var.x);
	const float halfH = isFar ? lerp(36.0, 58.0, var.z) : lerp(14.0, 23.0, var.z);

	const float unitsToM = max(ShellBiases.z, 1e-6);
	const float invUnitsToM = 1.0 / unitsToM;

	// Whole-instance behind-camera cull (never cull individual corners of large quads, which would tear triangles).
	const float4 centerClip = mul(FrameBuffer::CameraViewProj, float4(relM * invUnitsToM, 1.0));
	const float maxRadiusUnits = max(halfW, halfH) * 1.45 * invUnitsToM;
	if (centerClip.w < -maxRadiusUnits)
		return o;

	// Velocity-aligned cylindrical facing: sheet vertical axis leans along real falling wind slant (-slantXY, +1).
	const float2 slant = WindAndSlant.xy;
	const float3 sheetUpBase = normalize(float3(-slant.x, -slant.y, 1.0));
	const float3 viewDir = relM / max(centerDist, 1e-4);
	float3 sideDir = cross(viewDir, sheetUpBase);
	const float sideLen = length(sideDir);
	if (sideLen > 1e-3) {
		sideDir /= sideLen;
	} else {
		const float3 fallback = abs(viewDir.z) < 0.9 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
		sideDir = normalize(cross(viewDir, fallback));
	}
	// Slight organic per-sheet tilt jitter (+/- 6 deg) breaks geometric parallelism while preserving wind slant.
	const float jitterAngle = (var.y - 0.5) * 0.20;
	float jSin = 0.0, jCos = 1.0;
	sincos(jitterAngle, jSin, jCos);
	const float3 sheetUp = normalize(sheetUpBase * jCos + sideDir * jSin);
	const float3 sheetSide = normalize(cross(viewDir, sheetUp));
	const float3 sheetNormal = normalize(cross(sheetUp, sheetSide));
	const float facingFade = smoothstep(0.08, 0.36, abs(dot(viewDir, sheetNormal)));
	if (facingFade <= 1e-4)
		return o;

	const float uOff = (cornerU - 0.5) * 2.0 * halfW;
	const float vOff = (0.5 - cornerV) * 2.0 * halfH;  // V=0 top, V=1 bottom
	const float3 worldM = relM + sheetSide * uOff + sheetUp * vOff;
	const float4 clip = mul(FrameBuffer::CameraViewProj, float4(worldM * invUnitsToM, 1.0));

	// Safe screen UV for Atmosphere Aerial/Froxel lookup (falls back to centerClip when a corner sits near z=0 plane).
	const float4 uvClip = clip.w > 1e-2 ? clip : (centerClip.w > 1e-2 ? centerClip : float4(0.0, 0.0, 1.0, 1.0));
	const float2 screenUv = saturate(float2(uvClip.x / uvClip.w * 0.5 + 0.5, -uvClip.y / uvClip.w * 0.5 + 0.5));

	o.Position = clip;
	o.UV = float2(cornerU, cornerV);
	o.RelM = worldM;
	o.Params = float4(shellWeight * facingFade, isFar ? 1.0 : 0.0, var.x, var.z);
	o.FoggedColor = EvaluateCurtainVertexRadiance(worldM, screenUv, cornerV);
	return o;
}
#endif

#ifdef RAIN_CURTAIN_PS
Texture2D<float> SceneDepth : register(t0);
Texture3D<float4> CurtainNoiseTex : register(t1);  // R=Vol01 (ridges/shafts), G=Vol02 (vertical streaks), B=Vol03 (storm mist)
Texture2D<float> CurtainMaskTex : register(t2);    // linear T_softCloud_01_Mask (0 at all corners)
Texture2D<float> RainOcclusionDepth : register(t3);
SamplerState LinearWrapSamp : register(s0);
SamplerState PointClampSamp : register(s1);

bool IsOccludedByShelter(float3 a_relM)
{
	if (CamPosM.w < 0.5)
		return false;
	const float3 relUnits = a_relM / max(ShellBiases.z, 1e-6);
	const float4 p = float4(relUnits, 1.0);
	const float occU = dot(OccRow0, p) * 0.5 + 0.5;
	const float occV = -dot(OccRow1, p) * 0.5 + 0.5;
	const float occZ = dot(OccRow2, p);
	// Only cull within the valid kRainOcclusion frustum (~100 m around camera); leave distant outdoor curtains visible
	// when the player looks out from under a porch, bridge, or awning.
	if (occU < 0.02 || occU > 0.98 || occV < 0.02 || occV > 0.98)
		return false;
	const float occDepth = RainOcclusionDepth.SampleLevel(PointClampSamp, float2(occU, occV), 0).x;
	return occZ > occDepth + 0.002;
}

float4 PS_RainCurtain(VSOutput a_in) : SV_Target
{
	const float fragDistM = length(a_in.RelM);
	// Keep close fragments cleanly behind foreground B1 rain streaks & player character.
	const float camNearFade = smoothstep(11.0, 23.0, fragDistM);
	if (camNearFade <= 1e-4)
		discard;

	// 1. Soft cloud vignette (T_softCloud_01_Mask, Clamp) + zenith fade (Easy Rain M_niagara_curtains "Masks Z Vector").
	const float softMask = CurtainMaskTex.Sample(LinearSampler, a_in.UV).r;
	if (softMask <= 0.008)
		discard;

	const float3 viewDir = a_in.RelM / max(fragDistM, 1e-4);
	// Cleanly fade curtains away above ~46 deg elevation so overhead volumetric clouds stay crystal clear.
	const float zenithMask = smoothstep(0.72, 0.16, viewDir.z);
	if (zenithMask <= 1e-4)
		discard;

	// 2. First-person exclusion & soft SceneDepth intersection fade (Easy Rain Geometry Fade: 5.5 m Mid / 11 m Far).
	const float2 uv = a_in.Position.xy * Viewport.zw;
	const float rawDepth = SceneDepth.Load(int3(a_in.Position.xy, 0));
	if (FO4Depth::IsFirstPerson(rawDepth))
		discard;
	const float isFar = a_in.Params.y;
	float depthFade = 1.0;
	[branch] if (rawDepth < 1.0 - 64.0 / 16777215.0)
	{
		const float3 viewPosSurf = FO4Forward::Unproject(uv, FO4Depth::ProjectionDepth(rawDepth, false));
		const float surfaceDistM = length(viewPosSurf) * max(ShellBiases.z, 1e-6);
		const float fadeWidth = lerp(5.5, 11.0, isFar);
		depthFade = saturate((surfaceDistM - fragDistM) / fadeWidth);
		if (depthFade <= 1e-4)
			discard;
	}

	// 3. Fragment-level kRainOcclusion check prevents curtains inside covered roofs/awnings while keeping far outdoor views.
	if (IsOccludedByShelter(a_in.RelM))
		discard;

	// 4. Pedestal-free Easy Rain MF_WF_RainCurtains + MF_WF_MistLayers 3-layer 3D volume evaluation:
	//    - Wind-slanted horizontal coords: x_slant = xy + slant * z (shafts lean downwind as z decreases).
	//    - Downward falling scroll: +fallDisp added to Z (verified from MF_WF_MistLayers.t3d).
	//    - Downwind drift scroll:   -windDisp subtracted from XY (verified from MF_WF_MistLayers.t3d Add_2(..., 180)).
	const float3 worldM = CamPosM.xyz + a_in.RelM;
	const float2 slantXY = worldM.xy + WindAndSlant.xy * worldM.z;
	const float2 windDisp = NoiseScroll.xy;
	const float fallDisp = NoiseScroll.z;

	const float baseScale = lerp(0.88, 0.46, isFar) * CurtainParams.y;
	const float s = 0.01 * baseScale;  // M_niagara_curtains native 0.0001 / cm = 0.01 / m

	const float3 uvwBase = float3((slantXY - windDisp * 0.90) * (s * 7.5), (worldM.z + fallDisp * 0.65) * (s * 2.2));
	const float3 uvwMid = float3((slantXY - windDisp * 0.75) * (s * 2.2), (worldM.z + fallDisp * 0.45) * (s * 0.85));
	const float b = CurtainNoiseTex.Sample(LinearWrapSamp, uvwBase).r;
	const float m = CurtainNoiseTex.Sample(LinearWrapSamp, uvwMid).b;

	// Threshold low-density pedestal to zero so distinct wind-swept rain shafts & clear gaps emerge (matching real
	// rain curtain photos instead of washing dark forests out with uniform grey fog).
	const float shafts = smoothstep(0.26, 0.88, b);
	const float wisps = smoothstep(0.32, 0.90, m);
	if (shafts + wisps <= 1e-3)
		discard;

	const float3 uvwDet = float3((slantXY - windDisp * 1.12) * (s * 12.0), (worldM.z + fallDisp * 1.15) * (s * 1.1));
	const float d = CurtainNoiseTex.Sample(LinearWrapSamp, uvwDet).g;
	const float streaks = smoothstep(0.20, 0.85, d);

	float density = shafts * (0.48 + 0.85 * streaks) + wisps * streaks * 0.42;
	density *= lerp(1.0, 0.30 + 1.15 * smoothstep(0.18, 0.82, m), WindAndSlant.w * 0.70);

	const float rainRamp = smoothstep(0.04, 0.75, ShellBiases.w);
	const float windBoost = lerp(0.85, 1.20, saturate(WindAndSlant.z / 14.0));
	const float rawAlpha = density * softMask * depthFade * zenithMask * camNearFade * a_in.Params.x *
	                       rainRamp * windBoost * CurtainParams.x * 0.46;
	const float alpha = min(rawAlpha, 0.32);
	if (alpha <= 1e-4)
		discard;

	return float4(a_in.FoggedColor, alpha);
}
#endif
