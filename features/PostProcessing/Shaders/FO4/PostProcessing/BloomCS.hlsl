// FO4 fused half-resolution COD Bloom (Jimenez 2014, Next Generation Post Processing in Call of Duty: Advanced Warfare).
// Fuses NaN sanitization, clean threshold (without upstream bloom.cs.hlsl's hardcoded 1e-3 floor) and the 13-tap
// Karis-weighted first downsample directly into half-resolution mip 0, saving the full-res 4K mip 0 allocation (~66 MB)
// and CS_Threshold pass while keeping the exact same half-res -> 1/128 mip pyramid and 3x3 tent upsample.

#include "PostProcessing/common.hlsli"

Texture2D<float4> TexColor : register(t0);
Texture2D<float4> TexBloomIn : register(t1);
StructuredBuffer<float> AdaptationBuffer : register(t2);
Texture2D<float> TexLocalFusion : register(t3);

RWTexture2D<float4> RWTexBloomOut : register(u0);

cbuffer BloomCB : register(b1)
{
	float Threshold : packoffset(c0.x);
	float UpsampleRadius : packoffset(c0.y);
	float UpsampleMult : packoffset(c0.z);
	float CurrentMipMult : packoffset(c0.w);
	float4 SourceUvScale : packoffset(c1);
	// x exposureScale, y darkest, z brightest, w 1 = autoExposure (matches ExposureFusionCB).
	float4 Exposure : packoffset(c2);
	// x Exposure Fusion strength (> 0 applies UE 5.6 PostProcessBloom.usf L43-53 LocalExposure pre-bloom attenuation),
	// y nightCurveEV (matches PPNightTint.w).
	float4 LocalParams : packoffset(c3);
};

SamplerState SampColor : register(s0);

float GlobalExposure()
{
	if (Exposure.w < 0.5)
		return Exposure.x;
	const float adapted = clamp(AdaptationBuffer[0], Exposure.y, Exposure.z);
	float scale = Exposure.x / adapted;
	if (LocalParams.y != 0.0) {
		const float darkWeight = 1.0 - smoothstep(-9.5, -5.0, log2(max(adapted, 1e-6)));
		scale *= exp2(LocalParams.y * darkWeight);
	}
	return scale;
}

float3 PrefilterSample(float3 a_col, float a_threshold, float a_localStrength, float a_globalExposure, float a_targetLuma)
{
	const bool3 bad = !(a_col < 0.0 || a_col > 0.0 || a_col == 0.0) || (a_col < 0.0);
	float3 col = bad ? 0.0 : a_col;
	float luma = Color::RGBToLuminance(col);
	if (luma <= 1e-6)
		return 0.0;
	// UE 5.6 PostProcessBloom.usf L43-53: attenuate scene radiance by Exposure Fusion LocalExposure before bloom
	// thresholding so locally compressed night lamps do not emit unattenuated 50x-100x bloom halos over dark streets.
	if (a_localStrength > 0.0) {
		const float exposedLuma = max(PreExposure::Decode(luma) * a_globalExposure, 1e-6);
		const float rawRatio = clamp(a_targetLuma / exposedLuma, exp2(-4.0), exp2(4.0));
		const float local = exp2(log2(rawRatio) * a_localStrength);
		col *= local;
		luma *= local;
	}
	return col * (max(0.0, luma - a_threshold) / max(luma, 1e-6));
}

float4 UpsampleTent(Texture2D a_tex, float2 a_uv, float2 a_radius)
{
	float4 retval = 0.0;
	[unroll] for (int x = -1; x <= 1; ++x)
		[unroll] for (int y = -1; y <= 1; ++y)
			retval += (1 << (!x + !y)) * 0.0625 * a_tex.SampleLevel(SampColor, a_uv + float2(x, y) * a_radius, 0);
	return retval;
}

// Fused threshold + 13-tap Karis-weighted downsample (Jimenez 2014 slide 153) from full-res scene to half-res mip 0.
[numthreads(8, 8, 1)] void CS_Prefilter(uint2 tid : SV_DispatchThreadID) {
	uint2 dims;
	RWTexBloomOut.GetDimensions(dims.x, dims.y);
	if (any(tid >= dims))
		return;

	const float2 uvScale = SourceUvScale.x > 0.0 && SourceUvScale.y > 0.0 ? SourceUvScale.xy : float2(1.0, 1.0);
	const float2 uvMax = SourceUvScale.z > 0.0 && SourceUvScale.w > 0.0 ? SourceUvScale.zw : uvScale;
	const float2 outPx = rcp(dims) * uvScale;
	const float2 uv = (tid + 0.5) * outPx;
	const float threshold = PreExposure::Encode(Threshold);

	const float localStrength = LocalParams.x;
	float globalExposure = 1.0;
	float targetLuma = 0.18;
	[branch] if (localStrength > 0.0)
	{
		globalExposure = GlobalExposure();
		const float fused = clamp(TexLocalFusion.Load(int3(tid, 0)), 1e-4, 0.985);
		const float f2 = fused * fused;
		targetLuma = f2 / max(1.0 - f2, 1e-4);
	}

	float4 fetches2x2[4];
	float4 fetches3x3[9];
	[unroll] for (int x = 0; x < 2; ++x)
		[unroll] for (int y = 0; y < 2; ++y)
			fetches2x2[x * 2 + y] = float4(PrefilterSample(TexColor.SampleLevel(SampColor, clamp(uv + (float2(x, y) - 0.5) * outPx, 0.0, uvMax), 0).rgb, threshold, localStrength, globalExposure, targetLuma), 1.0);
	[unroll] for (int x = -1; x <= 1; ++x)
		[unroll] for (int y = -1; y <= 1; ++y)
			fetches3x3[(x + 1) * 3 + (y + 1)] = float4(PrefilterSample(TexColor.SampleLevel(SampColor, clamp(uv + float2(x, y) * outPx, 0.0, uvMax), 0).rgb, threshold, localStrength, globalExposure, targetLuma), 1.0);

	float4 col = 0.5 * KarisAverage(fetches2x2[0], fetches2x2[1], fetches2x2[2], fetches2x2[3]);
	[unroll] for (int qx = 0; qx < 2; ++qx)
		[unroll] for (int qy = 0; qy < 2; ++qy)
			col += 0.125 * KarisAverage(fetches3x3[qx * 3 + qy], fetches3x3[(qx + 1) * 3 + qy], fetches3x3[qx * 3 + qy + 1], fetches3x3[(qx + 1) * 3 + qy + 1]);

	RWTexBloomOut[tid] = float4(col.rgb, 1.0);
}

	[numthreads(8, 8, 1)] void CS_Downsample(uint2 tid : SV_DispatchThreadID)
{
	uint2 dims;
	RWTexBloomOut.GetDimensions(dims.x, dims.y);
	if (any(tid >= dims))
		return;

	const float2 pxSize = rcp(dims);
	const float2 uv = (tid + 0.5) * pxSize;
	const float3 col = DownsampleCOD(TexBloomIn, SampColor, uv, pxSize).rgb;
	RWTexBloomOut[tid] = float4(col, 1.0);
}

[numthreads(8, 8, 1)] void CS_Upsample(uint2 tid : SV_DispatchThreadID) {
	uint2 dims;
	RWTexBloomOut.GetDimensions(dims.x, dims.y);
	if (any(tid >= dims))
		return;

	const float2 pxSize = rcp(dims);
	const float2 uv = (tid + 0.5) * pxSize;
	const float3 col = RWTexBloomOut[tid].rgb * CurrentMipMult + UpsampleTent(TexBloomIn, uv, pxSize * UpsampleRadius).rgb * UpsampleMult;
	RWTexBloomOut[tid] = float4(col, 1.0);
}
