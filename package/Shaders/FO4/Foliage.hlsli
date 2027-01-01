// SPDX-License-Identifier: GPL-3.0-only
// Phase F1-F2 Next-Gen Foliage Optics, GrassLighting & Physical Spring-Damper Bend Field:
// - UE 5.7 TwoSidedBxDF energy-conserving wrapped diffuse + GGX forward-scattering leaf transmission
//   (UE 5.7 Engine/Shaders/Private/ShadingModels.ush + Steve McAuley 2011 wrapped diffuse).
// - Per-pixel BC7 _s.B LeafTranslucencyMask (woody twigs = 0) with automatic vanilla BC5 fallback.
// - Coverage-preserving, derivative-sharpened anti-flicker Alpha-Test (Jimenez 2014 IGN on 1-px edge).
// - Deterministic world-space late-autumn leaf tinting gated strictly by LeafTranslucencyMask.
// - Phase F2: GrassLighting (hemisphere up-normal softening, root ground-contact AO, roughness floor)
//   and native 256x256 hardware-wrapped spring-damper 2D vector bend field for grass, shrubs & low branches.

#ifndef FO4_FOLIAGE_HLSLI
#define FO4_FOLIAGE_HLSLI

#include "Common/FrameBuffer.hlsli"
#include "FO4/FO4SharedData.hlsli"

namespace FO4Foliage
{
	// Dedicated disjoint material class ID in GBufferMaterial.w (RT3.w):
	//   1/255 Hair, 4/255 PipBoy, 5/255 Skin/Face, 253/255 Foliage, 254/255 Eye, 255/255 Default.
	static const float kMaterialClassFoliage = 253.0 / 255.0;

	uint Flags()
	{
		return asuint(FO4SharedData::FoliageParams0.w);
	}

	bool IsActive()
	{
		return (Flags() & 1u) != 0u;
	}

	bool IsTranslucencyActive()
	{
		return (Flags() & 3u) == 3u;
	}

	bool ShouldDecoupleCanopyAO()
	{
		return (Flags() & 5u) == 5u;
	}

	bool IsAntiFlickerAlphaActive()
	{
		return (Flags() & 9u) == 9u;
	}

	bool IsColorVariationActive()
	{
		return (Flags() & 17u) == 17u && FO4SharedData::FoliageParams1.x > 1e-4;
	}

	bool IsGrassLightingActive()
	{
		return (Flags() & 33u) == 33u;
	}

	bool IsInteractionActive()
	{
		return (Flags() & 65u) == 65u;
	}

	bool IsNextGenWindActive()
	{
		return (Flags() & 129u) == 129u;
	}

	bool IsWholeTreeCantileverActive()
	{
		return (Flags() & 385u) == 385u;
	}

	float GrassNormalUpBlend()
	{
		return saturate(FO4SharedData::FoliageParams1.y);
	}

	float GrassRootAO()
	{
		return saturate(FO4SharedData::FoliageParams1.z);
	}

	float GrassRoughnessFloor()
	{
		return clamp(FO4SharedData::FoliageParams1.w, 0.30, 0.95);
	}

	bool IsFoliageMaterial(float a_materialClass)
	{
		return abs(a_materialClass * 255.0 - 253.0) < 0.25;
	}

	// Graceful fallback leaf translucency mask for vanilla 2-channel BC5 foliage assets
	// (where D3D11 returns _s.B == 0.0). Separates living green/olive/autumn-gold leaf blades
	// from grey/brown woody branches & dead twigs (zero floor so bare twigs never glow flat yellow).
	float VanillaFallbackLeafMask(float3 a_albedoLinear, float a_backLightParam, float a_subsurfaceParam)
	{
		const float maxC = max(a_albedoLinear.r, max(a_albedoLinear.g, a_albedoLinear.b));
		const float minC = min(a_albedoLinear.r, min(a_albedoLinear.g, a_albedoLinear.b));
		const float chroma = saturate((maxC - minC) / max(maxC, 1e-3));
		// Living green/olive/autumn-gold leaves keep G >= ~0.78*R; dry reddish-brown woody twigs have G/R ~ 0.55..0.65.
		const float leafHueMask = smoothstep(0.64, 0.86, a_albedoLinear.g / max(a_albedoLinear.r, 1e-3));
		const float organicMask = smoothstep(0.10, 0.36, chroma) * smoothstep(0.018, 0.08, maxC) * leafHueMask;
		const float matHint = (a_backLightParam > 0.01 || a_subsurfaceParam > 0.01) ? 1.0 : 0.75;
		return saturate(0.72 * organicMask * matHint);
	}

	// Coverage-preserving + 1-pixel edge-band TAA-friendly anti-flicker Alpha-Test.
	// Keeps leaf interiors 100% solid and outer background 100% clipped; softens only the 1-px silhouette band
	// while gently preserving distant mip coverage so 4K/DLSS canopies do not thin out or shimmer.
	void ClipLeafAlpha(float a_alpha, float a_alphaRef, float2 a_screenPos)
	{
		if (!IsAntiFlickerAlphaActive()) {
			clip(a_alpha - a_alphaRef);
			return;
		}
		const float strength = saturate(FO4SharedData::FoliageParams0.z);
		const float fw = max(fwidth(a_alpha), 1e-4);
		// Distance mip-coverage preservation: gently counters alpha erosion at grazing/far mips.
		const float coverageLift = min(fw * 0.22, 0.14) * strength;
		const float effRef = max(a_alphaRef - coverageLift, 0.05);
		// Jimenez (2014) Interleaved Gradient Noise restricted strictly to the 1-pixel transition band.
		const float ign = frac(52.9829189 * frac(dot(a_screenPos, float2(0.06711056, 0.00583715))));
		const float dither = (ign - 0.5) * min(fw * 0.65, 0.12) * strength;
		clip(a_alpha - effRef + dither);
	}

	// Smooth 3D physical-meter value noise for continuous canopy-scale autumn variation
	// (works identically across individual REFRs, Precombined SCOL merges, and grass patches).
	float Hash31(float3 a_p)
	{
		a_p = frac(a_p * 0.1031);
		a_p += dot(a_p, a_p.yzx + 33.33);
		return frac((a_p.x + a_p.y) * a_p.z);
	}

	float ValueNoise3D(float3 a_p)
	{
		const float3 i = floor(a_p);
		const float3 f = frac(a_p);
		const float3 u = f * f * (3.0 - 2.0 * f);
		const float n000 = Hash31(i + float3(0, 0, 0));
		const float n100 = Hash31(i + float3(1, 0, 0));
		const float n010 = Hash31(i + float3(0, 1, 0));
		const float n110 = Hash31(i + float3(1, 1, 0));
		const float n001 = Hash31(i + float3(0, 0, 1));
		const float n101 = Hash31(i + float3(1, 0, 1));
		const float n011 = Hash31(i + float3(0, 1, 1));
		const float n111 = Hash31(i + float3(1, 1, 1));
		return lerp(
			lerp(lerp(n000, n100, u.x), lerp(n010, n110, u.x), u.y),
			lerp(lerp(n001, n101, u.x), lerp(n011, n111, u.x), u.y),
			u.z);
	}

	// Restrained New England late-autumn hue/value shift in linear RGB, strictly gated by leafMask
	// so tree trunks and woody twigs inside leaf atlases remain 100% untouched.
	float3 ApplyWorldAutumnTint(float3 a_albedoLinear, float3 a_absWorldPos, float a_leafMask)
	{
		if (!IsColorVariationActive() || a_leafMask <= 0.004)
			return a_albedoLinear;

		const float strength = saturate(FO4SharedData::FoliageParams1.x) * saturate(a_leafMask);
		// 5.5 m primary canopy cell (385 FO4 units) + 1.8 m secondary branch nuance (126 FO4 units).
		const float macroHue = ValueNoise3D(a_absWorldPos * (1.0 / (5.5 * 70.0))) * 2.0 - 1.0;
		const float microHue = ValueNoise3D(a_absWorldPos * (1.0 / (1.8 * 70.0)) + 17.3) * 2.0 - 1.0;
		const float hueShift = clamp(macroHue * 0.78 + microHue * 0.22, -1.0, 1.0);
		const float valShift = ValueNoise3D(a_absWorldPos * (1.0 / (4.5 * 70.0)) + 41.7) * 2.0 - 1.0;

		// Positive hueShift -> warm late-autumn amber/russet; negative -> deeper cool olive/pine.
		const float3 warmMult = float3(1.0 + 0.16 * hueShift, 1.0 + 0.03 * hueShift, 1.0 - 0.18 * hueShift);
		const float3 coolMult = float3(1.0 + 0.10 * hueShift, 1.0 - 0.02 * hueShift, 1.0 - 0.06 * hueShift);
		const float3 hueMult = (hueShift >= 0.0) ? warmMult : coolMult;
		const float lumaMult = 1.0 + 0.11 * valShift;

		return a_albedoLinear * lerp(1.0.xxx, hueMult * lumaMult, strength);
	}

	// Phase FL2-3: Steve McAuley (2011) energy-conserving soft front wrapped diffuse delta for thin foliage/grass.
	// Eliminates abrupt dark crease at 90 deg grazing sun angles on thin leaf cards while remaining strictly energy-conserving.
	float3 EvaluateFrontWrap(
		float3 a_lightColor,
		float a_NdotL_raw,
		float a_leafMask)
	{
		if (!IsTranslucencyActive() || a_leafMask <= 0.004)
			return 0.0.xxx;

		const float w = 0.45;
		const float wrapped = saturate((a_NdotL_raw + w) / ((1.0 + w) * (1.0 + w)));
		const float delta = max(wrapped - saturate(a_NdotL_raw), 0.0);
		return a_lightColor * (delta * saturate(a_leafMask));
	}

	// UE 5.7 ShadingModels.ush TwoSidedBxDF transmission lobe (energy-conserving wrapped diffuse + GGX forward scatter).
	// Calibrated to PROSPECT broad-leaf optical model (T/R ~ 1.0 at default strength = 1.0).
	// Returns linear diffuse radiance to add to finalDiffuse BEFORE FO4's / 3.0 & DFComposite's * 3.0 * Albedo
	// (so foliage albedo multiplies once, avoiding vanilla FO4's albedo^2 oversaturation).
	float3 EvaluateTransmission(
		float3 a_lightColor,
		float3 a_normalVS,
		float3 a_viewDirVS,
		float3 a_lightDirVS,
		float a_leafMask)
	{
		if (!IsTranslucencyActive() || a_leafMask <= 0.004)
			return 0.0.xxx;

		const float strength = FO4SharedData::FoliageParams0.x;
		const float wrap = clamp(FO4SharedData::FoliageParams0.y, 0.10, 0.85);
		const float NdotL = dot(a_normalVS, a_lightDirVS);
		const float wrapDenom = (1.0 + wrap) * (1.0 + wrap);
		// Steve McAuley (2011) energy-conserving wrapped diffuse (UE 5.7 default wrap = 0.50).
		const float wrapNoL = saturate((-NdotL + wrap) / wrapDenom);

		const float VdotL = dot(a_viewDirVS, a_lightDirVS);
		const float backCos = saturate(-VdotL);
		// UE 5.7 TwoSidedBxDF Scatter = D_GGX(0.6^2, saturate(-VoL)) * PI (FO4 linear lights omit 1/PI),
		// blended with isotropic diffuse leaf transmission (0.35) so side-lit thin leaves stay softly translucent.
		const float a2 = 0.36;
		const float denom = backCos * backCos * (a2 - 1.0) + 1.0;
		const float ggxScatter = a2 / max(denom * denom, 1e-4);
		const float scatter = 0.35 + 0.65 * ggxScatter;

		// Normalized warm chlorophyll transmission tint (0.50, 0.49, 0.32), scaled 1.45x to match PROSPECT broad-leaf T/R ~ 1.0.
		const float3 chlorophyllTint = float3(1.12, 1.08, 0.68);
		return a_lightColor * (wrapNoL * scatter * a_leafMask * strength * 1.45) * chlorophyllTint;
	}

#if defined(BSDFPREPASS_VS_SOURCE) || defined(BSUTILITY_TREE_VS_SOURCE)
	// Phase F2: Vertex-stage hardware-wrapped 256x256 spring-damper 2D vector bend field (t101..t102 + s12).
	Texture2D<float4> FoliageBendCurr : register(t101);
	Texture2D<float4> FoliageBendPrev : register(t102);
	SamplerState FoliageBendWrapSampler : register(s12);

	// Evaluates arc-length preserving 3D displacement (FO4 units) from one bend field slice.
	// Uses 1 hardware bilinear sample with premultiplied actorBaseZ/active decoding for exact vertical band gating.
	float3 SampleBendDisplacementUnits(
		Texture2D<float4> a_fieldTex,
		float3 a_absWorldPos,
		float a_flexWeight,
		float a_bendArmMeters)
	{
		const float invWorldUnits = FO4SharedData::FoliageBendParams.w;
		const float2 winUV = (a_absWorldPos.xy - FO4SharedData::FoliageBendOrigin.xy) * invWorldUnits;
		if (any(winUV <= 0.0) || any(winUV >= 1.0))
			return 0.0.xxx;

		// Smooth 6% outer-edge fade prevents any wrap seam near the 16 m field radius.
		const float edgeDist = min(min(winUV.x, 1.0 - winUV.x), min(winUV.y, 1.0 - winUV.y));
		const float winFade = smoothstep(0.0, 0.06, edgeDist);
		if (winFade <= 1e-4)
			return 0.0.xxx;

		const float2 toroidalUV = frac(winUV + FO4SharedData::FoliageBendOrigin.zw);
		const float4 s = a_fieldTex.SampleLevel(FoliageBendWrapSampler, toroidalUV, 0.0);
		const float activeW = s.w;
		if (activeW <= 1e-3)
			return 0.0.xxx;

		// Exact bilinear-safe actor foot height (premultiplied by activeW in FoliageBendFieldCS).
		const float actorBaseZRelM = s.z / activeW;
		const float vertexRelZM = (a_absWorldPos.z - FO4SharedData::FoliageBendParams.z) * (1.0 / 70.0);
		const float heightAboveFeetM = vertexRelZM - actorBaseZRelM;

		const float maxHeightM = max(FO4SharedData::FoliageBendParams.y, 1.0);
		// Strictly isolate vegetation below bridges/2nd floors (< -0.35 m) and high tree canopies (> maxHeightM).
		const float zBand = smoothstep(-0.35, 0.05, heightAboveFeetM) *
		                    (1.0 - smoothstep(maxHeightM - 0.55, maxHeightM, heightAboveFeetM));
		const float weight = winFade * zBand * a_flexWeight * FO4SharedData::FoliageBendParams.x;
		if (weight <= 1e-4)
			return 0.0.xxx;

		const float2 dispXYMeters = s.xy * weight;
		const float d2 = dot(dispXYMeters, dispXYMeters);
		if (d2 <= 1e-8)
			return 0.0.xxx;

		// Arc-length preservation: horizontal bend curves stalk downward along a circular arc instead of stretching.
		const float arm = max(a_bendArmMeters, 0.35);
		const float dzMeters = -(arm - sqrt(max(arm * arm - d2, 0.25 * arm * arm)));
		return float3(dispXYMeters.x, dispXYMeters.y, dzMeters) * 70.0;
	}

	void ApplyBendField(
		float3 a_currAbsWorldPos,
		float3 a_prevAbsWorldPos,
		float a_flexWeight,
		float a_bendArmMeters,
		inout float3 a_currWorldPos,
		inout float3 a_prevWorldPos)
	{
		if (a_flexWeight <= 1e-4)
			return;
		a_currWorldPos += SampleBendDisplacementUnits(FoliageBendCurr, a_currAbsWorldPos, a_flexWeight, a_bendArmMeters);
		a_prevWorldPos += SampleBendDisplacementUnits(FoliageBendPrev, a_prevAbsWorldPos, a_flexWeight, a_bendArmMeters);
	}

	// Whole-shrub cantilever bend for TREE_ANIM bushes & low shrubs:
	// - Uses vc.a only as a rigid-trunk guard (0 on opaque v3 bark trunks, uniform 1 across every leaf card's
	//   0.19..0.87 range) so leaf base and leaf tip move coherently without stretching leaf cards into giant leaves.
	// - Samples FoliageBendField primarily at the shrub root (80% origin + 20% vertex for standalone bushes) so
	//   standing inside a bush tilts/parts it smoothly instead of inflating opposite vertices radially outward.
	float3 SampleShrubBendUnits(
		Texture2D<float4> a_fieldTex,
		float3 a_absOriginPos,
		float3 a_absVertPos,
		float a_localHeightUnits,
		float a_vcAlpha)
	{
		const float leafGate = smoothstep(0.01, 0.08, saturate(a_vcAlpha));
		if (leafGate <= 1e-4)
			return 0.0.xxx;

		const float invWorldUnits = FO4SharedData::FoliageBendParams.w;
		const float radialFromOriginM = length((a_absVertPos.xy - a_absOriginPos.xy) * (1.0 / 70.0));
		const bool standaloneShrub = radialFromOriginM < 2.5 && a_localHeightUnits >= -35.0 && a_localHeightUnits < 245.0;
		const float2 sampleXY = standaloneShrub ? lerp(a_absOriginPos.xy, a_absVertPos.xy, 0.20) : a_absVertPos.xy;
		const float2 winUV = (sampleXY - FO4SharedData::FoliageBendOrigin.xy) * invWorldUnits;
		if (any(winUV <= 0.0) || any(winUV >= 1.0))
			return 0.0.xxx;

		const float edgeDist = min(min(winUV.x, 1.0 - winUV.x), min(winUV.y, 1.0 - winUV.y));
		const float winFade = smoothstep(0.0, 0.06, edgeDist);
		if (winFade <= 1e-4)
			return 0.0.xxx;

		const float2 toroidalUV = frac(winUV + FO4SharedData::FoliageBendOrigin.zw);
		const float4 s = a_fieldTex.SampleLevel(FoliageBendWrapSampler, toroidalUV, 0.0);
		const float activeW = s.w;
		if (activeW <= 1e-3)
			return 0.0.xxx;

		const float actorBaseZRelM = s.z / activeW;
		const float vertexRelZM = (a_absVertPos.z - FO4SharedData::FoliageBendParams.z) * (1.0 / 70.0);
		const float heightAboveFeetM = vertexRelZM - actorBaseZRelM;
		const float maxHeightM = max(FO4SharedData::FoliageBendParams.y, 1.0);
		const float zBand = smoothstep(-0.35, 0.05, heightAboveFeetM) *
		                    (1.0 - smoothstep(maxHeightM - 0.55, maxHeightM, heightAboveFeetM));

		const float hMeters = standaloneShrub ? max(a_localHeightUnits, 0.0) * (1.0 / 70.0) : max(heightAboveFeetM, 0.0);
		const float tallTreeCut = standaloneShrub ? (1.0 - smoothstep(maxHeightM - 0.45, maxHeightM + 0.15, hMeters)) : 1.0;
		const float heightFlex = pow(saturate(hMeters / 1.15), 1.20) * tallTreeCut * leafGate;
		const float weight = winFade * zBand * heightFlex * FO4SharedData::FoliageBendParams.x;
		if (weight <= 1e-4)
			return 0.0.xxx;

		float2 dispXYMeters = s.xy * weight;
		const float d2 = dot(dispXYMeters, dispXYMeters);
		if (d2 <= 1e-8)
			return 0.0.xxx;

		// Unit-slope physical shrub bend cap prevents rubbery distortion while keeping full boot/leg parting.
		const float maxShrubM = standaloneShrub ? 0.38 : 0.28;
		dispXYMeters *= maxShrubM * rsqrt(d2 + maxShrubM * maxShrubM);
		const float clampedD2 = dot(dispXYMeters, dispXYMeters);

		const float arm = max(hMeters, 0.70);
		const float dzMeters = -(arm - sqrt(max(arm * arm - clampedD2, 0.25 * arm * arm)));
		return float3(dispXYMeters.x, dispXYMeters.y, dzMeters) * 70.0;
	}

	void ApplyShrubBendField(
		float3 a_currAbsOrigin,
		float3 a_currAbsVert,
		float3 a_prevAbsOrigin,
		float3 a_prevAbsVert,
		float a_localHeightUnits,
		float a_vcAlpha,
		inout float3 a_currWorldPos,
		inout float3 a_prevWorldPos)
	{
		a_currWorldPos += SampleShrubBendUnits(FoliageBendCurr, a_currAbsOrigin, a_currAbsVert, a_localHeightUnits, a_vcAlpha);
		a_prevWorldPos += SampleShrubBendUnits(FoliageBendPrev, a_prevAbsOrigin, a_prevAbsVert, a_localHeightUnits, a_vcAlpha);
	}
#endif
}
#if defined(BSDFPREPASS_VS_SOURCE) || defined(BSUTILITY_TREE_VS_SOURCE)
#	include "FO4/FoliageWind.hlsli"
#endif
#endif
