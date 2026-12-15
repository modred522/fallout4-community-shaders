// Physically based deferred surface wetness layer (Stage C1):
//   - Runs once per wet outdoor frame immediately after DeferredPrePass, updating FO4's GBuffer MRTs
//     (kGBufferAlbedoSpecular, kGBufferAmbient, kGBufferEnvironment) so every downstream pass — DFLight sun/moon,
//     LightLimitFix clustered local lights, ISSSLR screen-space reflections, VanillaPBR GGX and DynamicCubemaps live
//     sky reflections — responds automatically from a single physical model.
//   - Physical optics (Sébastien Lagarde 2012/2013 "Water drop 3b: Physically based wet surfaces"; aligned with
//     UE 5.6 Easy Rain 5.6 MF_EasyRain_Puddles Wet Surface Darkening = 0.25 sRGB & Water Specular = 0.25 -> F0 = 0.02):
//       * Porosity inferred from dry microsurface roughness & low F0 (absorbent asphalt/dirt/masonry/wood darken
//         richly while smooth paint and bare metals keep their dry albedo & metallic specular reflectance).
//       * Thin dielectric water film (n = 1.333 -> F0 = 0.0204) lowers roughness toward a damp-sheen target (reserving
//         mirror roughness 0.02-0.05 for Stage C2 standing puddles) and adds grazing-angle Schlick Fresnel reflection.
//       * Soft 9-tap circular PCF sampling of FO4's kRainOcclusion depth map with per-frame camera-origin delta
//         compensation produces organic ~35-50 cm damp drip zones under roof eaves while keeping shelters dry.
//       * Strict isolation: skies, 1st-person weapons, hardware 0x80 character stencil (player/NPCs/robots), skin
//         (class 5), eyes (class 254), hair (class 1) and Pip-Boy (class 4) are passed through untouched.

#include "FO4/Depth.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/ForwardPosition.hlsli"
#include "FO4/GBuffer.hlsli"

cbuffer SurfaceWetnessCB : register(b0)
{
	float4 Viewport;          // xy GBuffer dims (px), zw 1 / GBuffer dims (px)
	float4 WetnessState;      // x surfaceWetness [0..1], y puddleWetness [0..1], z rainIntensity [0..1], w strengthScale
	float4 WetnessTuning;     // x darkeningScale, y glossinessScale, z porosityScale, w unitsToM (1/70)
	float4 WindAndFlags;      // xy unit horizontal wind direction, z hasRainOcclusion (0/1), w hasLiveCubemap (0/1)
	float4 CamPosMod;         // xyz camera world pos mod 1024 m, w hasMainStencil (0/1)
	float4 OccCamDeltaUnits;  // xyz (curCamOrigin - occCamOrigin) in world units, w occTexelSize (1/512)
	float4 OccRow0;           // RE::Precipitation::GetOcclusionMatrix() row 0
	float4 OccRow1;           // row 1
	float4 OccRow2;           // row 2
	float4 Reserved;          // reserved for Stage C2 (puddles & ripples)
};

struct VSOutput
{
	float4 Position : SV_Position;
	float2 UV : TEXCOORD0;
};

#ifdef SURFACE_WETNESS_VS
VSOutput VS_SurfaceWetness(uint a_vertexId : SV_VertexID)
{
	VSOutput o;
	const float2 uv = float2((a_vertexId << 1u) & 2u, a_vertexId & 2u);
	o.UV = uv;
	o.Position = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
	return o;
}
#endif

#ifdef SURFACE_WETNESS_PS
Texture2D<float> SceneDepth : register(t0);
Texture2D<float4> GBufferAlbedoIn : register(t1);
Texture2D<float4> GBufferNormalIn : register(t2);
Texture2D<float4> GBufferAmbientIn : register(t3);
Texture2D<float4> GBufferEnvIn : register(t4);
Texture2D<float> RainOcclusionDepth : register(t5);
Texture2D<uint2> RawMainStencil : register(t6);
SamplerState PointClampSamp : register(s0);

struct PSOutput
{
	float4 Albedo : SV_Target0;
	float4 Ambient : SV_Target1;
	float4 Environment : SV_Target2;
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

// 5-tap IGN-rotated circular PCF roof-shelter visibility using FO4's kRainOcclusion depth map with camera-delta
// compensation. Returns 1.0 in open rain, 0.0 deep under roofs/porches/bridges, and a soft ~35-50 cm drip edge.
float InterleavedGradientNoise(float2 a_px)
{
	return frac(52.9829189 * frac(dot(a_px, float2(0.06711056, 0.00583715))));
}

float SampleRainExposure(float3 a_relUnits, float3 a_normalWS, float2 a_px)
{
	if (WindAndFlags.z < 0.5)
		return 1.0;
	// Bias slightly outward along surface normal & upward (~4.5 cm) to prevent self-occlusion acne on flat roofs/walls.
	const float3 sampleRel = a_relUnits + OccCamDeltaUnits.xyz + a_normalWS * 3.0 + float3(0.0, 0.0, 3.0);
	const float4 p = float4(sampleRel, 1.0);
	const float occU = dot(OccRow0, p) * 0.5 + 0.5;
	const float occV = -dot(OccRow1, p) * 0.5 + 0.5;
	const float occZ = dot(OccRow2, p);

	// Smoothly hand off to outdoor visibility near the ~100 m kRainOcclusion frustum edge (zero box seams).
	const float edgeMargin = min(min(occU, 1.0 - occU), min(occV, 1.0 - occV));
	if (edgeMargin <= 0.01)
		return 1.0;

	const float ang = InterleavedGradientNoise(a_px) * 6.2831853;
	float s, c;
	sincos(ang, s, c);
	const float2 r0 = float2(c, s);
	const float2 r1 = float2(-s, c);
	const float radiusUv = OccCamDeltaUnits.w * 1.9;  // ~1.9 texels (~38 cm physical windblown drip edge under eaves)

	const float2 offsets[5] = {
		float2(0.0, 0.0),
		r0 * radiusUv,
		-r0 * radiusUv,
		r1 * radiusUv,
		-r1 * radiusUv
	};
	float visSum = 0.0;
	[unroll] for (int i = 0; i < 5; ++i)
	{
		const float2 tapUv = clamp(float2(occU, occV) + offsets[i], 0.002, 0.998);
		const float occDepth = RainOcclusionDepth.SampleLevel(PointClampSamp, tapUv, 0).x;
		// Smooth depth ramp over ~0.0025 occlusion depth (~25-35 cm vertical clearance) avoids harsh binary bands.
		visSum += 1.0 - smoothstep(occDepth + 0.0008, occDepth + 0.0032, occZ);
	}
	const float occVis = visSum * 0.2;
	const float frustumWeight = smoothstep(0.01, 0.06, edgeMargin);
	return lerp(1.0, occVis, frustumWeight);
}

PSOutput PS_SurfaceWetness(VSOutput a_in)
{
	const int3 px = int3(a_in.Position.xy, 0);

	// 1. Early discard untouched pixels (skies, 1st-person weapons, hardware 0x80 actors/NPCs/robots, far geometry,
	//    undersides, roof-sheltered surfaces, and non-255 material classes) so destination GBuffer MRTs are untouched
	//    with zero wasted MRT bandwidth.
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

	const float3 normalView = normalize(FO4GBuffer::DecodeViewNormal(GBufferNormalIn.Load(px).xy));
	const float3 normalWS = normalize(FrameBuffer::ViewToWorld(normalView, false));

	// 3. Surface orientation exposure: horizontal/sloped tops take full rain; undersides stay dry; vertical walls get
	//    restrained windward-biased dampness (wind blows along +WindAndFlags.xy, so walls facing -wind catch more rain).
	const float undersideCutoff = smoothstep(-0.14, 0.06, normalWS.z);
	if (undersideCutoff <= 1e-4)
		discard;
	const float topExposure = smoothstep(-0.05, 0.48, normalWS.z);
	const float windward = saturate(dot(normalWS.xy, -WindAndFlags.xy));
	const float wallFactor = lerp(0.32, 0.56, windward);
	const float orientationFactor = lerp(wallFactor, 1.0, topExposure) * undersideCutoff;

	// 4. Soft 5-tap IGN-rotated kRainOcclusion roof/eave shelter masking.
	const float rainExposure = SampleRainExposure(relUnits, normalWS, a_in.Position.xy);
	if (rainExposure <= 1e-4)
		discard;

	// 5. Material class isolation (skin=5, eye=254, hair=1, Pip-Boy=4 pass through untouched).
	const float4 ambientIn = GBufferAmbientIn.Load(px);
	const float matId = ambientIn.w * 255.0;
	if (abs(matId - 255.0) > 0.5)
		discard;

	// 6. World-locked macro drying/wetting breakup (2-octave periodic seamless world noise so roads & walls dry unevenly
	//    with zero seams across the 1024 m wrap period: 1024 * 0.125 = 128, 1024 * 0.5 = 512).
	const float3 worldM = CamPosMod.xyz + relUnits * unitsToM;
	const float2 noiseCoord = worldM.xy + normalWS.xy * worldM.z * 0.35;
	const float nCoarse = ValueNoise2DPeriodic(noiseCoord * 0.125, 128.0);
	const float nDetail = ValueNoise2DPeriodic(noiseCoord * 0.5 + 17.3, 512.0);
	const float patchVar = (nCoarse * 0.65 + nDetail * 0.35);  // [0..1]
	// Stronger patchiness while partially wet/drying; converges smoothly to uniform saturation at full downpour.
	const float baseWet = saturate(WetnessState.x * WetnessState.w);
	const float patchMod = lerp(0.76 + 0.42 * patchVar, 0.90 + 0.16 * patchVar, baseWet);
	const float wet = saturate(baseWet * orientationFactor * rainExposure * distFade * patchMod);
	if (wet <= 1e-4)
		discard;

	const float4 albedoIn = GBufferAlbedoIn.Load(px);
	const float4 envIn = GBufferEnvIn.Load(px);

	PSOutput o;
	o.Albedo = albedoIn;
	o.Ambient = ambientIn;
	o.Environment = envIn;

	// 7. Lagarde (2012/2013) + Easy Rain 5.6 physically based surface wetness optics:
	//    (a) Porosity inferred from linear dry roughness (1 - dryGloss; Lagarde 2012/2013) & low dielectric F0 so FO4's
	//        weathered concrete/asphalt/wood/brick (dryGloss ~ 0.15..0.55) soak richly while glossy paint & metals do not.
	const float dryGloss = ambientIn.x;
	const float drySpec = ambientIn.y;
	const float dryLinRough = saturate(1.0 - dryGloss);
	const float metalGuard = saturate(1.0 - max(drySpec - 0.38, 0.0) * 2.6);
	const float porosity = saturate((dryLinRough - 0.18) / 0.42) * metalGuard * WetnessTuning.z;

	//    (b) Porous albedo darkening: water in micro-pores reduces air-solid index contrast (n 1.0 -> 1.333), increasing
	//        internal absorption & chromatic saturation (Lagarde 2012/2013 measured ~0.38-0.48 linear reflectance on wet
	//        concrete/asphalt/masonry; Easy Rain MF_EasyRain_Puddles Wet Surface Darkening = 0.25 sRGB ~ 0.52 linear).
	//        Flooring pow() by albedo*0.44 prevents dark green grass/foliage from crushing to pitch black.
	const float3 safeAlbedo = max(albedoIn.rgb, 1e-4);
	const float3 satDark = max(pow(safeAlbedo, 1.55), safeAlbedo * 0.44);
	const float3 wetDarkAlbedo = lerp(satDark, safeAlbedo * 0.40, 0.50);
	const float darkenBlend = saturate(wet * porosity * WetnessTuning.x);
	o.Albedo.rgb = lerp(albedoIn.rgb, wetDarkAlbedo, darkenBlend);

	//    (c) Thin dielectric water-film smoothing (reserving mirror smoothness 0.94-0.98 for Stage C2 standing puddles).
	const float glossScale = WetnessTuning.y;
	const float targetWetGloss = lerp(0.66, 0.83, topExposure);
	const float filmBlend = saturate(wet * glossScale);
	const float wetGloss = lerp(dryGloss, max(dryGloss, targetWetGloss), filmBlend);

	//        Water dielectric reflectance (n = 1.333 -> F0 = 0.0204; VanillaPBR BaseF0Multiplier = 0.2 -> spec ~ 0.14..0.22).
	const float targetWetSpec = lerp(0.14, 0.22, topExposure);
	const float wetSpec = lerp(drySpec, max(drySpec, targetWetSpec), filmBlend);
	o.Ambient.x = wetGloss;
	o.Ambient.y = wetSpec;

	//    (d) Energy-conserving grazing-angle Schlick Fresnel (n=1.333, F0=0.0204) rough-water sky reflection:
	//        * 2/PI (~0.637) hemispherical radiance conversion matches FO4 DFComposite's LiveAmbient scale while keeping
	//          steep downward views deeply saturated (~0.8% reflection) and grazing wet asphalt/concrete visibly reflecting
	//          cool sky/cloud luminance (~18-24% of sky, never chalk-white).
	//        * Micro-aggregate grazing masking (0.72 on rough porous asphalt/dirt) + vertical wall damping (0.32) keeps
	//          vertical masonry damp-matte like real wet brick walls.
	//        * Sharp screen-space mirror SSR (o.Environment.x) is intentionally reserved for Stage C2 standing puddles.
	const float3 viewDirView = normalize(-viewPos);
	const float NdotV = saturate(dot(normalView, viewDirView));
	const float wetRough = pow(2.0 / (exp2(10.0 * wetGloss + 1.0) + 2.0), 0.25);
	const float fresnelMax = max(1.0 - wetRough * 0.95, 0.0204);
	const float fresnel = 0.0204 + (fresnelMax - 0.0204) * pow(1.0 - NdotV, 5.0);
	const float microMask = lerp(1.0, 0.72, porosity);
	const float surfWeight = lerp(0.32, 1.0, topExposure);

	// Invert DFComposite's reflection weight (glossFactor * envScale) so effective reflection equals physical Fresnel*(2/PI).
	const float glossFactor = max(wetSpec * 3.0 * sqrt(saturate(wetGloss - 0.3)), 0.08);
	const float desiredReflect = fresnel * (2.0 / 3.14159265) * microMask * surfWeight * filmBlend;
	const float targetEnvScale = clamp(desiredReflect / glossFactor, 0.0, 1.8);
	const float targetMatZ = sqrt(targetEnvScale * 0.02);

	if (targetMatZ > envIn.z + 1e-4) {
		o.Environment.z = targetMatZ;
		if (envIn.y < 0.5 / 255.0) {
			// Route originally un-mapped surfaces (asphalt, dirt, wood, concrete) to DFComposite's pure physical
			// GGX-prefiltered DynamicCubemaps water-film branch (slice sentinel 254/255) when active.
			o.Environment.y = WindAndFlags.w > 0.5 ? (254.0 / 255.0) : (1.0 / 255.0);
			o.Environment.w = 1.0;
		}
	}

	return o;
}
#endif
