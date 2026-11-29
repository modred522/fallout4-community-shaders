#ifndef FO4_POST_PROCESSING_TONEMAP_HLSLI
#define FO4_POST_PROCESSING_TONEMAP_HLSLI

// FO4: ISHDR's tonemap consumes Post Processing in place of upstream's Composite and ColorGrading passes. The scene is
// exposed by the metered adaptation, bloom is added, and the grading LUT maps it to the display; the game's
// imagespace cinematic, tint and fade apply around the LUT as in upstream's ApplyGameCinematic and ApplyGameTintFade.

#include "FO4/LinearSampler.hlsli"
#include "PostProcessing/common.hlsli"

// b8 is per draw; ISHDR shares it with no forward or overlay draw.
cbuffer PostProcessTonemap : register(b8)
{
	// x exposure scale (metering target times compensation), yz adapted luminance limits, w 1 = auto exposure.
	float4 PPExposure;
	// x intensity, y tent radius in output texels, z 1 = bloom, w produced marker.
	float4 PPBloom;
	// x imagespace cinematic, y tint, z fade blends; w produced marker.
	float4 PPGame;
	// x creative LUT strength (0 without one), y its size.
	float4 PPCreative;
};

StructuredBuffer<float> PostProcessAdaptation : register(t85);
Texture2D<float4> PostProcessBloom : register(t86);
Texture3D<float4> PostProcessLUT : register(t87);
Texture3D<float4> PostProcessCreativeLUT : register(t88);

namespace PostProcess
{
	static const float LutSize = 64.0;

	// The host writes 1234.5 to both markers on frames it produced; anything else (inactive, stale) is vanilla.
	bool Active()
	{
		return PPBloom.w == 1234.5 && PPGame.w == 1234.5;
	}

	float Exposure()
	{
		if (PPExposure.w < 0.5)
			return PPExposure.x;
		return PPExposure.x / clamp(PostProcessAdaptation[0], PPExposure.y, PPExposure.z);
	}

	// Upstream Composite's SampleBloom: a 3x3 tent over the bloom chain's first mip.
	float3 Bloom(float2 a_uv, float2 a_pixel)
	{
		float3 result = 0;
		[unroll] for (int x = -1; x <= 1; ++x)
			[unroll] for (int y = -1; y <= 1; ++y)
				result += (1 << (!x + !y)) * 0.0625 * PostProcessBloom.SampleLevel(LinearSampler, a_uv + float2(x, y) * a_pixel * PPBloom.y, 0).rgb;
		return result * PPBloom.x;
	}

	// Upstream Composite: scene and bloom share the global exposure.
	float3 Expose(float3 a_scene, float2 a_uv)
	{
		float3 bloom = PPBloom.z > 0.5 ? Bloom(a_uv, fwidth(a_uv)) : 0.0;
		return (max(a_scene, 0.0) + bloom) * Exposure();
	}

	// Upstream Apply.hlsli: 14 stops of log input around middle grey.
	float3 LogToLinear(float3 a_log)
	{
		return exp2((a_log - 444.0 / 1023.0) * 14.0) * 0.18;
	}

	float3 LinearToLog(float3 a_linear)
	{
		return saturate(log2(a_linear) / 14.0 - log2(0.18) / 14.0 + 444.0 / 1023.0);
	}

	float3 ApplyLUT(float3 a_color)
	{
		float3 coord = LinearToLog(a_color + LogToLinear(0.0));
		coord = coord * ((LutSize - 1.0) / LutSize) + (0.5 / LutSize);
		return PostProcessLUT.SampleLevel(LinearSampler, coord, 0).rgb;
	}

	// a_cinematic is ISHDR's (saturation, unused, contrast, brightness); the alpha follows the vanilla expression.
	float4 Grade(float3 a_exposed, float a_adaptedLuminance, float4 a_cinematic, float4 a_tint, float4 a_fade)
	{
		const float3 luma = float3(0.2125, 0.7154, 0.0721);
		float blend = PPGame.x;
		float3 color = a_exposed * lerp(1.0, a_cinematic.w, blend);
		color = Saturation(color, lerp(1.0, a_cinematic.x, blend));
		color = LinearContrast(color, lerp(1.0, a_cinematic.z, blend).xxx, 0.18.xxx);
		color = ApplyLUT(max(color, 0.0));

		// ENB and ReShade LUTs grade the display-encoded image; ISGamma encodes with gamma 2.2 next.
		[branch] if (PPCreative.x > 0.0)
		{
			float3 encoded = pow(saturate(color), 1.0 / 2.2);
			float3 coord = encoded * ((PPCreative.y - 1.0) / PPCreative.y) + (0.5 / PPCreative.y);
			float3 graded = PostProcessCreativeLUT.SampleLevel(LinearSampler, coord, 0).rgb;
			color = pow(saturate(lerp(encoded, graded, PPCreative.x)), 2.2);
		}

		float luminance = dot(color, luma);
		color = lerp(color, luminance * a_tint.rgb, a_tint.w * PPGame.y);
		color = lerp(color, a_fade.rgb, a_fade.w * PPGame.z);

		float saturatedW = luminance * (1.0 - a_cinematic.x);
		float tintedW = lerp(saturatedW, luminance * a_tint.w, a_tint.w);
		float alpha = lerp(a_adaptedLuminance, a_cinematic.w * tintedW, a_cinematic.z);
		alpha = lerp(alpha, a_fade.w, a_fade.w);
		return float4(color, alpha);
	}
}
#endif
