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
	if (PPBloom.w == 1234.5 && PPGame.w == 1234.5) {
		float3 result = encoded;
		if (PPCreative.z >= 1.0)
			result = SampleLUTs(encoded);
		else if (PPCreative.z > 0.0)
			result = lerp(encoded, SampleLUTs(encoded), PPCreative.z);
		return float4(ApplyOutputDither(result, input.Position.xy), image.a);
	}
#		endif
	return float4(SampleLUTs(encoded), image.a);
#	else
#		if defined(POSTPROCESS) && !defined(LINEARIZE)
	return float4(ApplyOutputDither(encoded, input.Position.xy), image.a);
#		else
	return float4(encoded, image.a);
#		endif
#	endif
}
#endif
