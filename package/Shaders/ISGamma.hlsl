// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 northaxosky
#include "FO4/ImageSpaceVS.hlsli"

#ifdef HDR_OUTPUT
#	include "FO4/HDRDisplay.hlsli"
#endif

#if defined(PSHADER) && defined(POSTPROCESS) && !defined(LINEARIZE)
#	include "FO4/PostProcessing/TonemapCB.hlsli"
#endif

#ifdef PSHADER
#	ifdef LUT
// Row 0 is never read but keeps LUTWeights at its stock row.
cbuffer ISGammaConstants : register(b2)
{
	float4 dynamicResolutionInfos;
	float4 LUTWeights;
};
#	endif

Texture2D<float4> Image : register(t0);
SamplerState ImageSampler : register(s0);
#	ifdef LUT
Texture3D<float4> LUT0 : register(t3);
SamplerState LUT0Sampler : register(s3);
Texture3D<float4> LUT1 : register(t4);
SamplerState LUT1Sampler : register(s4);
Texture3D<float4> LUT2 : register(t5);
SamplerState LUT2Sampler : register(s5);
Texture3D<float4> LUT3 : register(t6);
SamplerState LUT3Sampler : register(s6);
#	endif

typedef VS_OUTPUT PS_INPUT;

#	ifdef LINEARIZE
static const float GammaExponent = 2.2;
#	else
static const float GammaExponent = 1.0 / 2.2;
#	endif

static const float LUTScale = 15.0 / 16.0;
static const float LUTBias = 0.5 / 16.0;

#	ifdef LUT
float3 SampleLUTs(float3 encoded)
{
	float3 lutCoord = encoded * LUTScale + LUTBias;
	return LUT0.Sample(LUT0Sampler, lutCoord).rgb * LUTWeights.x +
	       LUT1.Sample(LUT1Sampler, lutCoord).rgb * LUTWeights.y +
	       LUT2.Sample(LUT2Sampler, lutCoord).rgb * LUTWeights.z +
	       LUT3.Sample(LUT3Sampler, lutCoord).rgb * LUTWeights.w;
}
#	endif

#	if defined(POSTPROCESS) && !defined(LINEARIZE)
// AMD FidelityFX CAS 5-tap contrast-adaptive sharpening (Kramer 2019; runs pre-HUD on ISGamma input, 0 cost when off).
float3 ApplyCAS(float3 a_center, float2 a_uv, float2 a_stepX, float2 a_stepY, float a_strength)
{
	const float3 b = max(Image.SampleLevel(ImageSampler, a_uv - a_stepY, 0).rgb, 0.0);
	const float3 d = max(Image.SampleLevel(ImageSampler, a_uv - a_stepX, 0).rgb, 0.0);
	const float3 e = max(a_center, 0.0);
	const float3 f = max(Image.SampleLevel(ImageSampler, a_uv + a_stepX, 0).rgb, 0.0);
	const float3 h = max(Image.SampleLevel(ImageSampler, a_uv + a_stepY, 0).rgb, 0.0);

	// Evaluate contrast envelope in perceptual sqrt space to suppress highlight ringing.
	const float3 sb = sqrt(b), sd = sqrt(d), se = sqrt(e), sf = sqrt(f), sh = sqrt(h);
	const float3 minC = min(se, min(min(sb, sh), min(sd, sf)));
	const float3 maxC = max(se, max(max(sb, sh), max(sd, sf)));
	const float3 amp = saturate(min(minC, 1.0 - maxC) / max(maxC, 1e-4));
	const float3 w = -sqrt(amp) * (0.125 * saturate(a_strength));
	const float3 sharp = (se + (sb + sd + sf + sh) * w) / (1.0 + 4.0 * w);
	return max(sharp * sharp, 0.0);
}

// Corner-normalized radial optical distortion (positive = wide-angle barrel, negative = telephoto pincushion).
// Strictly keeps sample coordinates inside the active render viewport with zero black borders or edge streaks.
float2 ComputeDistortedUV(float2 a_uv, float2 a_screenUV, float2 a_uvPerScreen, float a_amount, float a_aspect, out float2 a_outScreenUV)
{
	const float2 centered = a_screenUV - 0.5;
	const float2 aspectCentered = float2(centered.x * a_aspect, centered.y);
	const float r2 = dot(aspectCentered, aspectCentered);
	const float r2Corner = 0.25 * (a_aspect * a_aspect + 1.0);
	// Normalize scale at screen corners (barrel) or center (pincushion) so UV stays within [0, 1].
	const float scale = a_amount >= 0.0 ?
	                        ((1.0 + a_amount * r2) / (1.0 + a_amount * r2Corner)) :
	                        (1.0 + a_amount * (r2 - r2Corner));
	a_outScreenUV = saturate(centered * scale + 0.5);
	return a_uv + (a_outScreenUV - a_screenUV) * a_uvPerScreen;
}

// Field-curvature peripheral lens softness (0 sampling cost over the sharp central 70%+ of the frame).
float3 ApplyPeripheralSoftness(float3 a_center, float2 a_uv, float2 a_screenUV, float2 a_uvPerScreen, float2 a_pixelPos, float a_strength, float a_falloff, float a_aspect)
{
	const float2 centered = (a_screenUV - 0.5) * float2(a_aspect, 1.0);
	const float cornerR = 0.5 * sqrt(a_aspect * a_aspect + 1.0);
	const float normR = saturate(length(centered) / max(cornerR, 1e-4));
	const float edgeWeight = pow(normR, max(a_falloff, 1.0)) * saturate(a_strength);
	[branch] if (edgeWeight <= 0.005) return a_center;

	static const float2 kDisk8[8] = {
		float2(0.3536, 0.0000),
		float2(-0.2500, 0.4330),
		float2(-0.3536, -0.3536),
		float2(0.5590, -0.3227),
		float2(0.0000, 0.7071),
		float2(-0.7660, 0.2053),
		float2(0.4500, 0.7794),
		float2(-0.1736, -0.9848)
	};
	const float rot = frac(52.9829189 * frac(dot(floor(a_pixelPos), float2(0.06711056, 0.00583715)))) * 6.2831853;
	float s, c;
	sincos(rot, s, c);
	const float2 radiusUV = float2(1.0 / max(a_aspect, 0.5), 1.0) * (edgeWeight * 0.0055) * a_uvPerScreen;
	float3 blurred = 0.0;
	[unroll] for (uint i = 0u; i < 8u; ++i)
	{
		const float2 d = kDisk8[i];
		const float2 off = float2(d.x * c - d.y * s, d.x * s + d.y * c) * radiusUV;
		blurred += max(Image.SampleLevel(ImageSampler, a_uv + off, 0).rgb, 0.0);
	}
	return lerp(a_center, blurred * 0.125, saturate(edgeWeight * 1.15));
}

// Physical 3-channel radial lens chromatic aberration (0 shift at center, configurable corner falloff power).
float3 ApplyChromaticAberration(float3 a_color, float2 a_uv, float2 a_screenUV, float2 a_uvPerScreen, float a_strength, float a_falloff, float a_aspect)
{
	const float2 fromCenter = a_screenUV - 0.5;
	const float cornerR = 0.5 * sqrt(a_aspect * a_aspect + 1.0);
	const float normR = saturate(length(fromCenter * float2(a_aspect, 1.0)) / max(cornerR, 1e-4));
	const float fringe = pow(normR, max(a_falloff, 1.0));
	[branch] if (fringe <= 0.001) return a_color;

	const float2 radialDir = fromCenter * a_uvPerScreen;
	const float2 baseShift = radialDir * (fringe * a_strength * 0.0095);
	const float r = Image.SampleLevel(ImageSampler, a_uv + baseShift, 0).r;
	const float g = Image.SampleLevel(ImageSampler, a_uv + baseShift * 0.18, 0).g;
	const float b = Image.SampleLevel(ImageSampler, a_uv - baseShift * 0.85, 0).b;
	return float3(r, g, b);
}

// Luminance-weighted organic film grain (UE 5.6 PostProcessTonemap.usf envelope: strongest in midtones/shadows,
// fades cleanly to 0 in true black and peak highlights; temporal phase prevents screen-locked static noise).
float3 ApplyFilmGrain(float3 a_encoded, float2 a_pixelPos, float a_strength, float a_size, float a_phase)
{
	const float2 cell = floor(a_pixelPos / max(a_size, 0.5));
	const float2 seed = cell + float2(a_phase * 17.31, a_phase * 43.17);
	const float u1 = frac(52.9829189 * frac(dot(seed, float2(0.06711056, 0.00583715))));
	const float u2 = frac(37.7193121 * frac(dot(seed + 19.73, float2(0.04193711, 0.08371923))));
	const float noise = (u1 + u2) - 1.0;  // Triangular zero-mean [-1, 1]
	const float luma = dot(a_encoded, float3(0.2126, 0.7152, 0.0722));
	const float env = pow(saturate(4.0 * luma * (1.0 - luma)), 0.65) * smoothstep(0.0, 0.03, luma);
	return saturate(a_encoded + noise * (a_strength * 0.095) * env);
}

// 1-LSB triangular-PDF (TPDF) dither before 8-bit SDR quantization (UE 5.6 PostProcessTonemap.usf L562-595;
// Jimenez 2014 Interleaved Gradient Noise; Gjol 2016). Keeps true black (0.0) untouched and is 0 when OutputDither is off.
float3 ApplyOutputDither(float3 a_encoded, float2 a_pixelPos)
{
	if (PPBloom.w == 1234.5 && PPGame.w == 1234.5 && PPCreative.w > 0.0) {
		const float u01 = frac(52.9829189 * frac(dot(a_pixelPos, float2(0.06711056, 0.00583715))));
		const float u = u01 * 2.0 - 1.0;
		const float s = u >= 0.0 ? 1.0 : -1.0;
		const float tpdf = s - s * sqrt(saturate(1.0 - abs(u)));
		return saturate(a_encoded + tpdf * PPCreative.w * saturate(a_encoded * 255.0));
	}
	return a_encoded;
}
#	endif

float4 main(PS_INPUT input) : SV_Target0
{
	float4 image = Image.Sample(ImageSampler, input.TexCoord);
#	if defined(POSTPROCESS) && !defined(LINEARIZE)
	const float2 ppStepX = abs(ddx(input.TexCoord));
	const float2 ppStepY = abs(ddy(input.TexCoord));
	const bool ppActive = (PPBloom.w == 1234.5 && PPGame.w == 1234.5);
	const float2 ppScreenUV = input.Position.xy * PPSplit.yz;
	const bool ppOpticsAllowed = ppActive && !(PPSplit.x > 0.0 && PPSplit.w > 0.5 && ppScreenUV.x < PPSplit.x);
	const float ppAspect = max(PPCamera3.w, 0.5);
	const float2 ppUvPerScreen = float2(ppStepX.x / max(PPSplit.y, 1e-6), ppStepY.y / max(PPSplit.z, 1e-6));
	float2 ppSampleUV = input.TexCoord;
	float2 ppOpticsScreenUV = ppScreenUV;
	[branch] if (ppOpticsAllowed && abs(PPCamera2.z) > 1e-4)
	{
		ppSampleUV = ComputeDistortedUV(input.TexCoord, ppScreenUV, ppUvPerScreen, PPCamera2.z, ppAspect, ppOpticsScreenUV);
		image = Image.SampleLevel(ImageSampler, ppSampleUV, 0);
	}
	[branch] if (ppOpticsAllowed && PPCamera3.x > 1e-4)
	{
		image.rgb = ApplyPeripheralSoftness(image.rgb, ppSampleUV, ppOpticsScreenUV, ppUvPerScreen, input.Position.xy, PPCamera3.x, PPCamera3.y, ppAspect);
	}
	[branch] if (ppOpticsAllowed && PPCamera0.x > 0.0)
	{
		image.rgb = ApplyCAS(image.rgb, ppSampleUV, ppStepX, ppStepY, PPCamera0.x);
	}
	[branch] if (ppOpticsAllowed && PPCamera1.z > 0.0)
	{
		image.rgb = ApplyChromaticAberration(image.rgb, ppSampleUV, ppOpticsScreenUV, ppUvPerScreen, PPCamera1.z, PPCamera2.w, ppAspect);
	}
#	endif
#	if defined(HDR_OUTPUT) && !defined(LINEARIZE)
	if (FO4HDR::IsActive()) {
		// Values above 1 pass through; the LUT only grades what it can represent.
		float3 hdrEncoded = sign(image.rgb) * pow(abs(image.rgb), GammaExponent);
#		ifdef LUT
		float3 positive = max(hdrEncoded, 0.0);
		float radius = max(1.0, max(positive.x, max(positive.y, positive.z)));
		return float4(SampleLUTs(positive / radius) * radius, image.a);
#		else
		return float4(hdrEncoded, image.a);
#		endif
	}
#	endif
	float3 encoded = pow(image.rgb, GammaExponent);
#	ifdef LUT
#		if defined(POSTPROCESS) && !defined(LINEARIZE)
	// When CS Post Processing grades the frame in ISHDR, vanilla/mod 16^3 LUTs baked for the stock filmic curve
	// double-grade the output and raise blacks; PPCreative.z (GameLUT) controls how much of them applies.
	if (ppActive) {
		float3 result = encoded;
		if (PPCreative.z >= 1.0)
			result = SampleLUTs(encoded);
		else if (PPCreative.z > 0.0)
			result = lerp(encoded, SampleLUTs(encoded), PPCreative.z);
		[branch] if (ppOpticsAllowed && PPCamera1.x > 0.0)
			result = ApplyFilmGrain(result, input.Position.xy, PPCamera1.x, PPCamera1.y, PPCamera1.w);
		return float4(ApplyOutputDither(result, input.Position.xy), image.a);
	}
#		endif
	return float4(SampleLUTs(encoded), image.a);
#	else
#		if defined(POSTPROCESS) && !defined(LINEARIZE)
	[branch] if (ppOpticsAllowed && PPCamera1.x > 0.0)
		encoded = ApplyFilmGrain(encoded, input.Position.xy, PPCamera1.x, PPCamera1.y, PPCamera1.w);
	return float4(ApplyOutputDither(encoded, input.Position.xy), image.a);
#		else
	return float4(encoded, image.a);
#		endif
#	endif
}
#endif
