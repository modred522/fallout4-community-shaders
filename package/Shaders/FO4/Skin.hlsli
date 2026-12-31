#ifndef FO4_SKIN_HLSLI
#define FO4_SKIN_HLSLI

#include "Common/BRDF.hlsli"
#include "Common/Math.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/LinearSampler.hlsli"

// Skin feature (the SubsurfaceScattering feature, short name "Skin"), compiled under SUBSURFACE_SCATTERING.
// Parameters: FO4SharedData::SkinParams0..3 (layout in SharedDataLayout.h). Defaults keep native shading.
namespace Skin
{
	// SSS profile target written by the prepass: x = human profile flag, y = saturate(curvature / kCurvatureMax).
	Texture2D<float2> SkinCurvatureTexture : register(t70);
	// Penner pre-integrated diffuse, built on the CPU from the skin diffusion profile:
	// u = N.L * 0.5 + 0.5, v = encoded curvature; rgb = scattered irradiance relative to the light.
	Texture2D<float4> SkinPreintegratedLUT : register(t71);

	bool IsSkin(float materialClass)
	{
		return abs(materialClass * 255.0 - 5.0) < 0.25;
	}

	bool Use(float materialClass)
	{
		return FO4SharedData::SkinParams0.x > 0.5 && IsSkin(materialClass);
	}

	// Native fixed-exponent rim lobe on skin.
	float RimScale(float materialClass)
	{
		return Use(materialClass) ? FO4SharedData::SkinParams0.z : 1.0;
	}

	// FO4 multiplies the diffuse light buffer by albedo in the composite, so the native wrap and backlight lobes,
	// which already carry albedo, end up with albedo squared; skin can keep one factor.
	float3 LobeAlbedo(float materialClass, float3 albedo)
	{
		return (Use(materialClass) && FO4SharedData::SkinParams0.w > 0.5) ? 1.0.xxx : albedo;
	}

	// Pre-integrated terminator scattering (Penner 2011): light bleeds across the shadow terminator, red furthest,
	// wider on curved areas (nose, lips, eyelids, ears).
	float PreintegratedStrength(float materialClass)
	{
		return Use(materialClass) ? saturate(FO4SharedData::SkinParams3.x) : 0.0;
	}

	// Prepass curvature is constant per triangle (vertex normals interpolate linearly), so average four diagonal
	// skin neighbours about 1/240 of the screen height away to soften the facet edges. Non-skin reads 0.
	float Curvature(uint2 pixel)
	{
		uint width, height;
		SkinCurvatureTexture.GetDimensions(width, height);
		const int offset = max(2, (int)round(height / 240.0));
		float sum = SkinCurvatureTexture.Load(int3(pixel, 0)).y;
		float count = 1.0;
		[unroll] for (uint i = 0; i < 4; ++i)
		{
			const int2 tap = int2(pixel) + int2((i & 1) ? offset : -offset, (i & 2) ? offset : -offset);
			const float neighbour = SkinCurvatureTexture.Load(int3(tap, 0)).y;
			if (neighbour > 0.0) {
				sum += neighbour;
				count += 1.0;
			}
		}
		return saturate(sum / count * FO4SharedData::SkinParams3.y);
	}

	// Added to the native lobes as its change from Lambert, so the native Oren-Nayar, wrap and rim lobes the
	// textures were authored for stay; replacing them made skin paler and brighter.
	float3 TerminatorScatter(float NdotL, uint2 pixel)
	{
		float3 scattered = SkinPreintegratedLUT.SampleLevel(LinearSampler, float2(saturate(NdotL * 0.5 + 0.5), Curvature(pixel)), 0).rgb;
		return scattered - saturate(NdotL);
	}

#if defined(SUBSURFACE_SCATTERING_FULLSCREEN_DEBUG)
	// Fullscreen debug views on skin in the light passes: 1 the curvature the lookup uses (blue flat, green, red curved;
	// square-root scale), 2 the terminator change (grey none, red added, cyan removed; x4), 3 the pass that shaded the
	// pixel (passColor). The composite multiplies the light buffer by albedo and three, so the view divides those out.
	void DebugView(inout float4 diffuse, inout float4 specular, float materialClass, float NdotL, uint2 pixel, float3 albedo, float3 passColor)
	{
		// Modes 4 and 5 (transmission) are drawn by the transmission compute pass; 6 and 7 show the prepass albedo.
		if (FO4SharedData::DebugOwner != FullscreenDebugOwner::Skin || FO4SharedData::DebugMode == 0 || FO4SharedData::DebugMode == 4 || FO4SharedData::DebugMode == 5 || !IsSkin(materialClass))
			return;
		float3 color;
		if (FO4SharedData::DebugMode == 1) {
			float c = sqrt(Curvature(pixel));
			color = float3(saturate(c * 2.0 - 1.0), 1.0 - abs(c * 2.0 - 1.0), saturate(1.0 - c * 2.0));
		} else if (FO4SharedData::DebugMode == 3) {
			color = passColor;
		} else if (FO4SharedData::DebugMode >= 6) {
			color = albedo;
		} else {
			color = saturate(0.5 + TerminatorScatter(NdotL, pixel) * 4.0);
		}
		diffuse = float4(color / max(albedo, 0.02) / 3.0, diffuse.w);
		specular = float4(0.0, 0.0, 0.0, specular.w);
	}
#endif

	// Optional GGX dual-lobe specular (formerly Vanilla PBR's skin model); native Blinn-Phong is the default.
	bool UseGGX(float materialClass)
	{
		return Use(materialClass) && abs(FO4SharedData::SkinParams0.y - 1.0) < 0.5;
	}

	// Native skin lobe. Model 2 splits the native normalised Blinn-Phong lobe into a sharp oily layer and a broad epidermal
	// sheen, each normalised (exponent multipliers SkinParams3.z sharp and SkinParams2.w broad, SkinParams3.w the sharp
	// share), so the energy and the native Fresnel and visibility stay. Calibration (SkinParams7):
	//  - y scales the light;
	//  - z: the native Fresnel reaches only the specular map's value at grazing (its F0 is 0.2 times that value); Schlick
	//    towards F90 = saturate(50 F0) instead, as real skin rises to near total reflection at grazing;
	//  - w: like MetaHuman's skin, roughness rises towards 0.97 at grazing ((1 - N.V)^4.2), so the stronger rim is a soft
	//    sheen rather than a hard line.
	// Returns the distribution the native code multiplies by its visibility, Fresnel and the specular map.
	float NativeLobe(float nativeDistribution, float NdotH, float VdotH, float NdotV, float exponent, float materialClass, float specular)
	{
		if (!Use(materialClass))
			return nativeDistribution;
		const float grazing = FO4SharedData::SkinParams7.w > 0.0 ? pow(saturate(1.0 - NdotV), 4.2) * FO4SharedData::SkinParams7.w : 0.0;
		float n = exponent;
		if (grazing > 0.0) {
			const float roughness = lerp(sqrt(sqrt(2.0 / (n + 2.0))), 0.97, grazing);
			n = max(2.0 / (roughness * roughness * roughness * roughness) - 2.0, 0.1);
		}
		const float logNdotH = log2(max(NdotH, 1e-6));
		float D = nativeDistribution;
		if (FO4SharedData::SkinParams0.y > 1.5) {
			const float sharp = n * FO4SharedData::SkinParams3.z;
			const float broad = n * FO4SharedData::SkinParams2.w;
			const float dSharp = (sharp + 2.0) * 0.15915494 * exp2(sharp * logNdotH);
			const float dBroad = (broad + 2.0) * 0.15915494 * exp2(broad * logNdotH);
			D = lerp(dBroad, dSharp, saturate(FO4SharedData::SkinParams3.w));
		} else if (grazing > 0.0) {
			D = (n + 2.0) * 0.15915494 * exp2(n * logNdotH);
		}
		float fresnel = 1.0;
		if (FO4SharedData::SkinParams7.z > 0.0 && specular > 1e-4) {
			const float x = 1.0 - saturate(VdotH);
			const float x2 = x * x;
			const float x5 = x2 * x2 * x;
			const float nativeF = min(0.2 + 0.8 * x5, 1.0);
			// Both relative to the specular map value the native code multiplies in afterwards.
			const float f90 = saturate(10.0 * specular) / specular;
			fresnel = lerp(1.0, (0.2 + (f90 - 0.2) * x5) / nativeF, FO4SharedData::SkinParams7.z);
		}
		return D * fresnel * FO4SharedData::SkinParams7.y;
	}

	float Roughness(float gloss, bool directional, float wetness)
	{
		float exponent = exp2(10.0 * gloss + 1.0);
		if (directional) {
			float q = 1.0 - pow(1.0 - saturate(wetness), 5.0);
			exponent *= 1.0 - 0.98 * q;
		}
		return clamp(pow(2.0 / (exponent + 2.0), 0.25), 0.04, 1.0);
	}

	// x sharp, y broad, z mixed roughness (UE-style dual specular multipliers).
	float3 LobeRoughness(float roughness)
	{
		float r0 = clamp(roughness * FO4SharedData::SkinParams1.y, 0.02, 1.0);
		float r1 = clamp(roughness * FO4SharedData::SkinParams1.z, 0.02, 1.0);
		return float3(r0, r1, lerp(r0, r1, saturate(FO4SharedData::SkinParams1.w)));
	}

	// The authored specular map (scaled) masks the highlight like a cavity map.
	float SpecularMask(float intensity)
	{
		return lerp(1.0, saturate(intensity * FO4SharedData::SkinParams2.x), saturate(FO4SharedData::SkinParams2.y));
	}

	// Same signature as VanillaPBR::Evaluate so the light passes can swap it in place.
	float3 Specular(float3 N, float3 V, float3 L, float gloss, float intensity, bool directional, float wetness, float materialClass)
	{
		float3 halfVector = L + V;
		halfVector *= rsqrt(max(dot(halfVector, halfVector), 1e-12));
		float NdotL = saturate(dot(N, L));
		float NdotV = saturate(dot(N, V));
		float NdotH = saturate(dot(N, halfVector));
		float VdotH = saturate(dot(V, halfVector));
		if (NdotL <= 0.0 || NdotV <= 0.0)
			return 0.0;
		float3 lobes = LobeRoughness(Roughness(gloss, directional, wetness));
		float3 f0 = FO4SharedData::SkinParams1.xxx;
		float D = lerp(BRDF::D_GGX(lobes.x, NdotH), BRDF::D_GGX(lobes.y, NdotH), saturate(FO4SharedData::SkinParams1.w));
		float3 specular = D * BRDF::Vis_SmithJointApprox(lobes.z, NdotV, NdotL) *
		                  BRDF::F_Schlick(f0, 1.0.xxx, VdotH) * BRDF::GGXEnergyCompensation(lobes.z, NdotV, f0) *
		                  SpecularMask(intensity);
		// FO4: native specular accumulation is not divided by three.
		return specular * (NdotL * Math::PI);
	}

	// Peach fuzz: vellus hair as a Charlie sheen lobe (Estevez and Kulla 2017) with Neubelt and Pettineo's
	// visibility (2013): brightest at grazing angles and in rim light. SkinParams5.zw strength and perceptual roughness
	// (alpha = roughness squared, as in Filament), SkinParams6.rgb colour. Common/BRDF's D_Charlie raises its argument
	// to the fourth power, so it takes the square root. Scaled like the light passes' specular (pi * N.L, no division
	// by three).
	float3 Sheen(float3 N, float3 V, float3 L, float materialClass)
	{
		const float strength = FO4SharedData::SkinParams5.z;
		if (!(strength > 0.0) || !Use(materialClass))
			return 0.0;
		const float NdotL = saturate(dot(N, L));
		if (NdotL <= 0.0)
			return 0.0;
		const float NdotV = saturate(abs(dot(N, V)) + 1e-5);
		const float3 HSum = L + V;
		const float3 H = HSum * rsqrt(max(dot(HSum, HSum), 1e-12));
		const float roughness = sqrt(clamp(FO4SharedData::SkinParams5.w, 0.07, 1.0));
		const float lobe = BRDF::D_Charlie(roughness, saturate(dot(N, H))) * BRDF::Vis_Neubelt(NdotV, NdotL);
		return FO4SharedData::SkinParams6.rgb * (strength * lobe * NdotL * Math::PI);
	}

	// GGX mode ambient highlight: split-sum environment BRDF instead of the native (1 - N.V)^(3 - gloss) / 4 weight.
	float3 AmbientSpecular(float NdotV, float gloss, float intensity)
	{
		float roughness = LobeRoughness(Roughness(gloss, false, 0.0)).z;
		float2 envBRDF = BRDF::EnvBRDF(roughness, saturate(NdotV));
		return (FO4SharedData::SkinParams1.x * envBRDF.x + envBRDF.y) * SpecularMask(intensity) * FO4SharedData::SkinParams2.z;
	}
}
#endif
