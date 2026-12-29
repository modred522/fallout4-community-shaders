#ifndef FO4_POST_PROCESSING_TONEMAP_HLSLI
#define FO4_POST_PROCESSING_TONEMAP_HLSLI

// FO4: ISHDR's tonemap consumes Post Processing in place of upstream's Composite and ColorGrading passes. The scene is
// exposed by the metered adaptation, bloom is added, and the grading LUT maps it to the display; the game's
// imagespace cinematic, tint and fade apply after the LUT in display-linear space (matching vanilla ISHDR order).

#include "FO4/LinearSampler.hlsli"
#include "FO4/PostProcessing/TonemapCB.hlsli"
#include "PostProcessing/common.hlsli"

Texture2D<float4> PostProcessLensFlare : register(t84);
StructuredBuffer<float> PostProcessAdaptation : register(t85);
Texture2D<float4> PostProcessBloom : register(t86);
Texture3D<float4> PostProcessLUT : register(t87);
Texture3D<float4> PostProcessCreativeLUT : register(t88);
Texture3D<float2> PostProcessLocalGrid : register(t89);
Texture2D<float> PostProcessLocalBlurred : register(t90);
// The frame's bright sources (Render/BrightSources.h): per source, rgb the light that reaches the camera past the scene
// and the clouds (FO4 units), a its disc's visible share.
StructuredBuffer<float4> PostProcessGlareSources : register(t91);
// Live split-screen comparison baseline 3D LUT (neutral ACES; bound only while split-screen compare is enabled).
Texture3D<float4> PostProcessBaselineLUT : register(t119);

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
		const float adapted = clamp(PostProcessAdaptation[0], PPExposure.y, PPExposure.z);
		float scale = PPExposure.x / adapted;
		// Luminance-driven night exposure compensation curve (UE 5.6 EyeAdaptation / Frostbite PBR; inactive when
		// PPNightTint.w == 0): ramps nightExposureOffset from -5.0 EV (day / lit streets) to -9.5 EV (dark wilderness).
		if (PPNightTint.w != 0.0) {
			const float darkWeight = 1.0 - smoothstep(-9.5, -5.0, log2(max(adapted, 1e-6)));
			scale *= exp2(PPNightTint.w * darkWeight);
		}
		return scale;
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

	// Physical film halation: exposure-invariant red-orange emulsion back-scatter around strong highlights (> 1.10 exposed),
	// reusing the existing Jimenez half-res bloom pyramid (zero extra render passes; 0 when PPCamera0.w == 0).
	float3 FilmHalation(float2 a_uv, float2 a_pixel, float a_exposure)
	{
		[branch] if (PPCamera0.w <= 0.0 || PPBloom.z <= 0.5) return 0.0;
		const float2 step = a_pixel * (PPBloom.y * 3.5);
		float3 wide = PostProcessBloom.SampleLevel(LinearSampler, a_uv, 0).rgb * 0.28;
		wide += PostProcessBloom.SampleLevel(LinearSampler, a_uv + float2(step.x, 0.0), 0).rgb * 0.18;
		wide += PostProcessBloom.SampleLevel(LinearSampler, a_uv - float2(step.x, 0.0), 0).rgb * 0.18;
		wide += PostProcessBloom.SampleLevel(LinearSampler, a_uv + float2(0.0, step.y), 0).rgb * 0.18;
		wide += PostProcessBloom.SampleLevel(LinearSampler, a_uv - float2(0.0, step.y), 0).rgb * 0.18;
		const float exposedLuma = Color::RGBToLuminance(wide) * a_exposure;
		const float excess = max(exposedLuma - 1.45, 0.0);
		const float response = excess / (1.0 + 0.12 * excess);
		// Emulsion anti-halation layer transmission favors long-wavelength red/amber.
		const float3 tint = float3(1.0, 0.24, 0.04);
		return tint * (response * 0.24 * PPCamera0.w);
	}

	bool SplitBaselineSide(float a_screenX)
	{
		return PPSplit.x > 0.0 && PPSplit.w > 0.5 && a_screenX < PPSplit.x;
	}

	// 5-tap Catmull-Rom bicubic upsample of quarter-resolution physical lens flare (eliminates bilinear blockiness).
	float3 SampleLensFlare(float2 a_uv)
	{
		uint w, h;
		PostProcessLensFlare.GetDimensions(w, h);
		if (w == 0u || h == 0u)
			return 0.0;
		const float2 texSize = float2(w, h);
		const float2 samplePos = a_uv * texSize;
		const float2 tc = floor(samplePos - 0.5) + 0.5;
		const float2 f = samplePos - tc;
		const float2 f2 = f * f;
		const float2 f3 = f2 * f;

		const float2 w0 = f2 - 0.5 * (f3 + f);
		const float2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
		const float2 w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
		const float2 w3 = 0.5 * (f3 - f2);

		const float2 w12 = w1 + w2;
		const float2 tc0 = (tc - 1.0) / texSize;
		const float2 tc12 = (tc + w2 / max(w12, 1e-4)) / texSize;
		const float2 tc3 = (tc + 2.0) / texSize;

		const float3 result =
			PostProcessLensFlare.SampleLevel(LinearSampler, float2(tc12.x, tc0.y), 0).rgb * (w12.x * w0.y) +
			PostProcessLensFlare.SampleLevel(LinearSampler, float2(tc0.x, tc12.y), 0).rgb * (w0.x * w12.y) +
			PostProcessLensFlare.SampleLevel(LinearSampler, float2(tc12.x, tc12.y), 0).rgb * (w12.x * w12.y) +
			PostProcessLensFlare.SampleLevel(LinearSampler, float2(tc3.x, tc12.y), 0).rgb * (w3.x * w12.y) +
			PostProcessLensFlare.SampleLevel(LinearSampler, float2(tc12.x, tc3.y), 0).rgb * (w12.x * w3.y);
		return max(result, 0.0);
	}

	// Physical lens cosine-fourth optical vignetting (UE 5.6 PostProcessTonemap.usf ComputeVignetteMask),
	// with optional aperture-coupled boost (PPCamera3.z) at wide F-numbers.
	float3 ApplyVignette(float3 a_color, float2 a_screenUV)
	{
		const float strength = saturate(PPCamera0.y + PPCamera3.z);
		[branch] if (strength <= 0.0) return a_color;
		const float2 centered = (a_screenUV - 0.5) * 2.0;
		const float softness = max(PPCamera0.z, 0.15);
		const float r2 = dot(centered, centered) * (0.25 + 0.55 * (1.0 - softness));
		const float cos2 = rcp(1.0 + r2);
		const float mask = lerp(1.0, cos2 * cos2, strength);
		return a_color * mask;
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
	// When PPLocal3.z > 0.5, PostProcessLocalBlurred (t90) holds the half-res signed log2 Exposure Fusion gain
	// log2(targetLuma_half / baseLuma_half) from CS_FusionBlendFinal so full-resolution pixel detail is preserved 1:1.
	float LocalExposure(float3 a_scene, float2 a_uv, float a_globalExposure, float a_exposedMiddleGrey)
	{
		[branch] if (PPLocal3.z > 0.5)
		{
			const float logGain = clamp(PostProcessLocalBlurred.SampleLevel(LinearSampler, a_uv, 0), -4.0, 4.0);
			return exp2(logGain * PPLocal0.x);
		}
		float sceneLog = SceneLogLuminance(a_scene);
		float baseLog = ResolveBaseLuminance(sceneLog, a_uv);
		float exposedBase = baseLog + log2(max(a_globalExposure, 1e-30));
		float centeredBase = exposedBase - (log2(a_exposedMiddleGrey) + PPLocal1.y);
		float adjustment = RemapBaseContrast(centeredBase) - centeredBase;
		adjustment += (sceneLog - baseLog) * (PPLocal0.w - 1.0);
		return exp2(clamp(adjustment * PPLocal0.x, -8.0, 8.0));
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

	// Upstream Composite: scene * global exposure * local exposure + bloom * global exposure. FO4 adds the glare and
	// optional quarter-res physical lens flare with the bloom, plus exposure-invariant film halation on the active side.
	float3 Expose(float3 a_scene, float2 a_uv, float a_screenX = 1.0)
	{
		const float2 pixel = fwidth(a_uv);
		const float3 bloom = PPBloom.z > 0.5 ? Bloom(a_uv, pixel) : 0.0;
		const float3 scene = max(a_scene, 0.0);
		const float exposure = Exposure();
		float local = 1.0;
		[branch] if (PPLocal0.x > 0.0)
			local = LocalExposure(scene, a_uv, exposure, PPExposure.w > 0.5 ? PPExposure.x : 0.18);
		const bool activeSide = !SplitBaselineSide(a_screenX);
		float3 lensFlare = 0.0;
		[branch] if (activeSide && PPCamera2.x > 0.0)
			lensFlare = SampleLensFlare(a_uv);
		float3 halation = 0.0;
		[branch] if (activeSide && PPCamera0.w > 0.0)
			halation = FilmHalation(a_uv, pixel, exposure);
		return scene * exposure * local + (bloom + Glare(a_uv) + lensFlare) * exposure + halation;
	}

	// Upstream Purkinje effect (Cao et al. 2008, NIH PMC2630540; vendor/community-shaders-shared Composite/composite.ps.hlsl):
	// physiological rod-cone interaction in LMSR space that shifts low-light tones cool/blue without collapsing hue diversity.
	float3 PurkinjeShiftCao(float3 a_color, float a_night)
	{
		if (a_night < 1e-5)
			return a_color;

		static const float4x3 kRGB2LMSR = float4x3(
											  0.31670331, 0.70299344, 0.08120592,
											  0.10129085, 0.72118661, 0.12041039,
											  0.01451538, 0.05643031, 0.53416779,
											  0.01724063, 0.60147464, 0.40056206) *
		                                  24.303;
		static const float3x3 kLMS2RGB = float3x3(
											 4.57829597, -4.48749114, 0.31554848,
											 -0.63342362, 2.03236026, -0.36183302,
											 -0.05749394, -0.09275939, 1.90172089) /
		                                 24.303;
		static const float3 kM = float3(0.63721, 0.39242, 1.6064);
		static const float kK = 45.0;
		static const float kS = 10.0;
		static const float k3 = 0.6;
		static const float k5 = 0.2;
		static const float k6 = 0.29;
		static const float kRw = 0.139;
		static const float kP = 0.6189;
		static const float kLogExposure = 380.0;
		static const float kKS = kK / kS;

		float4 lmsr = mul(kRGB2LMSR, max(a_color, 0.0) * kLogExposure);
		float3 wTerms = float3(k5, k5, k6) * lmsr.w;
		float3 g = rsqrt(1.0 + (0.33 / kM) * (lmsr.xyz + wTerms));
		float gx = g.x / kM.x;
		float gy = g.y / kM.y;
		float gz = g.z / kM.z;
		float k5w = k5 * lmsr.w;
		float rcGR = kKS * ((1.0 + kRw * k3) * gy - (k3 + kRw) * gx) * k5w;
		float rcBY = kKS * (k6 * gz - k3 * (kP * k5 * gx + (1.0 - kP) * k5 * gy)) * lmsr.w;
		float rcLM = kK * (kP * gx + (1.0 - kP) * gy) * k5w;
		float halfGR = 0.5 * rcGR;
		float3 lmsGain = float3(-halfGR + 0.5 * rcLM, halfGR + 0.5 * rcLM, rcBY + rcLM) * a_night;
		return max(mul(kLMS2RGB, lmsr.rgb + lmsGain) / kLogExposure, 0.0);
	}

	// Night vision (Cao et al. 2008 LMSR rod-cone shift), then the night tint on the darker tones (bright lamps keep
	// their color): the clamped adapted level gates the night vision as the rods saturate in daylight, and each pixel's
	// own level keeps bright lamps in colour.
	float3 Night(float3 a_exposed)
	{
		float3 color = a_exposed;
		[branch] if (PPNight.x > 0.0)
		{
			const float adapted = clamp(PostProcessAdaptation[0], PPExposure.y, PPExposure.z);
			float level = log2(max(adapted, 1e-6));
			float mix = PPNight.x * (1.0 - saturate((level - PPNight.z) / (PPNight.y - PPNight.z)));
			const float pixel = level + log2(max(Color::RGBToLuminance(color), 1e-8) / max(PPExposure.x, 1e-6));
			mix *= 1.0 - smoothstep(PPNight.z, PPNight.y, pixel);
			if (mix > 1e-3)
				color = PurkinjeShiftCao(color, mix);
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

	float3 ApplyLUT(float3 a_color, bool a_baseline = false)
	{
		float3 coord = LinearToLog(a_color + LogToLinear(0.0));
		coord = coord * ((LutSize - 1.0) / LutSize) + (0.5 / LutSize);
		float3 graded;
		float3 black;
		[branch] if (a_baseline)
		{
			graded = PostProcessBaselineLUT.SampleLevel(LinearSampler, coord, 0).rgb;
			black = PostProcessBaselineLUT.Load(int4(0, 0, 0, 0)).rgb;
		}
		else
		{
			graded = PostProcessLUT.SampleLevel(LinearSampler, coord, 0).rgb;
			black = PostProcessLUT.Load(int4(0, 0, 0, 0)).rgb;
		}
		// Exact linear black-point normalization (matches ACES ODT YToLinCV: (Y - Y_min) / (Y_max - Y_min));
		// identity for curves whose zero input already maps to 0 (GT7, AgX, Reinhard).
		return saturate((graded - black) / max(1.0 - black, 1e-4));
	}

	// a_cinematic is ISHDR's (saturation, unused, contrast, brightness); the alpha follows the vanilla expression.
	float4 Grade(float3 a_exposed, float a_adaptedLuminance, float4 a_cinematic, float4 a_tint, float4 a_fade, float2 a_screenUV = float2(1.0, 0.5))
	{
		const float3 luma = float3(0.2125, 0.7154, 0.0721);
		const bool baselineSide = SplitBaselineSide(a_screenUV.x);
		float3 color = ApplyLUT(max(Night(a_exposed), 0.0), baselineSide);

		// ENB and ReShade LUTs grade the display-encoded image; ISGamma encodes with gamma 2.2 next.
		[branch] if (!baselineSide && PPCreative.x > 0.0)
		{
			float3 encoded = pow(saturate(color), 1.0 / 2.2);
			float3 coord = encoded * ((PPCreative.y - 1.0) / PPCreative.y) + (0.5 / PPCreative.y);
			float3 graded = PostProcessCreativeLUT.SampleLevel(LinearSampler, coord, 0).rgb;
			color = pow(saturate(lerp(encoded, graded, PPCreative.x)), 2.2);
		}

		// Vanilla ISHDR.hlsl post-tonemap display-linear order and linear contrast around adaptedLuminance:
		// saturation -> tint -> brightness & contrast -> fade.
		const float blend = PPGame.x;
		const float luminance = dot(color, luma);
		color = lerp(luminance.xxx, color, lerp(1.0, a_cinematic.x, blend));
		color = lerp(color, luminance * a_tint.rgb, a_tint.w * PPGame.y);
		color = max(lerp(a_adaptedLuminance.xxx, lerp(1.0, a_cinematic.w, blend) * color, lerp(1.0, a_cinematic.z, blend)), 0.0);
		color = lerp(color, a_fade.rgb, a_fade.w * PPGame.z);
		if (!baselineSide)
			color = ApplyVignette(color, a_screenUV);

		float saturatedW = luminance * (1.0 - a_cinematic.x);
		float tintedW = lerp(saturatedW, luminance * a_tint.w, a_tint.w);
		float alpha = lerp(a_adaptedLuminance, a_cinematic.w * tintedW, a_cinematic.z);
		alpha = lerp(alpha, a_fade.w, a_fade.w);
		return float4(color, alpha);
	}
}
#endif
