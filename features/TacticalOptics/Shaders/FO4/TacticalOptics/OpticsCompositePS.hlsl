// FO4 Tactical Optics - Output-Resolution Optical Sensor Composite (NV1 Low-Light NVG + NV2 FLIR LWIR / ENVG-B).
// Runs in PostTonemap (HookPriority::Early, before ISGamma, HUD, and NativeOverlay) writing display-linear RGB
// directly to RT0 via FullscreenPass. Crisp at native output resolution under every upscaler (TAA, DLSS, FSR, Upscaling Custom).

#include "Common/Random.hlsli"

cbuffer TacticalOpticsCompositeCB : register(b1)
{
	uint Mode;
	float Strength;
	float WarmUpFlash;
	float TimeSec;

	float NvgNoise;
	float NvgVignette;
	float NvgDistortion;
	float AspectRatio;

	float ThermalNoise;
	float ThermalScanlines;
	float ThermalEdgeStrength;
	float IsScopeTrigger;

	float2 InvOutputSize;
	float2 InvSignalSize;
};

Texture2D<float4> TexScene : register(t0);
Texture2D<float4> TexSignal : register(t1);
SamplerState LinearSampler : register(s0);

static const uint kModeNvgGreen = 1u;
static const uint kModeNvgWhite = 2u;
static const uint kModeThermalWhiteHot = 3u;
static const uint kModeThermalBlackHot = 4u;
static const uint kModeThermalIronbow = 5u;
static const uint kModeEnvgFusion = 6u;

// Smooth zero-mean triangular-PDF temporal noise in [-1, 1] at native pixel resolution.
float SensorNoise(float2 a_pixel, float a_timeSeed)
{
	const float2 seed = floor(a_pixel) + float2(frac(a_timeSeed * 17.31) * 257.0, frac(a_timeSeed * 43.17) * 257.0);
	const float u1 = frac(52.9829189 * frac(dot(seed, float2(0.06711056, 0.00583715))));
	const float u2 = frac(37.7193121 * frac(dot(seed + 19.73, float2(0.04193711, 0.08371923))));
	return (u1 + u2) - 1.0;
}

// Sparse high-energy MCP scintillation sparkles in deep dark regions of Gen 3+ intensifier tubes.
float ScintillationSpark(float2 a_pixel, float a_timeSeed)
{
	const float2 cell = floor(a_pixel * 0.5);
	const float2 seed = cell + float2(floor(a_timeSeed * 24.0) * 13.7, floor(a_timeSeed * 24.0) * 29.3);
	const float h = frac(sin(dot(seed, float2(127.1, 311.7))) * 43758.5453);
	return smoothstep(0.9965, 0.9998, h);
}

// Aspect-correct barrel distortion normalized to screen corners so UV stays strictly inside [0, 1] (zero edge clamping streaks).
float2 ApplyBarrelDistortion(float2 a_uv, float a_amount)
{
	if (a_amount <= 1e-4)
		return a_uv;
	const float2 centered = a_uv - 0.5;
	const float2 aspectCentered = float2(centered.x * AspectRatio, centered.y);
	const float r2 = dot(aspectCentered, aspectCentered);
	const float r2Corner = 0.25 * (AspectRatio * AspectRatio + 1.0);
	const float scale = (1.0 + a_amount * r2) / (1.0 + a_amount * r2Corner);
	return saturate(centered * scale + 0.5);
}

// Calibrated CIE P43 Green Phosphor (545 nm peak) in display-linear space.
float3 MapP43GreenPhosphor(float a_luma)
{
	const float v = saturate(a_luma);
	// Display-linear phosphor curve (ISGamma applies 1/2.2 afterwards).
	const float lin = pow(v, 2.05);
	const float3 mid = float3(0.11, 0.98, 0.22);
	const float3 peak = float3(0.72, 1.00, 0.74);
	const float3 color = lerp(mid, peak, smoothstep(0.62, 1.0, v)) * lin;
	// Subtle dark phosphor emission floor so tubes have physical glow rather than dead digital black.
	return color + float3(0.0010, 0.0055, 0.0014);
}

// Calibrated CIE P45 Filmless White Phosphor (L3Harris cool cyan-white) in display-linear space.
float3 MapP45WhitePhosphor(float a_luma)
{
	const float v = saturate(a_luma);
	const float lin = pow(v, 2.05);
	const float3 mid = float3(0.48, 0.90, 1.00);
	const float3 peak = float3(0.96, 0.99, 1.00);
	const float3 color = lerp(mid, peak, smoothstep(0.58, 1.0, v)) * lin;
	return color + float3(0.0018, 0.0040, 0.0052);
}

// Perceptual FLIR Ironbow palette (display-linear RGB, smooth piecewise ramps: navy -> violet -> magenta -> orange -> gold -> white).
float3 MapIronbow(float a_t)
{
	const float t = pow(saturate(a_t), 0.90);
	float3 srgb;
	if (t < 0.16) {
		srgb = lerp(float3(0.02, 0.02, 0.12), float3(0.16, 0.04, 0.42), t / 0.16);
	} else if (t < 0.38) {
		srgb = lerp(float3(0.16, 0.04, 0.42), float3(0.58, 0.10, 0.48), (t - 0.16) / 0.22);
	} else if (t < 0.64) {
		srgb = lerp(float3(0.58, 0.10, 0.48), float3(0.96, 0.44, 0.08), (t - 0.38) / 0.26);
	} else if (t < 0.86) {
		srgb = lerp(float3(0.96, 0.44, 0.08), float3(1.00, 0.92, 0.34), (t - 0.64) / 0.22);
	} else {
		srgb = lerp(float3(1.00, 0.92, 0.34), float3(1.00, 1.00, 1.00), (t - 0.86) / 0.14);
	}
	return pow(saturate(srgb), 2.2);
}

// 3x3 Sobel gradient magnitude on the thermal field (G) & hot-target mask (B) for crisp LWIR / ENVG-B outlines.
float2 ComputeThermalEdges(float2 a_uv)
{
	const float2 step = InvSignalSize * 1.15;
	const float2 tl = TexSignal.SampleLevel(LinearSampler, a_uv + float2(-step.x, -step.y), 0).gb;
	const float2 tc = TexSignal.SampleLevel(LinearSampler, a_uv + float2(0.0, -step.y), 0).gb;
	const float2 tr = TexSignal.SampleLevel(LinearSampler, a_uv + float2(step.x, -step.y), 0).gb;
	const float2 ml = TexSignal.SampleLevel(LinearSampler, a_uv + float2(-step.x, 0.0), 0).gb;
	const float2 mr = TexSignal.SampleLevel(LinearSampler, a_uv + float2(step.x, 0.0), 0).gb;
	const float2 bl = TexSignal.SampleLevel(LinearSampler, a_uv + float2(-step.x, step.y), 0).gb;
	const float2 bc = TexSignal.SampleLevel(LinearSampler, a_uv + float2(0.0, step.y), 0).gb;
	const float2 br = TexSignal.SampleLevel(LinearSampler, a_uv + float2(step.x, step.y), 0).gb;

	const float2 gx = (tr + 2.0 * mr + br) - (tl + 2.0 * ml + bl);
	const float2 gy = (bl + 2.0 * bc + br) - (tl + 2.0 * tc + tr);
	return sqrt(gx * gx + gy * gy);
}

float4 main(float4 a_pos : SV_POSITION) : SV_Target0
{
	const float2 uv = a_pos.xy * InvOutputSize;
	const float4 baseScene = TexScene.SampleLevel(LinearSampler, uv, 0);
	const float4 rawSig = TexSignal.SampleLevel(LinearSampler, uv, 0);
	// Respect Pip-Boy screen pass-through (alpha == 0).
	if (rawSig.a < 0.5 || Strength <= 1e-4)
		return baseScene;

	const bool isNvg = (Mode == kModeNvgGreen || Mode == kModeNvgWhite || Mode == kModeEnvgFusion);
	const bool isThermal = (Mode == kModeThermalWhiteHot || Mode == kModeThermalBlackHot || Mode == kModeThermalIronbow || Mode == kModeEnvgFusion);

	// Subtle barrel distortion in optical modes (reduced for pure thermal digital display).
	const float distortAmt = isNvg ? NvgDistortion : (NvgDistortion * 0.30);
	const float2 sampleUV = ApplyBarrelDistortion(uv, distortAmt);
	const float4 sig = TexSignal.SampleLevel(LinearSampler, sampleUV, 0);
	// If barrel distortion pulled in a Pip-Boy pixel, keep world untouched cleanly.
	if (sig.a < 0.25)
		return baseScene;

	const float noise = SensorNoise(a_pos.xy, TimeSec);
	float3 opticsColor = 0.0;

	if (Mode == kModeNvgGreen || Mode == kModeNvgWhite) {
		float luma = sig.r;
		// Quantum photon shot noise scales physically with 1 / sqrt(signal): noisier in deep darks, cleaner in lit zones.
		const float shotAmp = NvgNoise * 0.090 * rsqrt(max(luma, 0.025));
		const float spark = ScintillationSpark(a_pos.xy, TimeSec) * NvgNoise * 0.24 * (1.0 - smoothstep(0.08, 0.52, luma));
		luma = saturate(luma + noise * shotAmp + spark);
		// Brief realistic photocathode power-on flash when toggling NVG on.
		luma = saturate(luma + WarmUpFlash * 0.32 * (1.0 - luma * 0.5));
		opticsColor = (Mode == kModeNvgGreen) ? MapP43GreenPhosphor(luma) : MapP45WhitePhosphor(luma);
	} else if (Mode == kModeThermalWhiteHot || Mode == kModeThermalBlackHot || Mode == kModeThermalIronbow) {
		float temp = sig.g;
		const float2 edges = ComputeThermalEdges(sampleUV);
		// LWIR digital detail enhancement (DDE) crisp local thermal boundary contrast.
		temp = saturate(temp + edges.x * 0.14 * ThermalEdgeStrength);
		// Microbolometer sensor noise + subtle horizontal readout scanlines.
		const float scan = 1.0 - ThermalScanlines * 0.07 * (0.5 + 0.5 * sin(a_pos.y * 3.14159265));
		temp = saturate((temp + noise * ThermalNoise * 0.028) * scan);

		if (Mode == kModeThermalWhiteHot) {
			// Tactical FLIR White-Hot AGC: deep charcoal cold sky, crisp mid-gray architecture, blazing white hot targets.
			const float lin = pow(temp, 1.72);
			opticsColor = lerp(float3(0.004, 0.007, 0.012), float3(1.0, 1.0, 1.0), lin);
		} else if (Mode == kModeThermalBlackHot) {
			// Tactical FLIR Black-Hot AGC: calm soft-gray cold sky/ambient (never blinding white), crisp ink-black hot targets.
			const float inv = saturate(1.0 - temp);
			const float lin = pow(inv, 2.35) * 0.56;
			opticsColor = lerp(float3(0.004, 0.005, 0.007), float3(0.94, 0.97, 1.00), lin);
		} else {
			opticsColor = MapIronbow(temp);
		}
		opticsColor += WarmUpFlash * 0.12;
	} else if (Mode == kModeEnvgFusion) {
		// L3Harris ENVG-B Fusion: P45 White Phosphor night vision background + glowing orange-amber thermal core & contour.
		float luma = sig.r;
		const float shotAmp = NvgNoise * 0.080 * rsqrt(max(luma, 0.025));
		luma = saturate(luma + noise * shotAmp + WarmUpFlash * 0.25 * (1.0 - luma * 0.5));
		const float3 nvgBase = MapP45WhitePhosphor(luma);

		const float temp = sig.g;
		const float hotMask = sig.b;
		const float2 edges = ComputeThermalEdges(sampleUV);
		const float contour = saturate(edges.y * 2.5 * ThermalEdgeStrength + edges.x * 0.75 * hotMask * ThermalEdgeStrength);
		const float coreFill = saturate((hotMask - 0.12) * 1.15) * saturate((temp - 0.34) * 1.65);

		// Amber-gold thermal highlight (display-linear) that pops unmistakably against cool P45 cyan-white while preserving 3D detail.
		const float3 thermalCoreColor = float3(1.00, 0.34, 0.02) * lerp(0.50, 1.08, temp);
		const float3 thermalEdgeColor = float3(1.00, 0.72, 0.16);
		opticsColor = lerp(nvgBase, max(nvgBase * 0.42, thermalCoreColor), coreFill * 0.64);
		opticsColor += thermalEdgeColor * contour * 1.05;
	}

	// Optical tube / goggle vignette (softer in digital thermal; respects Scope trigger slightly tighter).
	const float vigStrength = isThermal && !isNvg ? (NvgVignette * 0.40) : NvgVignette;
	if (vigStrength > 1e-3) {
		const float2 c = (uv - 0.5) * 2.0;
		const float2 ac = float2(c.x * (IsScopeTrigger > 0.5 ? AspectRatio * 0.85 : lerp(1.0, AspectRatio * 0.62, vigStrength)), c.y);
		const float r = length(ac);
		const float inner = lerp(1.15, 0.62, vigStrength);
		const float outer = lerp(1.65, 1.08, vigStrength);
		const float tubeMask = 1.0 - smoothstep(inner, outer, r);
		opticsColor *= lerp(1.0, tubeMask, saturate(vigStrength * 1.15));
	}

	const float3 finalColor = lerp(baseScene.rgb, max(opticsColor, 0.0), saturate(Strength));
	return float4(finalColor, baseScene.a);
}
