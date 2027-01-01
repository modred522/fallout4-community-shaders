// Physically based GPU-instanced 3-shell 3D rain streaks (Stage B1):
//   - Stateless forward-biased toroidal 3-shell volume (near 1.1..9 m, mid 6..21 m, far 16..45 m) driven in a single
//     GPU draw call with double-precision wrapped world-space cells (zero swimming/popping under camera rotation).
//   - Physical dual-shell 3D raindrop optics & bundled procedural assets:
//       * Matched 10-column focus / out-of-focus bokeh raindrop streak atlases (rain_focus.dds &
//         rain_outfocus.dds; outfocus already encodes the 3.5x bokeh disk width inside the column!).
//       * 32^3 3D volume texture (glimmer_32.dds) driving scrolling wind-gust rain sheets (gustBreakupAmount)
//         and crystalline water droplet glimmer highlights (weighted by physical local irradiance).
//       * 1/4-res pre-blurred SceneColor refractive backlighting (two-path refraction:
//         gated by dofBlend so near out-of-focus bokeh beads never bloom into milky white foreground pillars).
//   - Exact engine kRainOcclusion 512x512 depth-map culling in VS (matching Effect.hlsl OcclusionWorldViewProj).
//   - Unified physical lighting (zero authored TESWeather colors): Atmosphere::SkyLight (clear + overcast cloud deck
//     base), sun/moon DeckShadow + normalized water-drop Mie phase (Garg & Nayar 2006 / Rousseau et al. 2006),
//     W6.1 3D storm lightning, LightLimitFix 3D clustered local lights, and Atmosphere::SkyFogTo / Aerial extinction.

#include "FO4/Depth.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/ForwardPosition.hlsli"
#include "FO4/LinearSampler.hlsli"
#ifdef RAIN_STREAK_PS
#	include "FO4/Atmosphere/Fog.hlsli"
#	include "FO4/LightLimitFixForward.hlsli"
#endif

cbuffer RainStreaksCB : register(b0)
{
	float4 Shell0Phase;    // xyz wrapped toroidal phase [0..1) near shell, w near boxXY (m)
	float4 Shell1Phase;    // xyz wrapped toroidal phase [0..1) mid shell,  w mid boxXY (m)
	float4 Shell2Phase;    // xyz wrapped toroidal phase [0..1) far shell,  w far boxXY (m)
	float4 ShellHeights;   // x near boxZ (m), y mid boxZ (m), z far boxZ (m), w totalCount
	float4 ShellCounts;    // x nearEnd, y midEnd, z camFwdXY.x, w camFwdXY.y
	float4 ShellBiases;    // x nearFwdBias (m), y midFwdBias (m), z farFwdBias (m), w unitsToM
	float4 RainVel;        // xyz raindrop world velocity (m/s), w shutterSec (s)
	float4 CamVel;         // xyz smoothed camera world velocity (m/s), w rainIntensity [0..1]
	float4 StreakParams;   // x dropSizeScale, y opacityScale, z focusDistM, w gustBreakup [0..1]
	float4 OpticalParams;  // x backlightScale, y glimmerScale, z simTimeSec, w hasLocalLights (0/1)
	float4 Viewport;       // xy main viewport (px), zw 1 / main viewport (px)
	float4 CamPosM;        // xyz wrapped camera world pos (m, mod 100 m), w hasRainOcclusion (0/1)
	float4 OccRow0;        // RE::Precipitation::GetOcclusionMatrix() row 0
	float4 OccRow1;        // row 1
	float4 OccRow2;        // row 2
	float4 BlurAndAtmo;    // xy backlight target dims (px), z hasAtmosphere (0/1), w hasAtmosphereFog (0/1)
};

#ifdef RAIN_BACKLIGHT_CS
Texture2D<float4> SceneColorIn : register(t0);
RWTexture2D<float4> BacklightOut : register(u0);

// 1/4-res wide tent downsample of kMain for flicker-free refractive rain backlighting.
[numthreads(8, 8, 1)] void CS_SceneBacklight(uint3 a_id : SV_DispatchThreadID) {
	const uint2 dims = (uint2)BlurAndAtmo.xy;
	if (a_id.x >= dims.x || a_id.y >= dims.y)
		return;
	const float2 invDims = 1.0 / max(BlurAndAtmo.xy, 1.0);
	const float2 drScale = FrameBuffer::DynamicResolutionParams1.xy;
	const float2 drMax = max(drScale - 0.5 * SharedData::BufferDim.zw, 0.0);
	const float2 uv = ((float2(a_id.xy) + 0.5) * invDims) * drScale;
	const float2 stepUv = invDims * 1.35 * drScale;
	float3 c = SceneColorIn.SampleLevel(LinearSampler, clamp(uv, 0.0, drMax), 0).rgb * 0.28;
	c += SceneColorIn.SampleLevel(LinearSampler, clamp(uv + float2(stepUv.x, stepUv.y), 0.0, drMax), 0).rgb * 0.18;
	c += SceneColorIn.SampleLevel(LinearSampler, clamp(uv + float2(-stepUv.x, stepUv.y), 0.0, drMax), 0).rgb * 0.18;
	c += SceneColorIn.SampleLevel(LinearSampler, clamp(uv + float2(stepUv.x, -stepUv.y), 0.0, drMax), 0).rgb * 0.18;
	c += SceneColorIn.SampleLevel(LinearSampler, clamp(uv + float2(-stepUv.x, -stepUv.y), 0.0, drMax), 0).rgb * 0.18;
	c = max(c, 0.0);
	// Gently compress extreme solar-disc HDR spikes while preserving normal sky & lamp luminance (~97% at luma=1.5).
	const float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
	c /= (1.0 + 0.02 * luma);
	BacklightOut[a_id.xy] = float4(c, 1.0);
}
#endif

#if defined(RAIN_STREAK_VS) || defined(RAIN_STREAK_PS)
struct VSOutput
{
	float4 Position: SV_Position;
	float2 UV: TEXCOORD0;
	float3 RelM: TEXCOORD1;             // camera-relative world position (m)
	float4 Params: TEXCOORD2;           // x dropDistM, y shellWeight * aaScale, z dofBlend [0..1], w glimmerSeed
	float2 BacklightOffset: TEXCOORD3;  // per-drop random 2D disk screen-UV offset for refractive backlighting
};
#endif

#ifdef RAIN_STREAK_VS
Texture2D<float> RainOcclusionDepth : register(t0);
SamplerState PointClampSamp : register(s0);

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
	const uint h0 = WangHash(a_id * 3u + 1u);
	const uint h1 = WangHash(a_id * 3u + 2u);
	const uint h2 = WangHash(a_id * 3u + 3u);
	return float3(h0 >> 8u, h1 >> 8u, h2 >> 8u) * (1.0 / 16777216.0);
}

bool IsOccludedByRoof(float3 a_relM)
{
	if (CamPosM.w < 0.5)
		return false;
	const float3 relUnits = a_relM / max(ShellBiases.w, 1e-6);
	const float4 p = float4(relUnits, 1.0);
	const float occU = dot(OccRow0, p) * 0.5 + 0.5;
	const float occV = -dot(OccRow1, p) * 0.5 + 0.5;
	const float occZ = dot(OccRow2, p);
	if (occU < 0.0 || occU > 1.0 || occV < 0.0 || occV > 1.0)
		return false;
	const float occDepth = RainOcclusionDepth.SampleLevel(PointClampSamp, float2(occU, occV), 0).x;
	return occZ > occDepth + 0.001;
}

VSOutput VS_RainStreak(uint a_vertexId : SV_VertexID)
{
	const uint instId = a_vertexId / 6u;
	const uint corner = a_vertexId % 6u;
	// Two triangles per streak quad: (0,0), (1,0), (0,1), (0,1), (1,0), (1,1)
	const float cornerU = (corner == 1u || corner == 4u || corner == 5u) ? 1.0 : 0.0;
	const float cornerV = (corner == 2u || corner == 3u || corner == 5u) ? 1.0 : 0.0;

	VSOutput o = (VSOutput)0;
	o.Position = float4(0.0, 0.0, -2.0, 1.0);

	if (instId >= (uint)ShellHeights.w)
		return o;

	const uint nearEnd = (uint)ShellCounts.x;
	const uint midEnd = (uint)ShellCounts.y;
	const uint shellIdx = instId < nearEnd ? 0u : (instId < midEnd ? 1u : 2u);

	const float boxXY = shellIdx == 0u ? Shell0Phase.w : (shellIdx == 1u ? Shell1Phase.w : Shell2Phase.w);
	const float boxZ = shellIdx == 0u ? ShellHeights.x : (shellIdx == 1u ? ShellHeights.y : ShellHeights.z);
	const float3 phase = shellIdx == 0u ? Shell0Phase.xyz : (shellIdx == 1u ? Shell1Phase.xyz : Shell2Phase.xyz);
	const float fwdBias = shellIdx == 0u ? ShellBiases.x : (shellIdx == 1u ? ShellBiases.y : ShellBiases.z);

	const float3 seed = Hash3(instId);
	const float3 var = Hash3(instId ^ 0x517CC1B7u);
	// Slight per-drop vertical speed dispersion prevents all drops from falling as a rigid frozen block.
	const float speedDisp = (var.y - 0.5) * 0.26;
	const float3 cell = frac(seed - phase - float3(0.0, 0.0, speedDisp * OpticalParams.z * (1.0 / max(boxZ, 1.0))));
	const float3 boxOffsetM = (cell - 0.5) * float3(boxXY, boxXY, boxZ);
	const float3 relM = boxOffsetM + float3(ShellCounts.zw * fwdBias, 0.0);

	const float dropDist = length(relM);
	const float halfXY = boxXY * 0.5;
	const float halfZ = boxZ * 0.5;
	const float boxHoriz = length(boxOffsetM.xy);

	// Seamless radial/box crossfade across the 3 forward-biased shells (zero box seams, clean near-lens fade).
	float shellWeight = 1.0 - smoothstep(halfXY * 0.70, halfXY * 0.98, boxHoriz);
	shellWeight *= 1.0 - smoothstep(halfZ * 0.74, halfZ * 0.98, abs(boxOffsetM.z));
	if (shellIdx == 0u) {
		// Near camera fade distance: keep drops >= 1.1 m from the lens so close quads never turn into huge blobs.
		shellWeight *= smoothstep(1.05, 1.85, dropDist);
	} else if (shellIdx == 1u) {
		shellWeight *= smoothstep(5.5, 9.0, dropDist) * 0.88;
	} else {
		shellWeight *= smoothstep(15.0, 22.0, dropDist) * 0.68;
	}
	if (shellWeight <= 1e-4)
		return o;

	// Exact kRainOcclusion depth culling in VS: drops under roofs, porches, bridges or indoors vanish at 0 pixel cost.
	if (IsOccludedByRoof(relM))
		return o;

	// Velocity-aligned motion streak (gravity + Simulation.h wind/gusts - camera velocity).
	const float speedMult = 0.84 + 0.32 * var.y;
	const float3 relVel = RainVel.xyz * speedMult - CamVel.xyz;
	const float relSpeed = length(relVel);
	const float3 streakDir = relSpeed > 1e-3 ? (relVel / relSpeed) : float3(0.0, 0.0, -1.0);
	const float lenMult = shellIdx == 0u ? 1.0 : (shellIdx == 1u ? 1.25 : 1.55);
	const float streakLen = clamp(relSpeed * RainVel.w, 0.16, 0.58) * StreakParams.x * lenMult;

	// View-aligned perpendicular ribbon axis; gracefully stays non-degenerate when looking straight up into rain.
	const float3 viewDir = relM / max(dropDist, 1e-4);
	float3 sideDir = cross(viewDir, streakDir);
	const float sideLen = length(sideDir);
	if (sideLen > 1e-3) {
		sideDir /= sideLen;
	} else {
		const float3 fallback = abs(viewDir.z) < 0.9 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
		sideDir = normalize(cross(viewDir, fallback));
	}

	// Near bokeh transition: rain_outfocus ALREADY encodes the 3.5x wider bokeh disk inside each
	// column, so keep the quad close to the 0.3-1.0 cm sprite width and conserve bokeh energy (~1/area) so
	// out-of-focus foreground drops stay delicate subtle bokeh streaks rather than opaque white pillars.
	const float focusDist = max(StreakParams.z, 0.5);
	const float dofBlend = smoothstep(focusDist * 0.55, focusDist * 1.25, dropDist);
	const float bokehAmount = 1.0 - dofBlend;

	// Physical column half-width (focused streak occupies ~22% of column => ~2.2 mm real drop core in near shell).
	const float shellHalfW = shellIdx == 0u ? 0.0056 : (shellIdx == 1u ? 0.0086 : 0.0135);
	const float baseHalfW = shellHalfW * StreakParams.x * (0.72 + 0.52 * var.y) * (1.0 + 0.22 * bokehAmount);
	const float invProjY = 1.0 / max(abs(FrameBuffer::CameraProj._22), 0.1);
	const float mPerPx = (2.0 * dropDist * invProjY) * Viewport.w;
	// Sub-pixel energy conservation: keep thin rain threads at >= 1.6 px quad half-width (so ~0.4-0.6 px core stays smooth).
	const float halfW = max(baseHalfW, mPerPx * 1.65);
	const float aaScale = saturate(baseHalfW / max(halfW, 1e-6)) * lerp(0.32, 1.0, dofBlend);

	// Offset along streak matching UE 5.6 NiagaraSpriteVertexFactory.ush VelocityAligned (CameraUpAligned = -streakDir):
	//   cornerV = 0 (texture V=0: thick leading drop head) -> +0.5 * streakDir (DOWNWARD along motion)
	//   cornerV = 1 (texture V=1: thin tapered tail)       -> -0.5 * streakDir (UPWARD trailing tail)
	const float3 worldM = relM + (-streakDir) * ((cornerV - 0.5) * streakLen) + sideDir * ((cornerU - 0.5) * 2.0 * halfW);
	const float3 worldUnits = worldM / max(ShellBiases.w, 1e-6);
	const float4 clip = mul(FrameBuffer::CameraViewProj, float4(worldUnits, 1.0));
	if (clip.w <= 1e-3)
		return o;

	// Deterministic per-drop random 2D disk vector for refractive backlighting (spread=0.1 narrowed by
	// GlowSpread=2.8 and aspect-corrected so the 3-radius backlighting halo stays circular and tight around bright lamps).
	const float3 bHash = Hash3(instId ^ 0x9E3779B9u);
	float bSin = 0.0, bCos = 1.0;
	sincos(bHash.x * 6.28318530718, bSin, bCos);
	const float bRadius = bHash.y * (0.10 / 2.8);
	const float invAspect = Viewport.y * Viewport.z;

	// Select one of the 10 distinct raindrop streak columns (10x1 SubUV sprite sheet).
	const uint col = min((uint)(var.x * 10.0), 9u);
	o.Position = clip;
	o.UV = float2((float(col) + cornerU) * 0.1, cornerV);
	o.RelM = worldM;
	o.Params = float4(length(worldM), shellWeight * aaScale, dofBlend, 0.35 + 0.65 * var.z);
	o.BacklightOffset = float2(bCos * invAspect, bSin) * bRadius;
	return o;
}
#endif

#ifdef RAIN_STREAK_PS
Texture2D<float> SceneDepth : register(t0);
Texture2D<float> RainFocusTex : register(t1);
Texture2D<float> RainOutfocusTex : register(t2);
Texture3D<float> GlimmerVolumeTex : register(t3);
Texture2D<float4> BacklightSceneTex : register(t4);
SamplerState LinearWrapSamp : register(s0);

// UE 5.6 Engine_MaterialFunctions01/ImageAdjustment/Contrast_Preserve_Color:
// preserves chromatic vector direction while raising desaturated luminance to the Contrast exponent.
float3 ContrastPreserveColor(float3 a_color, float a_contrast)
{
	const float3 c = max(a_color, 0.0);
	const float lenSq = dot(c, c);
	if (lenSq <= 1e-10)
		return 0.0;
	const float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
	return (c * rsqrt(lenSq)) * pow(max(luma, 0.0), a_contrast);
}

// Normalized 3-component water-droplet phase function integrating to 1 over 4*pi sr (Garg & Nayar 2006; Rousseau et al. 2006):
// combines strong forward Mie/refraction backlighting (g = +0.72), mild internal-reflection backscatter (g = -0.35),
// and broad diffuse refraction so raindrops gleam both backlit by streetlamps/sun and front-lit by headlamps/Pip-Boy.
float WaterDropPhase(float a_cosTheta)
{
	return 0.28 / (4.0 * Atmosphere::PI) +
	       0.52 * Atmosphere::HenyeyGreenstein(0.72, a_cosTheta) +
	       0.20 * Atmosphere::HenyeyGreenstein(-0.35, a_cosTheta);
}

// Round-3 #12: Keep falling raindrops right below hanging spotlights illuminated inside the cone before the shadow-map near plane.
float3 GetVolumetricEffectLightColor(uint lightIndex, LightLimitFix::Light light, float3 viewPosition, float3 worldPosition, float2 screenPosition)
{
	[branch] if (FO4LightLimitFix::HasLocalShadow(light))
	{
		const LightLimitFix::LocalShadowData data = LightLimitFix::LocalShadows[light.localShadowIndex];
		[branch] if (data.Params.y > 0.0 && (uint)data.Params.x == LightLimitFix::LOCAL_SHADOW_TYPE_SPOT)
		{
			const float3 shadowPos = worldPosition + (FrameBuffer::CameraPosAdjust.xyz - data.Origin.xyz);
			float4 posLS = mul(data.ShadowProj, float4(shadowPos, 1.0));
			if (posLS.w > 1e-4) {
				posLS.xyz /= posLS.w;
				if (posLS.z < 0.0 && all(abs(posLS.xy) < 1.0)) {
					const float3 lightDirection = light.positionWS.xyz - worldPosition;
					const float distance = length(lightDirection);
					const float x = saturate(distance * light.invRadius);
					const float attenuation = FO4LightLimitFix::GetAttenuation(light, distance, pow(1.0 - x * x, 2.2));
					const float3 baseColor = FO4LightLimitFix::GetLinearColor(light.color, light.lightFlags) *
					                         (light.fade * FO4LightLimitFix::GetInteriorFakeFillScale(light.lightFlags)) * attenuation;
					const float spotFalloff = saturate(1.0 - pow(length(posLS.xy), data.Params2.x));
					float distanceFade = saturate(dot(viewPosition, viewPosition) / data.Params2.z);
					distanceFade *= distanceFade;
					distanceFade *= distanceFade;
					distanceFade *= distanceFade;
					return baseColor * (data.Params.w * spotFalloff * (1.0 - distanceFade));
				}
			}
		}
	}
	return FO4LightLimitFix::GetEffectLightColor(lightIndex, light, viewPosition, worldPosition, screenPosition);
}

float4 PS_RainStreak(VSOutput a_in) : SV_Target
{
	const float dropDistM = max(a_in.Params.x, 0.05);
	const float2 uv = a_in.Position.xy * Viewport.zw;

	// 1. Exact SceneDepth occlusion + soft intersection fade against terrain, poles, trees and first-person weapon.
	const float rawDepth = SceneDepth.Load(int3(a_in.Position.xy, 0));
	if (FO4Depth::IsFirstPerson(rawDepth))
		discard;
	float softVis = 1.0;
	[branch] if (rawDepth < 1.0 - 64.0 / 16777215.0)
	{
		const float3 viewPosSurf = FO4Forward::Unproject(uv, FO4Depth::ProjectionDepth(rawDepth, false));
		const float surfaceDistM = length(viewPosSurf) * max(ShellBiases.w, 1e-6);
		softVis = saturate((surfaceDistM - dropDistM) / 0.24);
		if (softVis <= 1e-4)
			discard;
	}

	// 2. Dual focus / out-of-focus 10-column raindrop streak alpha.
	const float dofBlend = a_in.Params.z;
	const float focusA = RainFocusTex.Sample(LinearWrapSamp, a_in.UV).r;
	const float outfocusA = RainOutfocusTex.Sample(LinearWrapSamp, a_in.UV).r;
	const float texAlpha = lerp(outfocusA, focusA, dofBlend);
	if (texAlpha <= 0.01)
		discard;

	// 3. 3D gust wave opacity breakup + crystalline droplet glimmer.
	const float3 worldM = CamPosM.xyz + a_in.RelM;
	const float simTime = OpticalParams.z;
	// Rain streak gust opacity: saturate(glimmer_32.dds(WorldPos_m * 0.1 + scroll).r + (1 - gustBreakupAmount)).
	const float3 gustUvw = worldM * 0.10 - RainVel.xyz * (simTime * 0.05);
	const float gustSample = GlimmerVolumeTex.Sample(LinearWrapSamp, gustUvw).r;
	const float gustMask = saturate(gustSample + (1.0 - StreakParams.w));

	// 3D crystalline glimmer: speed = 30 m/s, tiling = 10 m, threshold = 0.75, scale = 10.
	const float3 glimmerUvw = (1.0 - (worldM + float3(0.0, 0.0, simTime * 30.0))) * (0.10 * a_in.Params.w);
	const float glimmerRaw = GlimmerVolumeTex.Sample(LinearWrapSamp, glimmerUvw).r;
	const float glimmerSpark = saturate(glimmerRaw - 0.75) * 10.0 * OpticalParams.y;

	const float3 viewDir = a_in.RelM / dropDistM;
	const float dropDistKm = dropDistM * 0.001;

	// 4. Unified physical lighting (zero authored TESWeather colors, single Atmosphere/Deck model):
	//    (a) Sky hemisphere & overcast cloud-deck base ambient + sun/moon Mie scattering through the same DeckShadow.
	float3 skyAmbient = 0.0;
	float3 directLight = 0.0;
	[branch] if (BlurAndAtmo.z > 0.5)
	{
		const Atmosphere::Params p = Atmosphere::Current();
		const Atmosphere::Frame f = Atmosphere::CurrentFrame();
		const float r = Atmosphere::CameraRadius(p);
		// Garg & Nayar 2006: a spherical raindrop refracts the bright upper sky hemisphere toward the camera.
		// Add physical night airglow (same Atmosphere::CurrentFrame().airglow as ClearSkyRadiance) so moonless
		// overcast nights keep subtle readable falling streaks between lightning flashes without glowing artificially.
		skyAmbient = Atmosphere::SkyLight(f, AtmosphereAmbient, f.cameraZ, float3(0.0, 0.0, 1.0), 0.35) + f.airglow;
		if (any(f.sunIlluminance > 0.0) && f.skySun.z > -0.05) {
			const float3 sunTrans = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, f.skySun.z);
			const float deckShadow = Atmosphere::DeckShadow(f, f.cameraZ, f.deckSun.x);
			directLight += sunTrans * (f.sunIlluminance * deckShadow * WaterDropPhase(dot(viewDir, f.skySun)) * Atmosphere::PI);
		}
		if (any(f.moonIlluminance > 0.0) && f.moonDirection.z > 0.0) {
			const float3 moonTrans = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, f.moonDirection.z);
			const float deckShadow = Atmosphere::DeckShadow(f, f.cameraZ, f.deckMoon.x);
			directLight += moonTrans * (f.moonIlluminance * deckShadow * WaterDropPhase(dot(viewDir, f.moonDirection)) * Atmosphere::PI);
		}
	}
	else
	{
		skyAmbient = FO4SharedData::GetAmbientLinear(float3(0.0, 0.0, 1.0));
	}

	//    (b) W6.1 3D thunderstorm lightning dynamically illuminates the falling rain field in sync with clouds & bolts
	//        (matches FroxelCS.hlsl units: WeatherLightningLight.rgb already includes instantaneous flash pulse).
	float3 lightningLight = 0.0;
	const float4 lPos = FO4SharedData::WeatherLightningPos;
	const float4 lCol = FO4SharedData::WeatherLightningLight;
	[branch] if (lCol.w > 0.0 && lPos.w > 0.0)
	{
		const float3 toBoltKm = lPos.xyz - a_in.RelM * 0.001;
		const float d2 = dot(toBoltKm, toBoltKm);
		const float3 boltDir = toBoltKm * rsqrt(max(d2, 1e-6));
		const float airRadius = max(lPos.w, 1.5);
		const float atten = 1.0 / (d2 + airRadius * airRadius);
		lightningLight = lCol.rgb * (atten * WaterDropPhase(dot(viewDir, boltDir)) * Atmosphere::PI);
	}

	//    (c) LightLimitFix 3D clustered local lights: lamps, fires, Pip-Boy flashlight & Power Armor headlamp.
	float3 localLight = 0.0;
	[branch] if (OpticalParams.w > 0.5)
	{
		const float3 worldUnits = a_in.RelM / max(ShellBiases.w, 1e-6);
		const float3 viewPos = FrameBuffer::WorldToView(worldUnits);
		uint lightOffset = 0u, lightCount = 0u;
		if (FO4LightLimitFix::GetClusterLights(viewPos, lightOffset, lightCount)) {
			[loop] for (uint i = 0u; i < min(lightCount, 16u); ++i)
			{
				const uint idx = LightLimitFix::lightList[lightOffset + i];
				const LightLimitFix::Light lamp = LightLimitFix::lights[idx];
				if (LightLimitFix::IsLightIgnored(lamp))
					continue;
				const float3 toLight = normalize(lamp.positionWS.xyz - worldUnits);
				const float3 c = GetVolumetricEffectLightColor(idx, lamp, viewPos, worldUnits, a_in.Position.xy);
				localLight += max(c, 0.0) * (WaterDropPhase(dot(viewDir, toLight)) * Atmosphere::PI);
			}
		}
	}

	//    (d) Two-path SceneColor refractive backlighting:
	//        (1) Direct background transmission desaturated to AmbientSaturation = 0.7 (Fraction = 0.30).
	//        (2) 3-radius random-disk backlighting (v0/1, v0/2, v0/0.5 -> 0.25/0.25/0.50 -> Contrast_Preserve_Color(1.0)),
	//            gated by dofBlend so near out-of-focus bokeh never blooms into white pillars.
	const float3 sceneBg = BacklightSceneTex.SampleLevel(LinearSampler, uv, 0).rgb;
	const float bgLuma = dot(sceneBg, float3(0.2126, 0.7152, 0.0722));
	const float3 ambientRefract = lerp(sceneBg, bgLuma.xxx, 0.30);

	const float2 bOff = a_in.BacklightOffset;
	const float3 b1 = BacklightSceneTex.SampleLevel(LinearSampler, saturate(uv + bOff), 0).rgb;
	const float3 b2 = BacklightSceneTex.SampleLevel(LinearSampler, saturate(uv + bOff * 0.5), 0).rgb;
	const float3 b3 = BacklightSceneTex.SampleLevel(LinearSampler, saturate(uv + bOff * 2.0), 0).rgb;
	const float3 rawBacklight = lerp(lerp(b1, b2, 0.5), b3, 0.5);
	const float3 backlightGlow = ContrastPreserveColor(rawBacklight, 1.0) * (dofBlend * OpticalParams.x);

	//    (e) Atmospheric & storm fog extinction along the exact same Beer-Lambert path as sky/clouds/bolts.
	float mediumTrans = 1.0;
	[branch] if (BlurAndAtmo.w > 0.5)
	{
		mediumTrans *= Atmosphere::Aerial(uv, dropDistKm).a;
		float fogTrans = 1.0;
		float3 unusedFog = 0.0;
		Atmosphere::SkyFogTo(viewDir, uv, true, dropDistKm, fogTrans, unusedFog);
		mediumTrans *= fogTrans;
	}

	// 5. Translucent (SRC_ALPHA / INV_SRC_ALPHA) composition with physical FO4 lighting:
	//    Replaces Dst with refracted background (ambientRefract + 3-radius Contrast_Preserve_Color backlighting) plus
	//    physical sky/sun/moon/lightning/local irradiance and energy-conserving 3D water glimmer.
	const float rainRamp = smoothstep(0.002, 0.18, CamVel.w);
	const float alpha = saturate(texAlpha * gustMask * softVis * a_in.Params.y * StreakParams.y * rainRamp * 0.58);
	if (alpha <= 1e-4)
		discard;

	// Motion-blurred water droplets remain glassy & translucent even directly beside bright lamps (Garg & Nayar 2006).
	const float localLuma = dot(localLight, float3(0.2126, 0.7152, 0.0722));
	const float3 softLocal = localLight * (1.45 / (1.0 + 0.35 * localLuma));
	const float3 physicalIrrad = (skyAmbient * 0.95 + directLight + lightningLight * 1.15 + softLocal) * mediumTrans;
	// Energy-conserving glimmer (weighted by physical local irradiance + backlighting so pitch-black nights never glow).
	const float3 glimmer = max(physicalIrrad * 0.75, backlightGlow * 0.55) * glimmerSpark;
	const float3 outRgb = ambientRefract + backlightGlow + physicalIrrad + glimmer;
	return float4(outRgb, alpha);
}
#endif
