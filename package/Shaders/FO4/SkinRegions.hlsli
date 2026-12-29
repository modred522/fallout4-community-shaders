#ifndef FO4_SKIN_REGIONS_HLSLI
#define FO4_SKIN_REGIONS_HLSLI

#include "FO4/FO4ShaderData.hlsli"

// Regional skin roughness and specular on vanilla-UV heads, from Fallout 4's own face tint region masks (packed by
// RegionPackCS.hlsl). Multipliers in the spirit of MetaHuman's per-region roughness: an oilier T-zone, moist lips,
// rougher cheeks, the skin around the mouth and the ears. They scale the authored maps, so their detail stays.
// SkinParams7.x strength (0 off), SkinParams8/9 roughness multipliers (forehead, nose, cheeks, eyelids; around the mouth,
// lips, ears, neck), SkinParams10.x lip specular multiplier.
namespace SkinRegions
{
	Texture2D<float4> SkinRegionA : register(t73);
	Texture2D<float4> SkinRegionB : register(t74);

#ifdef SUBSURFACE_SCATTERING_FULLSCREEN_DEBUG
	// Fullscreen views 6 (regions) and 7 (gloss) recolour the albedo of region-masked draws.
	static float4 DebugAlbedo = 0.0;
#endif

	float Strength() { return FO4SharedData::SkinParams7.x; }

	void Apply(float2 a_uv, SamplerState a_sampler, inout float a_gloss, inout float a_specular)
	{
		const float4 a = SkinRegionA.SampleLevel(a_sampler, a_uv, 0);
		const float4 b = SkinRegionB.SampleLevel(a_sampler, a_uv, 0);
		const float weight = dot(a, 1.0) + dot(b, 1.0);
		// Where masks overlap the weights are normalised; elsewhere the uncovered share keeps 1.
		const float norm = max(weight, 1.0);
		const float rest = 1.0 - min(weight, 1.0);
		const float roughMult = (dot(a, FO4SharedData::SkinParams8) + dot(b, FO4SharedData::SkinParams9)) / norm + rest;
		const float specMult = (weight - b.y + b.y * FO4SharedData::SkinParams10.x) / norm + rest;
		const float strength = Strength();
		// Native gloss to perceptual roughness (Blinn-Phong exponent to Beckmann m, its square root), scaled, and back.
		const float exponent = exp2(a_gloss * 10.0 + 1.0);
		float roughness = sqrt(sqrt(2.0 / (exponent + 2.0)));
		roughness = clamp(roughness * lerp(1.0, roughMult, strength), 0.08, 1.0);
		const float m2 = roughness * roughness * roughness * roughness;
		a_gloss = saturate((log2(max(2.0 / m2 - 2.0, 2.0)) - 1.0) / 10.0);
		a_specular *= lerp(1.0, specMult, strength);

#ifdef SUBSURFACE_SCATTERING_FULLSCREEN_DEBUG
		if (FO4SharedData::DebugOwner == FullscreenDebugOwner::Skin && (FO4SharedData::DebugMode == 6 || FO4SharedData::DebugMode == 7)) {
			if (FO4SharedData::DebugMode == 6) {
				float3 color = float3(0.35, 0.35, 0.35) * rest;
				color += a.x * float3(1.0, 0.85, 0.2) + a.y * float3(1.0, 0.25, 0.15) + a.z * float3(0.3, 0.8, 0.3) + a.w * float3(0.2, 0.8, 0.9);
				color += b.x * float3(0.85, 0.3, 0.85) + b.y * float3(0.8, 0.05, 0.25) + b.z * float3(0.25, 0.35, 1.0) + b.w * float3(0.6, 0.6, 0.6);
				DebugAlbedo = float4(color / norm, 1.0);
			} else {
				DebugAlbedo = float4(a_gloss.xxx, 1.0);
			}
		}
#endif
	}
}
#endif
