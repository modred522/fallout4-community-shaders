#ifndef FO4_SKIN_MICRO_HLSLI
#define FO4_SKIN_MICRO_HLSLI

#include "FO4/FO4SharedData.hlsli"

// Skin micro relief for the deferred prepass (Skin feature; SUBSURFACE_SCATTERING face draws). Pores and fine
// furrows tile over the face texture so close-up highlights break up like skin.
// - The normal is a tiling tangent-space DDS (RG = XY) loaded by SubsurfaceScattering.cpp; users may swap in a scan.
// - FO4 heads use model-space normal maps, so the detail is applied in a cotangent frame built from screen-space
//   derivatives around the final normal (Schuler 2013, normal mapping without precomputed tangents); the frame turns
//   with the base normal, as in reoriented normal mapping (Barre-Brisebois and Hill 2012).
// - Detail averaged away by the texture filter is not lost energy but slope variance: it is added to the Beckmann
//   roughness of the native Blinn-Phong lobe (Toksvig 2004; Kaplanyan et al. 2016), which is the distant roughness
//   compensation Unreal's skin guide asks for.
// Parameters: SkinParams4 = { strength (0 off), face tiling, mip 0 slope variance, texture size };
// SkinParams5.x hand and body tiling, SkinParams5.y specular antialiasing scale.
namespace SkinMicro
{
	Texture2D<float2> SkinMicroNormal : register(t72);

	float Strength()
	{
		return FO4SharedData::SkinParams4.x;
	}

	// N and positionView in view space; uv the face texture coordinate; gloss the G-buffer gloss (exponent 2^(10g+1)).
	// tiling is the draw's normal-map sampler: it wraps and filters anisotropically, and face draws have no free slot.
	float3 Apply(float3 N, float3 positionView, float2 uv, float tilingScale, SamplerState tiling, inout float gloss)
	{
		const float strength = Strength();
		const float2 microUV = uv * tilingScale;
		const float2 dx = ddx(microUV) * exp2(SharedData::MipBias);
		const float2 dy = ddy(microUV) * exp2(SharedData::MipBias);
		const float2 xy = SkinMicroNormal.SampleGrad(tiling, microUV, dx, dy) * 2.0 - 1.0;
		const float3 detail = normalize(float3(xy * strength, sqrt(saturate(1.0 - dot(xy, xy)))));

		const float3 dp1 = ddx(positionView), dp2 = ddy(positionView);
		const float2 duv1 = ddx(uv), duv2 = ddy(uv);
		const float3 dp2perp = cross(dp2, N);
		const float3 dp1perp = cross(N, dp1);
		const float3 T = dp2perp * duv1.x + dp1perp * duv2.x;
		const float3 B = dp2perp * duv1.y + dp1perp * duv2.y;
		const float frameLength = max(dot(T, T), dot(B, B));
		if (!(frameLength > 1e-30))
			return N;
		const float invMax = rsqrt(frameLength);
		const float3 perturbed = normalize((T * detail.x + B * detail.y) * invMax + N * detail.z);

		// Texels per pixel give the mip the filter used; each level averages four texels, so a quarter of the
		// remaining slope variance per level moves into the lobe roughness.
		const float texels = max(length(dx), length(dy)) * FO4SharedData::SkinParams4.w;
		const float level = max(log2(max(texels, 1e-6)), 0.0);
		const float lostVariance = FO4SharedData::SkinParams4.z * strength * strength * (1.0 - exp2(-2.0 * level));
		const float exponent = exp2(gloss * 10.0 + 1.0);
		const float beckmann = 2.0 / (exponent + 2.0) + lostVariance;
		const float exponentAA = max(2.0 / beckmann - 2.0, 2.0);
		gloss = saturate((log2(exponentAA) - 1.0) / 10.0);
		return perturbed;
	}

	// Geometric specular antialiasing (Kaplanyan et al. 2016; Tokuyoshi and Kaplanyan 2019): the normal's
	// change across the pixel footprint widens the lobe, so curved or normal-mapped skin does not sparkle at distance
	// or in motion. The pixel filter's variance is 0.25 (scaled by the setting) and the added roughness is clamped.
	float SpecularAA(float3 N, float gloss)
	{
		const float3 dndx = ddx(N), dndy = ddy(N);
		const float variance = 0.25 * FO4SharedData::SkinParams5.y * (dot(dndx, dndx) + dot(dndy, dndy));
		const float kernel = min(2.0 * variance, 0.18);
		const float exponent = exp2(gloss * 10.0 + 1.0);
		const float beckmann = 2.0 / (exponent + 2.0) + kernel;
		return saturate((log2(max(2.0 / beckmann - 2.0, 2.0)) - 1.0) / 10.0);
	}
}
#endif
