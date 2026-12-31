// Physically based deferred surface wetness & continuous standing puddle layer (Stage C1 + Stage C2):
//   - Single unified physical water-depth model (NO two-model split, NO shoreline sentinel cliff):
//       * Dry sheltered surface -> soaked glossy rain film covering 100% of exposed surfaces -> broad organic
//         pooling rim -> smooth level standing puddle with concentric raindrop ripples & dual-panning wind ripples.
//       * Every wet surface & puddle routes through ONE sentinel (o.Environment.y = 254/255 -> slice 253) sampling
//         literal linear HDR SceneColor radiance from DynamicCubemaps::EnvReflectionsTexture at physical GGX
//         roughness mip (matching Water.hlsl 1:1), with premultiplied binary-search ISSSLR smoothly weighted by
//         o.Environment.x (0 on wet film -> 1 in standing puddles).
//   - Compiled as two lean pixel shaders:
//       * SURFACE_WETNESS_PS         (3 MRTs, zero puddle registers/textures -> minimal cost when Puddles=false)
//       * SURFACE_WETNESS_PUDDLES_PS (4 MRTs, unified wet film + continuous standing puddles, ripples & HDR SSR)
//   - Strict isolation: skies, 1st-person weapons, hardware 0x80 character stencil (player/NPCs/robots), skin (class 5),
//     eyes (class 254), hair (class 1) and Pip-Boy (class 4) are discarded untouched.

#include "FO4/Depth.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/ForwardPosition.hlsli"
#include "FO4/GBuffer.hlsli"
#include "FO4/PBR.hlsli"

cbuffer SurfaceWetnessCB : register(b0)
{
	float4 Viewport;          // xy GBuffer dims (px), zw 1 / GBuffer dims (px)
	float4 WetnessState;      // x surfaceWetness [0..1], y puddleWetness [0..1], z rainIntensity [0..1], w strengthScale
	float4 WetnessTuning;     // x darkeningScale, y glossinessScale, z porosityScale, w unitsToM (1/70)
	float4 WindAndFlags;      // xy unit horizontal wind direction, z hasRainOcclusion (0/1), w hasLiveCubemap (0/1)
	float4 CamPosMod;         // xyz camera world pos mod 5120 m, w hasMainStencil (0/1)
	float4 OccCamDeltaUnits;  // xyz (curPosAdjust - shelterAnchorPosAdjust) in world units, w uvPerUnit (0.5 * |OccRow0.xyz|)
	float4 OccRow0;           // Active shelter ortho ViewProj row 0 (Skylighting zenith or fallback/stock occlusion)
	float4 OccRow1;           // row 1
	float4 OccRow2;           // row 2
	float4 PuddleParams;      // x puddleCoverageScale, y puddleScale, z rainRippleIntensity, w windRippleIntensity
	float4 PuddleTiming;      // x simTimeSec (mod 10000), y rainRippleRate [0..1], z windSpeedMps, w puddlesEnabled (0/1)
	float4 PuddleWindScroll;  // xy windScrollA (UV), zw windScrollB (UV) double-precision integrated along wind
};

struct VSOutput
{
	float4 Position: SV_Position;
	float2 UV: TEXCOORD0;
};

#ifdef SURFACE_WETNESS_VS
VSOutput VS_SurfaceWetness(uint a_vertexId : SV_VertexID)
{
	VSOutput o;
	const float2 uv = float2((a_vertexId << 1u) & 2u, a_vertexId & 2u);
	o.UV = uv;
	// Quad placed at exact sky-rejection depth (1 - 64/16777215) so Read-Only DSV GREATER test rejects
	// 100% of sky pixels in hardware Hi-Z before invoking the 4-MRT wetness pixel shader.
	o.Position = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 1.0 - 64.0 / 16777215.0, 1.0);
	return o;
}
#endif

#if defined(SURFACE_WETNESS_PS) || defined(SURFACE_WETNESS_PUDDLES_PS)
Texture2D<float> SceneDepth : register(t0);
Texture2D<float4> GBufferAlbedoIn : register(t1);
Texture2D<float4> GBufferNormalIn : register(t2);
Texture2D<float4> GBufferAmbientIn : register(t3);
Texture2D<float4> GBufferEnvIn : register(t4);
Texture2D<float> RainOcclusionDepth : register(t5);
Texture2D<uint2> RawMainStencil : register(t6);
SamplerComparisonState OccCmpSamp : register(s2);

#	ifdef SURFACE_WETNESS_PUDDLES_PS
Texture2D<float> PuddleMaskTex : register(t7);         // Puddle micro-topography mask (1024x1024 R8 linear)
Texture2D<float4> PuddleRainRippleTex : register(t8);  // RG=Ripple_N, B=Gradient_D, A=Temporal_Mask (512x512)
Texture2D<float4> PuddleWindTex : register(t9);        // RG=WindRipple_N, B=DistortionMask (512x512)
SamplerState LinearWrapSamp : register(s1);
#	endif

struct PSOutput
{
	float4 Albedo: SV_Target0;
	float4 Ambient: SV_Target1;
	float4 Environment: SV_Target2;
#	ifdef SURFACE_WETNESS_PUDDLES_PS
	float4 Normal: SV_Target3;
#	endif
};

// Lightweight seamless periodic world-locked 2D value noise (zero external textures, 0 VRAM) for drying/wetting breakup.
float Hash21(float2 a_p)
{
	float3 p3 = frac(float3(a_p.xyx) * 0.1031);
	p3 += dot(p3, p3.yzx + 33.33);
	return frac((p3.x + p3.y) * p3.z);
}

float2 WrapPeriod(float2 a_v, float a_period)
{
	return a_v - floor(a_v * (1.0 / a_period)) * a_period;
}

float ValueNoise2DPeriodic(float2 a_p, float a_period)
{
	const float2 i = floor(a_p);
	const float2 f = frac(a_p);
	const float2 u = f * f * (3.0 - 2.0 * f);
	const float a = Hash21(WrapPeriod(i + float2(0.0, 0.0), a_period));
	const float b = Hash21(WrapPeriod(i + float2(1.0, 0.0), a_period));
	const float c = Hash21(WrapPeriod(i + float2(0.0, 1.0), a_period));
	const float d = Hash21(WrapPeriod(i + float2(1.0, 1.0), a_period));
	return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

// C2-continuous quintic periodic value noise shared across C1 & C2 for unified macro topography (zero 3<->4 MRT pop).
float ValueNoise2DPeriodicQuintic(float2 a_p, float a_period)
{
	const float2 i = floor(a_p);
	const float2 f = frac(a_p);
	const float2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
	const float a = Hash21(WrapPeriod(i + float2(0.0, 0.0), a_period));
	const float b = Hash21(WrapPeriod(i + float2(1.0, 0.0), a_period));
	const float c = Hash21(WrapPeriod(i + float2(0.0, 1.0), a_period));
	const float d = Hash21(WrapPeriod(i + float2(1.0, 1.0), a_period));
	return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

// 13-tap deterministic 2-ring Gaussian-weighted hardware bilinear PCF roof/eave shelter visibility using
// Skylighting's all-weather top-down ZenithOcclusion map (11.4 cm/texel, PosAdjust-anchored, live during both rain
// and post-rain clear drying). Zero screen-space stipple noise, zero diagonal texel staircases, and slope/curb-safe
// vertical clearance (~48 cm flat, rising on ramps) so real eaves/canopies/carports shelter cleanly while curbs and
// sloped driveways never self-occlude.
float SampleRainExposureRaw(float3 a_relUnits, float3 a_normalWS, float a_unitsToM)
{
	if (WindAndFlags.z < 0.5)
		return 1.0;

	const float slopeLift = saturate(length(a_normalWS.xy)) * 20.0;
	const float3 sampleRel = a_relUnits + OccCamDeltaUnits.xyz + a_normalWS * 10.0 + float3(0.0, 0.0, 24.0 + slopeLift);
	const float4 p = float4(sampleRel, 1.0);
	const float occU = dot(OccRow0, p) * 0.5 + 0.5;
	const float occV = -dot(OccRow1, p) * 0.5 + 0.5;
	const float occZ = dot(OccRow2, p);

	const float edgeMargin = min(min(occU, 1.0 - occU), min(occV, 1.0 - occV));
	if (edgeMargin <= 0.015 || occZ <= 0.0 || occZ >= 1.0)
		return 1.0;

	// Physical windblown spray & splashback penumbra radius: 0.46 m in calm/post-rain air -> 0.68 m in gusty storm wind.
	const float windNorm = saturate(PuddleTiming.z / 12.0);
	const float radiusM = lerp(0.46, 0.68, windNorm);
	const float radiusUv = radiusM * (OccCamDeltaUnits.w / a_unitsToM);
	const float2 baseUv = float2(occU, occV);

	// Deterministic 13-tap 2-ring Gaussian disk (inner ring rotated 22.5 deg, outer ring rotated 11.25 deg) sampled
	// through hardware bilinear comparison PCF (52 sub-texel comparisons, zero stipple or axis aliasing).
	static const float2 kDiskOffsets[12] = {
		// Inner ring (r = 0.45, rotated 22.5 deg)
		float2(0.41575, 0.17221),
		float2(-0.17221, 0.41575),
		float2(-0.41575, -0.17221),
		float2(0.17221, -0.41575),
		// Outer ring (r = 1.00, rotated 11.25 deg)
		float2(0.98079, 0.19509),
		float2(0.55557, 0.83147),
		float2(-0.19509, 0.98079),
		float2(-0.83147, 0.55557),
		float2(-0.98079, -0.19509),
		float2(-0.55557, -0.83147),
		float2(0.19509, -0.98079),
		float2(0.83147, -0.55557)
	};

	float visSum = RainOcclusionDepth.SampleCmpLevelZero(OccCmpSamp, clamp(baseUv, 0.002, 0.998), occZ) * 2.0;
	[unroll] for (int i = 0; i < 4; ++i)
	{
		const float2 tapUv = clamp(baseUv + kDiskOffsets[i] * radiusUv, 0.002, 0.998);
		visSum += RainOcclusionDepth.SampleCmpLevelZero(OccCmpSamp, tapUv, occZ) * 1.35;
	}
	[unroll] for (int j = 4; j < 12; ++j)
	{
		const float2 tapUv = clamp(baseUv + kDiskOffsets[j] * radiusUv, 0.002, 0.998);
		visSum += RainOcclusionDepth.SampleCmpLevelZero(OccCmpSamp, tapUv, occZ) * 0.75;
	}
	const float occVis = visSum * (1.0 / 13.4);
	const float frustumWeight = smoothstep(0.015, 0.08, edgeMargin);
	return lerp(1.0, occVis, frustumWeight);
}

#	ifdef SURFACE_WETNESS_PUDDLES_PS
// Single expanding concentric raindrop ring layer.
float2 EvalConcentricRippleLayer(float2 a_uv, float a_time01, float a_weight, float2 a_distortOffset)
{
	if (a_weight <= 1e-4)
		return 0.0;
	const float2 uv = a_uv + a_distortOffset;
	const float4 rip = PuddleRainRippleTex.SampleLevel(LinearWrapSamp, uv, 0);
	// rip.rg = puddle_rain_ripple.dds (verified +R=+X, +G=+Y), rip.b = radial Gradient_D, rip.a = Temporal_Mask phase.
	const float t = frac(a_time01 + rip.a);
	const float fade = saturate(a_weight * 0.8 + 0.2 - t) * smoothstep(0.0, 0.05, t);
	const float phase = clamp((t - 1.0 + rip.b) * 25.0, 1.0, 5.0);
	const float wave = sin(phase * 3.14159265) * smoothstep(0.015, 0.09, rip.b);
	const float2 nXY = rip.rg * 2.0 - 1.0;
	return nXY * (fade * wave * a_weight);
}

// 4-layer concentric raindrop ripples + dual-panning wind ripples.
// Active strongly inside standing water pools and softly as thin-film rain splatter micro-shimmer on soaked flat ground.
float2 EvalPuddleRippleNormalXY(float2 a_worldM, float a_distM, float a_rainWeight, float a_windWeight)
{
	float2 totalXY = 0.0;

	// 1. 4-layer expanding raindrop ripples (driven by W6.2 rainRippleRate; fades smoothly when rain stops).
	const float rainRate = saturate(PuddleTiming.y);
	const float rainDistFade = 1.0 - smoothstep(20.0, 44.0, a_distM);
	const float rainStrength = PuddleParams.z * rainDistFade * a_rainWeight;
	[branch] if (rainRate > 0.005 && rainStrength > 1e-4)
	{
		// 4-layer harmonic tiling ratios (1.2, 0.8, 2.0, 1.0), speeds (1.00, 0.85, 0.95, 0.70), phases (0, 0.40, 0.45, 0.70),
		// activation thresholds (0, 0.25, 0.50, 0.70); uvBase = 0.38 maps the ~10 rings/tile texture to physical 13-33 cm
		// expanding concentric rings (matching day_puddle_mirror.jpg). DFComposite clamps reflection rays above horizon (>=0.03),
		// so physical capillary crest slope 0.72 reads crisply under overcast sky & night lamps with zero black outlines.
		const float2 uvBase = a_worldM * 0.38;
		const float distSample = PuddleWindTex.SampleLevel(LinearWrapSamp, uvBase * 0.8, 0).b;
		const float2 distortOff = (distSample - 0.5).xx * 0.003;
		const float4 t4 = frac((PuddleTiming.x * float4(1.0, 0.85, 0.95, 0.70) + float4(0.0, 0.40, 0.45, 0.70)) * 1.35);
		const float4 w4 = saturate((rainRate.xxxx - float4(0.0, 0.25, 0.50, 0.70)) * 4.0);

		float2 rainXY = 0.0;
		rainXY += EvalConcentricRippleLayer(uvBase * 1.2, t4.x, w4.x, distortOff);
		rainXY += EvalConcentricRippleLayer((uvBase + float2(0.7, 0.2)) * 0.8, t4.y, w4.y, distortOff);
		rainXY += EvalConcentricRippleLayer((uvBase + float2(0.5, 0.9)) * 2.0, t4.z, w4.z, distortOff);
		rainXY += EvalConcentricRippleLayer((uvBase + float2(0.8, 0.88)) * 1.0, t4.w, w4.w, distortOff);
		totalXY += rainXY * (0.72 * rainStrength);
	}

	// 2. Dual-panning wind ripples (driven by physical wind velocity, persists post-rain).
	const float windDistFade = 1.0 - smoothstep(20.0, 46.0, a_distM);
	const float windFactor = saturate(PuddleTiming.z / 10.0) * PuddleParams.w * windDistFade * a_windWeight;
	[branch] if (windFactor > 1e-4)
	{
		const float2 uvW = a_worldM * 0.80;
		const float2 nA = PuddleWindTex.SampleLevel(LinearWrapSamp, uvW + PuddleWindScroll.xy, 0).rg * 2.0 - 1.0;
		const float2 nB = PuddleWindTex.SampleLevel(LinearWrapSamp, uvW * float2(0.5, 1.0) + PuddleWindScroll.zw, 0).rg * 2.0 - 1.0;
		totalXY += (nA + nB) * (0.14 * windFactor);
	}

	return clamp(totalXY, -0.56, 0.56);
}

// Exact FO4 SphereMap view-normal encoder (inverse of FO4GBuffer::DecodeViewNormal & matching DFPrepass.hlsl).
// Sphere-map encodes the full sphere up to n.z <= 0.90 inside [0.013, 0.987] without distortion; clamping only near
// the +Z pole preserves true world normals on flat roads/floors when the camera pitches up (normalVS.z > 0).
float2 EncodeFO4ViewNormal(float3 a_normalView)
{
	const float nLenSq = dot(a_normalView, a_normalView);
	float3 n = (nLenSq > 1e-12) ? (a_normalView * rsqrt(nLenSq)) : float3(0.0, 0.0, -1.0);
	if (n.z > 0.90) {
		// Pin z = 0.90 on the unit sphere (xy radius = sqrt(1 - 0.81) = 0.43588989) without re-normalizing back to +Z pole.
		const float xyLenSq = dot(n.xy, n.xy);
		n.xy = (xyLenSq > 1e-8) ? (n.xy * (0.43588989 * rsqrt(xyLenSq))) : float2(0.43588989, 0.0);
		n.z = 0.90;
	}
	const float octZ = sqrt(max(n.z * -8.0 + 8.0, 1e-4));
	return n.xy / octZ + 0.5;
}
#	endif

// UE4 / Karis 2014 & Lazarov 2013 analytical GGX split-sum environment BRDF (Engine/Shaders/Private/BRDF.ush).
// Provides one exact, continuous physical water specular reflectance integral across all roughnesses (rough soil ->
// soaked pavement -> mirror puddles) with zero cliff transitions and true dielectric F0 = 0.0204 (n = 1.333).
float EvalWaterEnvBRDF(float a_roughness, float a_NdotV, float a_f0)
{
	const float4 c0 = float4(-1.0, -0.0275, -0.572, 0.022);
	const float4 c1 = float4(1.0, 0.0425, 1.04, -0.04);
	const float4 r = a_roughness * c0 + c1;
	const float a004 = min(r.x * r.x, exp2(-9.28 * a_NdotV)) * r.x + r.y;
	const float2 ab = float2(-1.04, 1.04) * a004 + r.zw;
	return saturate(a_f0 * ab.x + ab.y);
}

PSOutput PS_SurfaceWetnessImpl(VSOutput a_in)
{
	const int3 px = int3(a_in.Position.xy, 0);

	// 1. Early discard untouched pixels (skies, 1st-person weapons, hardware 0x80 actors/NPCs/robots, far geometry,
	//    undersides, roof-sheltered surfaces, and non-255 material classes).
	const float rawDepth = SceneDepth.Load(px);
	if (rawDepth >= 1.0 - 64.0 / 16777215.0 || FO4Depth::IsFirstPerson(rawDepth))
		discard;

	if (CamPosMod.w > 0.5) {
		const uint stencil = RawMainStencil.Load(px).y;
		if ((stencil & 0x80u) != 0u)
			discard;
	}

	// 2. Reconstruct camera-relative world position and view/world surface normal.
	const float2 screenUv = FO4Forward::ScreenUV(float3(a_in.Position.xy, rawDepth));
	const float3 viewPos = FO4Forward::Unproject(screenUv, FO4Depth::ProjectionDepth(rawDepth, false));
	const float3 relUnits = FrameBuffer::ViewToWorld(viewPos, true);
	const float unitsToM = max(WetnessTuning.w, 1e-6);
	const float distM = length(relUnits) * unitsToM;
	const float distFade = 1.0 - smoothstep(130.0, 220.0, distM);
	if (distFade <= 1e-4)
		discard;

	const float4 normalIn = GBufferNormalIn.Load(px);
	const float3 normalView = normalize(FO4GBuffer::DecodeViewNormal(normalIn.xy));
	const float3 normalWS = normalize(FrameBuffer::ViewToWorld(normalView, false));

	// 3. Surface orientation exposure: horizontal/sloped tops take full rain; undersides stay dry; vertical walls get
	//    restrained windward-biased dampness.
	const float undersideCutoff = smoothstep(-0.14, 0.06, normalWS.z);
	if (undersideCutoff <= 1e-4)
		discard;
	const float topExposure = smoothstep(-0.05, 0.48, normalWS.z);
	const float windward = saturate(dot(normalWS.xy, -WindAndFlags.xy));
	const float wallFactor = lerp(0.32, 0.56, windward);
	const float orientationFactor = lerp(wallFactor, 1.0, topExposure) * undersideCutoff;

	// 4. Smooth 13-tap hardware bilinear PCF zenith roof/eave shelter masking (fast early discard deep under roofs).
	const float rawOccVis = SampleRainExposureRaw(relUnits, normalWS, unitsToM);
	if (rawOccVis <= 1e-4)
		discard;

	// 5. Material class isolation (skin=5, eye=254, hair=1, Pip-Boy=4, foliage=253 pass through untouched).
	// Unified PBR surfaces (240..243) use metal-aware darkening and write clean WetPuddleMask (no slice=253 sentinel).
	const float4 ambientIn = GBufferAmbientIn.Load(px);
	const float matId = ambientIn.w * 255.0;
	const bool isUnifiedPbr = FO4PBR::IsPBRMaterial(ambientIn.w);
	if (!isUnifiedPbr && abs(matId - 255.0) > 0.5)
		discard;

	// 6. Unified World-Locked Macro Topography & Staged Spatial Wetting/Drying (Lagarde 2012 Water Drop 2a/3a):
	//    One shared pure-ALU 16 m S-curve warped 20 m + 10 m topography (5120 m exact wraps -> zero 3-MRT <-> 4-MRT
	//    transition pop) governs BOTH patchy dampness breakup (0 < baseWet < 0.90) AND standing macro puddle bands:
	//    deep troughs & dark concrete seams wet FIRST and dry LAST; high sun-exposed ridges dry back to dry matte first;
	//    at full steady rain (baseWet -> 1), 100% of exposed ground stays continuously soaked.
	const float3 worldM = CamPosMod.xyz + relUnits * unitsToM;
	const float2 noiseCoord = worldM.xy + normalWS.xy * worldM.z * 0.35;
	const float nCoarse = ValueNoise2DPeriodic(noiseCoord * 0.125, 640.0);
	const float nDetail = ValueNoise2DPeriodic(noiseCoord * 0.5 + 17.3, 2560.0);
	const float patchVar = (nCoarse * 0.65 + nDetail * 0.35);

	const float4 albedoIn = GBufferAlbedoIn.Load(px);
	const float4 envIn = GBufferEnvIn.Load(px);
	const float albedoLum = dot(albedoIn.rgb, float3(0.2126, 0.7152, 0.0722));
	const float seamHint = 1.0 - saturate(albedoLum * 2.2);

	// World-locked multi-scale capillary & wind-splash edge breakup strictly confined to the drip-line penumbra
	// (zero overhead in open rain where rawOccVis >= 0.999, strictly zero leak deep under roofs where rawOccVis == 0).
	float rainExposure = rawOccVis;
	[branch] if (rawOccVis < 0.999)
	{
		const float nDrift = ValueNoise2DPeriodic(worldM.xy * 0.625 + float2(4.1, 9.3), 3200.0);
		const float nSplash = ValueNoise2DPeriodic(worldM.xy * 2.0 + float2(13.7, 2.9), 10240.0);
		const float nPore = ValueNoise2DPeriodic(worldM.xy * 6.0 + float2(7.3, 19.1), 30720.0);
		const float edgeNoise = (nDrift * 0.44 + nSplash * 0.36 + nPore * 0.20 - 0.5) * 2.0 + (seamHint - 0.35) * 0.42;
		const float penumbra = rawOccVis * (1.0 - rawOccVis) * 4.0;
		rainExposure = saturate(rawOccVis + edgeNoise * 0.32 * penumbra);
		if (rainExposure <= 1e-4)
			discard;
	}

	const float baseWet = saturate(WetnessState.x * WetnessState.w);
	const float flatSlope = smoothstep(0.88, 0.985, normalWS.z);
	const float invPuddleScale = 1.0 / max(PuddleParams.y, 0.25);
	const float2 scaledM = worldM.xy * invPuddleScale;
	const float dryMetallic = isUnifiedPbr ? saturate(ambientIn.y) : 0.0;
	const float dryMatAO = isUnifiedPbr ? saturate(ambientIn.z) : 1.0;
	const float dryF0 = isUnifiedPbr ? FO4PBR::DecodeDielectricF0(envIn.x) : 0.04;
	const float dryLinRough = isUnifiedPbr ? clamp(ambientIn.x, 0.04, 1.0) : saturate(1.0 - ambientIn.x);
	const float dryGloss = isUnifiedPbr ? saturate(1.0 - dryLinRough) : ambientIn.x;
	const float drySpec = isUnifiedPbr ? saturate(dryF0 * 5.0) : ambientIn.y;
	const float chromeGuard = isUnifiedPbr ? saturate(1.0 - dryMetallic * 1.15) : saturate(1.0 - max(drySpec - 0.55, 0.0) * 3.5);
	const float metalGuard = isUnifiedPbr ? saturate(1.0 - dryMetallic) : saturate(1.0 - max(drySpec - 0.42, 0.0) * 2.8);
	// Lagarde 2012: Coarse porous soil/dirt/gravel (FO4 terrain writes dryGloss ~ 0.10-0.42 -> dryLinRough 0.58-0.90)
	// absorbs water deeply and stays damp matte-satin; paved concrete/asphalt/wood/metal reach continuous wet sheen.
	const float roughSubstrate = smoothstep(0.58, 0.90, dryLinRough) * metalGuard;

#	ifdef SURFACE_WETNESS_PUDDLES_PS
	const float puddleLevel = WetnessState.y * PuddleParams.x;
	const float puddleDistFade = 1.0 - smoothstep(85.0, 155.0, distM);
	// Standing water pools & raindrop ripples emerge smoothly outside the inner capillary-damp eave fringe,
	// yielding a natural 3-stage transition: dry -> matte dark-damp capillary rim -> glossy wet film -> pooled mirror + ripples.
	const float puddleExposure = smoothstep(0.36, 0.86, rainExposure);
	const float puddleGate = flatSlope * puddleDistFade * puddleExposure * smoothstep(0.02, 0.14, puddleLevel) * chromeGuard;
	const bool needMacroTopo = (flatSlope > 1e-4) && (baseWet < 0.999 || puddleGate > 1e-4);
#	else
	// At baseWet >= 0.999, smoothstep(dryOrder*0.44, dryOrder*0.44 + 0.56, baseWet) == 1.0 identically for all dryOrder,
	// so C1-only steady rain skips all 4 quintic lattice noise evaluations at zero visual difference.
	const bool needMacroTopo = (flatSlope > 1e-4) && (baseWet < 0.999);
#	endif

	float macroTopography = patchVar;
	[branch] if (needMacroTopo)
	{
		// Sweeping S-curve domain warp (16 m -> exact 320 wraps in 5120 m, +/-4 m) + broad swells (20 m -> 256 wraps,
		// 10 m -> 512 wraps): 1-2 cohesive macro bands per street with zero cluttered small noise puddles.
		const float warpPeriod = max(round(320.0 * invPuddleScale), 1.0);
		const float2 warpOff = float2(
								   ValueNoise2DPeriodicQuintic(scaledM * (1.0 / 16.0) + float2(3.1, 7.4), warpPeriod) - 0.5,
								   ValueNoise2DPeriodicQuintic(scaledM * (1.0 / 16.0) + float2(19.7, 11.2), warpPeriod) - 0.5) *
		                       8.0;
		const float2 warpedM = scaledM + warpOff;
		const float broadPeriod = max(round(256.0 * invPuddleScale), 1.0);
		const float secPeriod = max(round(512.0 * invPuddleScale), 1.0);
		const float nBroad = ValueNoise2DPeriodicQuintic(warpedM * (1.0 / 20.0), broadPeriod);
		const float nSec = ValueNoise2DPeriodicQuintic(warpedM * (1.0 / 10.0) + float2(5.3, 2.9), secPeriod);
		macroTopography = nBroad * 0.74 + nSec * 0.26;
	}

	const float macroRank = saturate((macroTopography - 0.30) / 0.44);
	const float wetRank = saturate(lerp(patchVar, macroRank * 0.72 + patchVar * 0.28, flatSlope) + seamHint * 0.14);
	const float dryOrder = 1.0 - wetRank;  // 0 = low troughs & dark seams (wet first / dry last); 1 = exposed high ridges
	const float spatialSpread = 0.44;
	const float shapedBaseWet = smoothstep(dryOrder * spatialSpread, dryOrder * spatialSpread + (1.0 - spatialSpread), baseWet);
	float wet = saturate(shapedBaseWet * orientationFactor * rainExposure * distFade);

#	ifdef SURFACE_WETNESS_PUDDLES_PS
	// 7. Continuous Wet-Sheet + Sweeping Macro Water-Band Field (Scheme A: Cyberpunk 2077 / Need for Speed / modern wet-surface
	//    true inverted polarity at 150-160 m macro scale):
	//    Reuses the exact shared macroTopography above plus puddle_mask in verified inverted
	//    heightmap polarity (1 - tex) at 160 m mip 2.5 and dark road seam coupling.
	//    Staged drying physics: thin continuous wet-sheet (sheetFloor) requires active surface film wetness (baseWet)
	//    so open pavement evaporates FIRST, leaving deeper pooled mirror bands (deepPool) shrinking naturally inside
	//    dark capillary damp halos (poolRim) across drying concrete before vanishing cleanly at puddleLevel -> 0.
	float poolRim = 0.0;
	float wetSheet = 0.0;
	float deepPool = 0.0;
	// Paved asphalt/concrete/wood/metal (dryLinRough <= 0.78) form ONE unified continuous wet sheet;
	// loose porous dirt/gravel/grass (dryLinRough >= 0.78-0.94) drains into soil pores (keeps V111 hillside dark damp matte).
	const float porousSoil = smoothstep(0.78, 0.94, dryLinRough) * metalGuard;
	const float hardSurface = saturate(1.0 - porousSoil);

	[branch] if (puddleGate > 1e-4)
	{
		// puddle_mask verified heightmap polarity (1 - tex: dark=valleys, bright=protruding stone)
		// at 160 m (32 exact wraps in 5120 m, matching ~150 m macro scale) and mip 2.5 for feathery stone edges.
		const float erInverted = 1.0 - PuddleMaskTex.SampleLevel(LinearWrapSamp, scaledM * (1.0 / 160.0), 2.5).r;
		const float macroField = macroTopography + (erInverted - 0.87) * 0.14;
		const float seamBias = seamHint * 0.045;

		// Calibrated to unbiased 512 m quantiles of macroField (p25=0.40, p50=0.53, p75=0.65, p85=0.71):
		//   puddleLevel=1.0 -> ~68% grand sweeping deep mirror bands + ~32% unified sleek wet sheet on hard roads;
		//   puddleLevel=0.8 -> ~55% sweeping post-rain mirror sheets; loose porous dirt (+0.24) stays drained & matte.
		const float puddleThresh = lerp(0.72, 0.44, saturate(puddleLevel)) - max(puddleLevel - 1.0, 0.0) * 0.14 + porousSoil * 0.24;
		const float heightAbove = macroField + seamBias - puddleThresh;

		poolRim = smoothstep(-0.24, 0.06, heightAbove) * puddleGate;
		deepPool = smoothstep(-0.14, 0.14, heightAbove) * puddleGate;
		// Continuous wet-sheet floor unites exposed flat hard pavement while rain-soaked, then evaporates FIRST along
		// with baseWet after rain stops so deeper macro mirror bands shrink cleanly out of drying matte pavement.
		const float sheetFilmGate = smoothstep(0.18, 0.74, baseWet);
		const float sheetFloor = 0.56 * saturate(puddleLevel) * sheetFilmGate * hardSurface * puddleGate;
		wetSheet = saturate(max(deepPool, sheetFloor));

		// Capillary damp halo keeps shrinking post-rain puddles naturally seated in dark damp concrete.
		wet = max(wet, poolRim * 0.78);
	}

	if (wet <= 1e-4 && wetSheet <= 1e-4)
		discard;
#	else
	const float poolRim = 0.0;
	const float wetSheet = 0.0;
	const float deepPool = 0.0;
	if (wet <= 1e-4)
		discard;
#	endif

	PSOutput o;
	o.Albedo = albedoIn;
	o.Ambient = ambientIn;
	o.Environment = envIn;
#	ifdef SURFACE_WETNESS_PUDDLES_PS
	o.Normal = normalIn;
#	endif

	// 8. Continuous Normal Leveling + Rain/Wind Ripples -> kGBufferNormal (SV_Target3):
	//    - Flat hard rain-soaked roads receive cohesive soft normal leveling & continuous subtle raindrop ripples across
	//      the entire wet sheet, gliding seamlessly into crisp full-clarity concentric ripples & wind ripples in deep bands.
	float3 finalNormalView = normalView;
#	ifdef SURFACE_WETNESS_PUDDLES_PS
	const float flatHorizontal = smoothstep(0.76, 0.96, normalWS.z);
	// Smooth puddleLevel ramp ensures zero 1-frame ripple jump when switching 3-MRT -> 4-MRT at puddleWetness = 0.002.
	const float thinFilmSplatter = wet * flatHorizontal * hardSurface * smoothstep(0.15, 0.85, PuddleTiming.y) *
	                               smoothstep(0.01, 0.12, puddleLevel) * 0.25;
	// Legible balanced concentric raindrop ripples across the entire rain-drenched wet sheet (~0.55) rising smoothly
	// to full 1.00 clarity inside sweeping deep mirror bands; zero ripples when rain stops (rainRippleRate == 0).
	const float rainRippleWeight = max(thinFilmSplatter, saturate(wetSheet * 0.92 + deepPool * 0.45));
	// Wind-driven capillary ripples physically form only on pooled standing water (never on thin damp asphalt film,
	// preventing high-frequency bumpy orange-peel shimmer on textured wet concrete).
	const float windRippleWeight = deepPool;
	[branch] if (wetSheet > 1e-4 || thinFilmSplatter > 1e-4)
	{
		const float2 rippleXY = EvalPuddleRippleNormalXY(worldM.xy, distM, rainRippleWeight, windRippleWeight);
		const float flattenWeight = saturate(wetSheet * 0.76 + deepPool * 0.24);
		const float3 leveledWS = normalize(lerp(normalWS, float3(0.0, 0.0, 1.0), flattenWeight));
		const float3 rippledWS = normalize(leveledWS + float3(rippleXY.x, rippleXY.y, 0.0));
		finalNormalView = normalize(FrameBuffer::WorldToView(rippledWS, false));
		o.Normal.xy = EncodeFO4ViewNormal(finalNormalView);
	}
#	endif

	// 9. Unified Continuous Wetness Optics (Lagarde 2012/2013 + Karis 2014 EnvBRDFApprox):
	//    - One single physical water dielectric (n = 1.333 -> F0 = 0.0204; VanillaPBR BaseF0Multiplier = 0.2 -> spec ~ 0.11)
	//      and one continuous GGX split-sum EnvBRDF integral driven solely by surface roughness (zero artificial pow-3
	//      Fresnel cliff, zero two-model brightness jump):
	//        * Lagarde 2012 staged porous wetting/drying: internal pores absorb water FIRST (diffuse darkening leads,
	//          saturating around wet ~ 0.58) before liquid film builds up sheen (gloss ramps smoothly 0.20..0.90);
	//          during drying, shiny film evaporates FIRST leaving rich dark-damp matte concrete before lightening dry!
	const float clearCoatSeal = (isUnifiedPbr && FO4PBR::IsClearCoat(ambientIn.w)) ? saturate(albedoIn.a) : 0.0;
	const float porosity = saturate((dryLinRough - 0.08) / 0.48) * metalGuard * (1.0 - clearCoatSeal) * WetnessTuning.z;

	const float glossScale = WetnessTuning.y;
	const float topFilmGloss = lerp(0.78, 0.42, roughSubstrate);
	const float wallFilmGloss = lerp(0.64, 0.38, roughSubstrate);
	const float targetFilmGloss = lerp(wallFilmGloss, topFilmGloss, topExposure);
	const float poreSat = saturate(wet / max(lerp(1.0, 0.58, porosity), 0.35));
	const float filmStart = 0.20 * porosity;
	const float filmEnd = lerp(1.0, 0.90, porosity);
	const float filmSat = smoothstep(filmStart, filmEnd, wet);
	const float filmBlend = saturate(filmSat * glossScale);
	float wetGloss = lerp(dryGloss, max(dryGloss, targetFilmGloss), filmBlend);
	wetGloss = lerp(wetGloss, max(wetGloss, 0.94), saturate(max(wetSheet * 0.90, poolRim * 0.25)));
	wetGloss = lerp(wetGloss, 0.985, deepPool);

	// VanillaPBR BaseF0Multiplier = 0.2 -> physical water F0 = 0.0204 corresponds to GBufferAmbient.y = 0.102-0.12
	// (Water dielectric F0 = 0.020 corresponds to IOR n=1.333, NOT FO4's 0.20*spec scale).
	const float topFilmSpec = lerp(0.115, 0.075, roughSubstrate);
	const float wallFilmSpec = lerp(0.095, 0.065, roughSubstrate);
	const float targetFilmSpec = lerp(wallFilmSpec, topFilmSpec, topExposure);
	float wetSpec = lerp(drySpec, max(drySpec, targetFilmSpec), filmBlend);
	wetSpec = lerp(wetSpec, max(wetSpec, 0.12), wetSheet);
	o.Ambient.x = wetGloss;
	o.Ambient.y = wetSpec;

	const float3 viewDirView = normalize(-viewPos);
	const float NdotV = saturate(dot(finalNormalView, viewDirView));
	const float waterRough = pow(saturate(1.0 - wetGloss), 1.5);

	// Exact physical water dielectric F0 = ((1.333 - 1) / (1.333 + 1))^2 = 0.0204 integrated via GGX EnvBRDFApprox.
	const float envBrdf = EvalWaterEnvBRDF(waterRough, NdotV, 0.0204);

	// Micro-grain shadowing on coarse porous soil suppresses grazing washout until standing water floods the pores.
	const float filmMicroMask = lerp(1.0, lerp(0.82, 0.28, roughSubstrate), porosity);
	const float microMask = lerp(filmMicroMask, 1.0, wetSheet);
	const float surfWeight = lerp(0.35, 1.0, topExposure);
	const float desiredReflect = envBrdf * microMask * surfWeight * max(filmBlend, wetSheet);

	// Porous darkening on soaked surfaces (leads wetting / lingers during drying) + pure Fresnel transmission (1 - F).
	const float3 safeAlbedo = max(albedoIn.rgb, 1e-4);
	const float3 satDark = max(pow(safeAlbedo, 1.50), safeAlbedo * 0.44);
	const float3 wetDarkAlbedo = lerp(satDark, safeAlbedo * 0.40, 0.48);
	const float darkenBlend = saturate(max(poreSat, wetSheet) * porosity * WetnessTuning.x);
	float3 finalAlbedo = lerp(albedoIn.rgb, wetDarkAlbedo, darkenBlend);
	const float waterTransmission = 1.0 - saturate(desiredReflect);
	finalAlbedo *= lerp(1.0, waterTransmission, max(filmBlend * 0.45, wetSheet));
	o.Albedo.rgb = finalAlbedo;

	// 10. Single Unified Reflection Output:
	//     - Unified PBR (240..243): writes physical linear Roughness, attenuated Metallic under standing water,
	//       preserved MaterialAO, water-blended DielectricF0, and clean WetPuddleMask in o.Environment.w (no sentinel!).
	//     - Legacy 255: preserves Stage C1/C2 slice=253 sentinel until Phase P1 sign-off.
	[branch] if (isUnifiedPbr)
	{
		o.Ambient.x = clamp(1.0 - wetGloss, 0.04, 1.0);
		o.Ambient.y = dryMetallic * (1.0 - deepPool * 0.85);
		o.Ambient.z = dryMatAO;
		o.Ambient.w = ambientIn.w;
		const float finalF0 = lerp(dryF0, 0.0204, saturate(max(filmBlend * 0.85, wetSheet)));
		o.Environment.x = FO4PBR::EncodeDielectricF0(finalF0);
#	ifdef SURFACE_WETNESS_PUDDLES_PS
		const float puddleMask = saturate(max(wetSheet * 0.72 + deepPool * 0.42, filmBlend * 0.35));
#	else
		const float puddleMask = saturate(filmBlend * 0.35);
#	endif
		o.Environment.w = max(envIn.w, puddleMask);
	}
	else
	{
		const float glossFactor = max(wetSpec * 3.0 * sqrt(saturate(wetGloss - 0.3)), 0.08);
		const float targetEnvScale = clamp(desiredReflect / glossFactor, 0.0, 3.2);
		const float targetMatZ = sqrt(targetEnvScale * 0.02);

		if (WindAndFlags.w > 0.5 && chromeGuard > 0.25 && max(filmBlend, wetSheet) > 0.01) {
			o.Environment.y = 254.0 / 255.0;
			o.Environment.w = 1.0;
			o.Environment.z = targetMatZ;
#	ifdef SURFACE_WETNESS_PUDDLES_PS
			// Progressive continuous HDR SSR: soft ~0.40 reflections flow across the whole wet sheet and ramp cleanly to
			// 1.00 full mirror clarity inside sweeping deeper water bands (zero isolated SSR patches).
			o.Environment.x = max(envIn.x, saturate(wetSheet * 0.72 + deepPool * 0.42));
#	endif
		} else if (targetMatZ > envIn.z + 1e-4) {
			o.Environment.z = targetMatZ;
			if (envIn.y < 0.5 / 255.0) {
				o.Environment.y = 1.0 / 255.0;
				o.Environment.w = 1.0;
			}
		}
	}

	return o;
}

#	ifdef SURFACE_WETNESS_PUDDLES_PS
PSOutput PS_SurfaceWetnessPuddles(VSOutput a_in)
{
	return PS_SurfaceWetnessImpl(a_in);
}
#	else
PSOutput PS_SurfaceWetness(VSOutput a_in)
{
	return PS_SurfaceWetnessImpl(a_in);
}
#	endif
#endif
