#ifndef FO4_PHYSICAL_SHADOWS_CONSUMER
#define FO4_PHYSICAL_SHADOWS_CONSUMER

#include "FO4/FO4ShaderData.hlsli"

namespace FO4PhysicalShadows
{
	// t48: R8G8_UNORM produced at PostSunShadowRender.
	//   .x = physical sun/moon shadow visibility [0..1]
	//   .y = normalized physical penumbra width [0..1]
	Texture2D<unorm float2> PhysicalShadowMask : register(t48);

	bool IsActive()
	{
		return (FO4SharedData::EnabledPhysicalShadows & 1u) != 0u;
	}

	float2 LoadMask(float2 pixelPos)
	{
		uint2 dims;
		PhysicalShadowMask.GetDimensions(dims.x, dims.y);
		if (any(dims == 0u))
			return float2(1.0, 0.0);
		int2 coord = clamp(int2(pixelPos), int2(0, 0), int2(dims) - 1);
		return PhysicalShadowMask.Load(int3(coord, 0));
	}

	// Applies the identical vanilla ShadowFadeParam_row0.x far-distance fade curve on top of the
	// precomputed cascade visibility mask so transition to distant WorldShadow stays seamless.
	float ApplySunShadow(float2 pixelPos, float3 posView, float shadowFadeDistSq)
	{
		float shadow = LoadMask(pixelPos).x;
		float distNorm = saturate(dot(posView, posView) / shadowFadeDistSq);
		float dist2 = distNorm * distNorm;
		float dist4 = dist2 * dist2;
		float fadeFactor = 1.0 - dist4 * dist4;
		return fadeFactor * (shadow - 1.0) + 1.0;
	}

	// Coordinates Bend ScreenSpaceShadows with physical PCSS penumbra width:
	// preserves 100% micro-contact SSS on sunlit surfaces and tight contact edges (mask.y near 0),
	// while smoothly easing hard screen-space contact edges inside wide far-occluder penumbras
	// so Bend SSS does not stamp a harsh double-shadow line across soft tree/roof penumbras.
	float CoordinateContactShadow(float sssVis, float2 pixelPos)
	{
		[branch] if (!IsActive()) return sssVis;
		float blendStrength = float((FO4SharedData::EnabledPhysicalShadows >> 8u) & 0xFFu) * (1.0 / 255.0);
		if (blendStrength <= 0.001)
			return sssVis;
		float2 mask = LoadMask(pixelPos);
		float widePenumbra = smoothstep(0.18, 0.65, mask.y) * smoothstep(0.98, 0.70, mask.x);
		return lerp(sssVis, 1.0, widePenumbra * blendStrength);
	}
}

#endif
