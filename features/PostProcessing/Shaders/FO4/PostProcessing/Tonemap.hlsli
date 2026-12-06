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
	// Local exposure: x strength (0 off), y highlight and z shadow contrast, w detail strength.
	float4 PPLocal0;
	// x broad base blend, y middle grey bias, z highlight and w shadow threshold.
	float4 PPLocal1;
	// x knee width, y halo limit (stops; 8 or more is off), z and w the log luminance range.
	float4 PPLocal2;
	// xy analysed size.
	float4 PPLocal3;
	// Scene grade (SceneGrade): x exposure scale, y luminance contrast around the exposed middle grey, z saturation, w 1 =
	// on (neutral is skipped).
	float4 PPGrade;
	// The white balance: rows of a BT.709 3x3 matrix.
	float4 PPWhiteBalance[3];
	// rgb tint color (luminance 1), a its strength.
	float4 PPGradeTint;
	// The camera's glare (Glare): x strength (0 off), y one over the reach squared (per square degree), w the number of
	// sources.
	float4 PPGlare;
	// xy the view's half extents at unit depth (one over the projection's x and y scales).
	float4 PPGlareView;
	// Per source: xyz its unit direction in view space (x right, y up, z forward), w its disc's angular radius (radians).
	float4 PPGlareSource[2];
};

StructuredBuffer<float> PostProcessAdaptation : register(t85);
Texture2D<float4> PostProcessBloom : register(t86);
Texture3D<float4> PostProcessLUT : register(t87);
Texture3D<float4> PostProcessCreativeLUT : register(t88);
Texture3D<float2> PostProcessLocalGrid : register(t89);
Texture2D<float> PostProcessLocalBlurred : register(t90);
// The frame's bright sources (Render/BrightSources.h): per source, rgb the light that reaches the camera past the scene
// and the clouds (FO4 units), a its disc's visible share.
StructuredBuffer<float4> PostProcessGlareSources : register(t91);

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

	float SceneLogLuminance(float3 a_scene)
	{
		return clamp(log2(max(Color::RGBToLuminance(a_scene), exp2(PPLocal2.z))), PPLocal2.z, PPLocal2.w);
	}

	// Upstream Composite's local exposure base: the edge-aware grid (64-pixel tiles, trilinear over luminance bins)
	// blended with the broad blur. FO4 changes: the grid is sliced by this pixel's own luminance, as a bilateral grid
	// slice is defined (Chen et al. 2007), not by a nearest load of the analysed image, which differs in size once an
	// upscaler runs between the analysis and ISHDR; and the broad blur may stray from the grid by at most the halo
	// limit (a soft clamp), which keeps its smoothing on gentle gradients but caps the halo next to strong edges.
	float ResolveBaseLuminance(float a_sceneLog, float2 a_uv)
	{
		float logMin = PPLocal2.z, logMax = PPLocal2.w;
		float normalizedLog = saturate((a_sceneLog - logMin) / (logMax - logMin));
		uint gridWidth, gridHeight, gridDepth;
		PostProcessLocalGrid.GetDimensions(gridWidth, gridHeight, gridDepth);
		float3 gridUV;
		gridUV.xy = a_uv * PPLocal3.xy / (64.0 * float2(gridWidth, gridHeight));
		gridUV.z = (normalizedLog * (gridDepth - 1) + 0.5) / gridDepth;
		float2 moments = PostProcessLocalGrid.SampleLevel(LinearSampler, gridUV, 0);
		float broad = PostProcessLocalBlurred.SampleLevel(LinearSampler, a_uv, 0);
		float bilateral = moments.y >= 0.001 ? lerp(logMin, logMax, moments.x / moments.y) : broad;
		float deviation = broad - bilateral;
		float limit = PPLocal2.y;
		if (limit < 8.0)
			deviation = limit * tanh(deviation / limit);
		return bilateral + deviation * PPLocal1.x;
	}

	// Replaces upstream RemapBaseContrast, whose release of the protected range turns non-monotonic (brighter
	// regions end darker) for contrast at or below 0.5 with a threshold strength under 0.5, and whose highlight clamp
	// flattens whole bands. This is the soft-knee compressor curve (Giannoulis, Massberg and Reiss 2012): slope 1
	// inside the threshold, the chosen contrast beyond it, a quadratic blend over the knee; monotonic and C1 for any
	// setting, the same for highlights and shadows, and upstream's default curve when the knee is 0.
	float RemapBaseContrast(float a_centeredBase)
	{
		bool highlight = a_centeredBase >= 0.0;
		float magnitude = abs(a_centeredBase);
		float contrast = highlight ? PPLocal0.y : PPLocal0.z;
		float threshold = highlight ? PPLocal1.z : PPLocal1.w;
		float knee = min(PPLocal2.x, 2.0 * threshold);
		float kneeStart = threshold - 0.5 * knee;
		float remapped = magnitude;
		if (magnitude >= threshold + 0.5 * knee)
			remapped = threshold + (magnitude - threshold) * contrast;
		else if (magnitude > kneeStart)
			remapped = magnitude + (contrast - 1.0) * (magnitude - kneeStart) * (magnitude - kneeStart) / (2.0 * knee);
		return highlight ? remapped : -remapped;
	}

	// Upstream ComputeLocalExposure: the multiplier on the globally exposed scene, pivoting on the metered middle grey.
	float LocalExposure(float3 a_scene, float2 a_uv, float a_globalExposure, float a_exposedMiddleGrey)
	{
		float sceneLog = SceneLogLuminance(a_scene);
		float baseLog = ResolveBaseLuminance(sceneLog, a_uv);
		float exposedBase = baseLog + log2(max(a_globalExposure, 1e-30));
		float centeredBase = exposedBase - (log2(a_exposedMiddleGrey) + PPLocal1.y);
		float adjustment = RemapBaseContrast(centeredBase) - centeredBase;
		adjustment += (sceneLog - baseLog) * (PPLocal0.w - 1.0);
		return exp2(clamp(adjustment * PPLocal0.x, -8.0, 8.0));
	}

	// The scene grade on the exposed scene, for the frame's conditions without rebuilding the LUT (Post Processing's
	// SceneGrade): white balance, an exposure scale, luminance contrast around the exposed middle grey, saturation and a
	// tint. It runs before the night tint, the LUT and the HDR split, so both outputs take it; skipped while neutral.
	float3 SceneGrade(float3 a_exposed)
	{
		[branch] if (PPGrade.w < 0.5) return a_exposed;
		float3 color = mul(float3x3(PPWhiteBalance[0].xyz, PPWhiteBalance[1].xyz, PPWhiteBalance[2].xyz), a_exposed) * PPGrade.x;
		const float luminance = Color::RGBToLuminance(color);
		const float middleGrey = PPExposure.w > 0.5 ? PPExposure.x : 0.18;
		const float contrast = pow(max(luminance, 1e-6) / middleGrey, PPGrade.y - 1.0);
		color = max(lerp(luminance * contrast, color * contrast, PPGrade.z), 0.0);
		return lerp(color, color * PPGradeTint.rgb, PPGradeTint.a);
	}

	// The camera's glare around the bright sources: the eye's veiling glare after Stiles and Holladay, 10 E / theta^2 with
	// theta in degrees (the pi: FO4 units carry no 1/pi, so a white surface lit by E has radiance E), softened inside the
	// disc, faded past the reach, times the strength. Not metered and not locally exposed, like a lens's veil.
	float3 Glare(float2 a_uv)
	{
		float3 glare = 0.0;
		[branch] if (PPGlare.x <= 0.0) return glare;
		const float2 ndc = a_uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
		const float3 view = normalize(float3(ndc * PPGlareView.xy, 1.0));
		const uint count = min((uint)PPGlare.w, 2u);
		for (uint i = 0; i < count; ++i) {
			const float3 source = PPGlareSource[i].xyz;
			const float angle = degrees(atan2(length(cross(view, source)), dot(view, source)));
			const float core = degrees(PPGlareSource[i].w);
			const float veil = 10.0 * 3.14159265 / (angle * angle + core * core);
			glare += PostProcessGlareSources[i].rgb * veil * exp(-angle * angle * PPGlare.y);
		}
		return glare * PPGlare.x;
	}

	// Upstream Composite: scene * global exposure * local exposure + bloom * global exposure, then the scene grade. FO4
	// adds the glare with the bloom.
	float3 Expose(float3 a_scene, float2 a_uv)
	{
		float3 bloom = PPBloom.z > 0.5 ? Bloom(a_uv, fwidth(a_uv)) : 0.0;
		float3 scene = max(a_scene, 0.0);
		float exposure = Exposure();
		float local = 1.0;
		[branch] if (PPLocal0.x > 0.0)
			local = LocalExposure(scene, a_uv, exposure, PPExposure.w > 0.5 ? PPExposure.x : 0.18);
		return SceneGrade(scene * exposure * local + (bloom + Glare(a_uv)) * exposure);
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

	// Night vision (PurkinjeScotopic, PPNightTint.w; weather framework W3.7): Jensen et al. 2000 (Night Rendering,
	// UUCS-00-016 section 3.1). By a_night, the rods' share (1 - s there), the chromaticity moves toward a desaturated
	// blue, (x, y) = (0.29, 0.28): the mean they measured over the dark parts of ten realist night paintings (standard
	// deviation 0.03), not the bluest, (0.25, 0.25), they chose to allow for the printing process (a screen has none;
	// at (0.25, 0.25) a white turned 2.8 times as blue as red, at the mean 1.4). The
	// luminance to the scotopic one scaled so a white field keeps its own: V from Larson, Rushmeier and Piatko 1997 eq. 13,
	// Y (1.33 (1 + (Y + Z) / X) - 1.68) (fitted to the Macbeth chart), and Y / V of the D65 white, 0.3886 (Jensen et al.'s
	// 0.4468 is the same ratio for their white). Reds darken, blues brighten, colour fades.
	float3 Scotopic(float3 a_color, float a_night)
	{
		const float3x3 toXYZ = float3x3(0.4124, 0.3576, 0.1805, 0.2126, 0.7152, 0.0722, 0.0193, 0.1192, 0.9505);
		const float3x3 toRGB = float3x3(3.2406, -1.5372, -0.4986, -0.9689, 1.8758, 0.0415, 0.0557, -0.2040, 1.0570);
		const float3 xyz = mul(toXYZ, max(a_color, 0.0));
		const float sum = xyz.x + xyz.y + xyz.z;
		[branch] if (sum <= 1e-8) return a_color;
		const float scotopic = max(xyz.y * (1.33 * (1.0 + (xyz.y + xyz.z) / max(xyz.x, 1e-8)) - 1.68), 0.0);
		const float2 chroma = lerp(xyz.xy / sum, float2(0.29, 0.28), a_night);
		const float luminance = lerp(xyz.y, 0.3886 * scotopic, a_night);
		return max(mul(toRGB, float3(chroma.x, chroma.y, 1.0 - chroma.x - chroma.y) * (luminance / chroma.y)), 0.0);
	}

	// Purkinje by the adapted level, then the night tint on the darker tones (bright lamps keep their color). Under
	// PurkinjeScotopic night vision instead (Scotopic): the adapted level gates it as the rods saturate in daylight, and
	// each pixel's own level (its exposed luminance back at the adapted scale) keeps bright lamps in colour, as Jensen
	// et al.'s rod saturation follows each pixel's luminance (cubic smoothstep, as theirs, between the full and start
	// levels).
	float3 Night(float3 a_exposed)
	{
		float3 color = a_exposed;
		[branch] if (PPNight.x > 0.0)
		{
			float level = log2(max(PostProcessAdaptation[0], 1e-6));
			float mix = PPNight.x * (1.0 - saturate((level - PPNight.z) / (PPNight.y - PPNight.z)));
			[branch] if (PPNightTint.w > 0.5)
			{
				const float pixel = level + log2(max(Color::RGBToLuminance(color), 1e-8) / max(PPExposure.x, 1e-6));
				mix *= 1.0 - smoothstep(PPNight.z, PPNight.y, pixel);
				if (mix > 1e-3)
					color = Scotopic(color, mix);
			}
			else if (mix > 1e-3)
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
