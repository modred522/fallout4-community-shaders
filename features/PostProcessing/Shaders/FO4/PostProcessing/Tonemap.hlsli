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
	// x Purkinje strength, y fade-in and z full levels (log2 adapted luminance), w night tint weight.
	float4 PPNight;
	// Night tint color with luminance 1.
	float4 PPNightTint;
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

	// Upstream Composite's Purkinje shift (https://www.ncbi.nlm.nih.gov/pmc/articles/PMC2630540/pdf/nihms80286.pdf):
	// the blue shift of rod vision in low light, applied to the exposed image.
	static const float4x3 RGB2LMSR = float4x3(
										 0.31670331, 0.70299344, 0.08120592,
										 0.10129085, 0.72118661, 0.12041039,
										 0.01451538, 0.05643031, 0.53416779,
										 0.01724063, 0.60147464, 0.40056206) *
	                                 24.303;
	static const float3x3 LMS2RGB = float3x3(
										4.57829597, -4.48749114, 0.31554848,
										-0.63342362, 2.03236026, -0.36183302,
										-0.05749394, -0.09275939, 1.90172089) /
	                                24.303;

	float3 PurkinjeShift(float3 c, float nightAdaptation)
	{
		const float3 m = float3(0.63721, 0.39242, 1.6064);
		const float K = 45.0, S = 10.0, k3 = 0.6, k5 = 0.2, k6 = 0.29, rw = 0.139, p = 0.6189, logExposure = 380.0;
		float4 lmsr = mul(RGB2LMSR, c * logExposure);
		float3 g = rsqrt(1 + (0.33 / m) * (lmsr.xyz + float3(k5, k5, k6) * lmsr.w));
		float gx = g.x / m.x, gy = g.y / m.y, gz = g.z / m.z;
		float rc_gr = (K / S) * ((1.0 + rw * k3) * gy - (k3 + rw) * gx) * k5 * lmsr.w;
		float rc_by = (K / S) * (k6 * gz - k3 * (p * k5 * gx + (1.0 - p) * k5 * gy)) * lmsr.w;
		float rc_lm = K * (p * gx + (1.0 - p) * gy) * k5 * lmsr.w;
		float3 gain = float3(-0.5 * rc_gr + 0.5 * rc_lm, 0.5 * rc_gr + 0.5 * rc_lm, rc_by + rc_lm) * nightAdaptation;
		return mul(LMS2RGB, lmsr.rgb + gain) / logExposure;
	}

	// Purkinje by the adapted level, then the night tint on the darker tones (bright lamps keep their color).
	float3 Night(float3 a_exposed)
	{
		float3 color = a_exposed;
		[branch] if (PPNight.x > 0.0)
		{
			float level = log2(max(PostProcessAdaptation[0], 1e-6));
			float mix = PPNight.x * (1.0 - saturate((level - PPNight.z) / (PPNight.y - PPNight.z)));
			if (mix > 1e-3)
				color = max(PurkinjeShift(color, mix), 0.0);
		}
		[branch] if (PPNight.w > 0.0)
		{
			float weight = PPNight.w * (1.0 - smoothstep(0.05, 0.6, Color::RGBToLuminance(color)));
			color = lerp(color, color * PPNightTint.rgb, weight);
		}
		return color;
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
		float3 color = Night(a_exposed) * lerp(1.0, a_cinematic.w, blend);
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
