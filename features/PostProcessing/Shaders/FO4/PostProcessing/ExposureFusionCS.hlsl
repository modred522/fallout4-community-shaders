// FO4 Local Exposure Fusion via Laplacian Pyramid (Mertens, Kautz & Van Reeth 2007; Hasinoff et al. 2016 HDR+;
// ported directly from UE 5.6 Engine/Shaders/Private/PostProcessLocalExposure.usf & PostProcessHistogramCommon.ush).
// Eliminates 64-pixel bilateral grid blocks and bright-lamp halos while simultaneously preserving bright night lamps
// and shadowed street detail at half resolution.

#include "PostProcessing/common.hlsli"

cbuffer ExposureFusionCB : register(b1)
{
	// x exposureScale (kExposureTarget * comp or comp), y darkest, z brightest, w 1 = autoExposure.
	float4 Exposure;
	// x highlightScale (<1 compresses highlights), y shadowScale (>1 lifts shadows),
	// z targetTonemapped = ExposureFusionTonemap(0.18 * exp2(middleGreyBias)), w nightCurveEV (matches PPNightTint.w).
	float4 FusionParams;
	// xy active/alloc UV scale in TexColor, zw clamped max UV.
	float4 SourceUvScale;
};

Texture2D<float4> TexColor : register(t0);
StructuredBuffer<float> AdaptationBuffer : register(t1);
Texture2D<float4> TexFineExposures : register(t2);
Texture2D<float4> TexFineWeights : register(t3);
Texture2D<float4> TexCoarseExposures : register(t4);
Texture2D<float> TexPrevBlend : register(t5);

SamplerState LinearSampler : register(s0);

RWTexture2D<float4> OutExposures : register(u0);
RWTexture2D<float4> OutWeights : register(u1);
RWTexture2D<float> OutBlend : register(u2);

// UE 5.6 PostProcessHistogramCommon.ush L293-304: monotonic perceptual compression T(L) = sqrt(L / (1 + L)).
float ExposureFusionTonemap(float a_lum)
{
	const float l = max(a_lum, 0.0);
	return sqrt(l / (1.0 + l));
}

// UE 5.6 PostProcessHistogramCommon.ush L306-314: exact inverse L = T^2 / (1 - T^2).
float ExposureFusionInverseTonemap(float a_v)
{
	const float v = clamp(a_v, 1e-4, 0.998);
	const float v2 = v * v;
	return v2 / max(1.0 - v2, 1e-4);
}

// UE 5.6 PostProcessLocalExposure.usf L60-68: Gaussian well-exposedness weight (sigma = 0.2).
float ExposureWeight(float a_v, float a_target)
{
	const float d = a_v - a_target;
	return exp2(-(d * d) / (2.0 * 0.2 * 0.2));
}

float GlobalExposure()
{
	if (Exposure.w < 0.5)
		return Exposure.x;
	const float adapted = clamp(AdaptationBuffer[0], Exposure.y, Exposure.z);
	float scale = Exposure.x / adapted;
	if (FusionParams.w != 0.0) {
		const float darkWeight = 1.0 - smoothstep(-9.5, -5.0, log2(max(adapted, 1e-6)));
		scale *= exp2(FusionParams.w * darkWeight);
	}
	return scale;
}

// Half-resolution setup: evaluate 3 virtual exposures (mid, compressed highlights, lifted shadows) and normalized weights.
[numthreads(8, 8, 1)] void CS_FusionSetup(uint2 a_tid : SV_DispatchThreadID) {
	uint2 dims;
	OutExposures.GetDimensions(dims.x, dims.y);
	if (any(a_tid >= dims))
		return;

	const float2 uvScale = SourceUvScale.x > 0.0 && SourceUvScale.y > 0.0 ? SourceUvScale.xy : float2(1.0, 1.0);
	const float2 uvMax = SourceUvScale.z > 0.0 && SourceUvScale.w > 0.0 ? SourceUvScale.zw : uvScale;
	const float2 outPx = rcp(dims) * uvScale;
	const float2 uv = (a_tid + 0.5) * outPx;

	// 4-tap 2x2 bilinear average over the full-res footprint for anti-aliased pyramid base.
	float3 color = 0.0;
	[unroll] for (int x = 0; x < 2; ++x)
		[unroll] for (int y = 0; y < 2; ++y)
			color += max(TexColor.SampleLevel(LinearSampler, clamp(uv + (float2(x, y) - 0.5) * outPx * 0.5, 0.0, uvMax), 0).rgb, 0.0);
	color *= 0.25;

	const float luma = max(PreExposure::Decode(Color::RGBToLuminance(color)) * GlobalExposure(), 0.0);
	const float lMid = ExposureFusionTonemap(luma);
	const float lHi = ExposureFusionTonemap(luma * FusionParams.x);
	const float lLo = ExposureFusionTonemap(luma * FusionParams.y);

	float3 weights = float3(
		ExposureWeight(lMid, FusionParams.z),
		ExposureWeight(lHi, FusionParams.z),
		ExposureWeight(lLo, FusionParams.z));
	weights /= max(dot(weights, 1.0), 1e-5);

	OutExposures[a_tid] = float4(lMid, lHi, lLo, 0.0);
	OutWeights[a_tid] = float4(weights, 0.0);
}

	// Simultaneous 2x downsample of both the exposures pyramid and weights pyramid (4 bilinear taps = smooth 4x4 kernel).
	[numthreads(8, 8, 1)] void CS_FusionDownsample(uint2 a_tid : SV_DispatchThreadID)
{
	uint2 dims;
	OutExposures.GetDimensions(dims.x, dims.y);
	if (any(a_tid >= dims))
		return;

	uint2 srcDims;
	TexFineExposures.GetDimensions(srcDims.x, srcDims.y);
	const float2 uv = (a_tid + 0.5) / float2(dims);
	const float2 halfTexel = 0.5 / float2(srcDims);

	float4 expSum = 0.0;
	float4 wSum = 0.0;
	[unroll] for (int x = -1; x <= 1; x += 2)
		[unroll] for (int y = -1; y <= 1; y += 2)
	{
		const float2 sampleUV = uv + float2(x, y) * halfTexel;
		expSum += TexFineExposures.SampleLevel(LinearSampler, sampleUV, 0);
		wSum += TexFineWeights.SampleLevel(LinearSampler, sampleUV, 0);
	}
	OutExposures[a_tid] = expSum * 0.25;
	OutWeights[a_tid] = wSum * 0.25;
}

// Coarsest mip blend: weighted sum of the 3 virtual exposures (UE 5.6 FusionBlendCS without LAPLACIAN).
[numthreads(8, 8, 1)] void CS_FusionBlendCoarse(uint2 a_tid : SV_DispatchThreadID) {
	uint2 dims;
	OutBlend.GetDimensions(dims.x, dims.y);
	if (any(a_tid >= dims))
		return;

	const float3 lums = TexFineExposures.Load(int3(a_tid, 0)).rgb;
	float3 weights = TexFineWeights.Load(int3(a_tid, 0)).rgb;
	weights /= max(dot(weights, 1.0), 1e-5);
	OutBlend[a_tid] = dot(lums, weights);
}

	// Laplacian pyramid reconstruction step (UE 5.6 FusionBlendCS with LAPLACIAN, L113-138).
	[numthreads(8, 8, 1)] void CS_FusionBlendLaplacian(uint2 a_tid : SV_DispatchThreadID)
{
	uint2 dims;
	OutBlend.GetDimensions(dims.x, dims.y);
	if (any(a_tid >= dims))
		return;

	const float2 uv = (a_tid + 0.5) / float2(dims);
	const float3 fineLums = TexFineExposures.Load(int3(a_tid, 0)).rgb;
	const float3 coarseLums = TexCoarseExposures.SampleLevel(LinearSampler, uv, 0).rgb;
	float3 weights = TexFineWeights.Load(int3(a_tid, 0)).rgb;
	weights /= max(dot(weights, 1.0), 1e-5);
	const float prevBlend = TexPrevBlend.SampleLevel(LinearSampler, uv, 0);
	OutBlend[a_tid] = prevBlend + dot(fineLums - coarseLums, weights);
}

// Final mip 0 Laplacian step: outputs signed half-res log2 exposure gain log2(targetLuma / baseLuma) in [-4, 4].
// Comparing targetLuma against half-res fineLums.x (instead of full-res pixel luminance in ISHDR) preserves 100%
// full-resolution micro-contrast and eliminates the half-res blur veil & dark-edge halos while keeping exact
// Exposure Fusion highlight compression and shadow recovery (UE 5.7 PostProcessLocalExposure.usf).
[numthreads(8, 8, 1)] void CS_FusionBlendFinal(uint2 a_tid : SV_DispatchThreadID) {
	uint2 dims;
	OutBlend.GetDimensions(dims.x, dims.y);
	if (any(a_tid >= dims))
		return;

	const float2 uv = (a_tid + 0.5) / float2(dims);
	const float3 fineLums = TexFineExposures.Load(int3(a_tid, 0)).rgb;
	const float3 coarseLums = TexCoarseExposures.SampleLevel(LinearSampler, uv, 0).rgb;
	float3 weights = TexFineWeights.Load(int3(a_tid, 0)).rgb;
	weights /= max(dot(weights, 1.0), 1e-5);
	const float prevBlend = TexPrevBlend.SampleLevel(LinearSampler, uv, 0);
	const float fused = prevBlend + dot(fineLums - coarseLums, weights);
	const float targetLuma = ExposureFusionInverseTonemap(fused);
	const float baseLuma = ExposureFusionInverseTonemap(fineLums.x);
	OutBlend[a_tid] = clamp(log2(max(targetLuma, 1e-6) / max(baseLuma, 1e-6)), -4.0, 4.0);
}
