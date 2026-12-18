// FO4 fused half-resolution COD Bloom (Jimenez 2014, Next Generation Post Processing in Call of Duty: Advanced Warfare).
// Fuses NaN sanitization, clean threshold (without upstream bloom.cs.hlsl's hardcoded 1e-3 floor) and the 13-tap
// Karis-weighted first downsample directly into half-resolution mip 0, saving the full-res 4K mip 0 allocation (~66 MB)
// and CS_Threshold pass while keeping the exact same half-res -> 1/128 mip pyramid and 3x3 tent upsample.

#include "PostProcessing/common.hlsli"

Texture2D<float4> TexColor : register(t0);
Texture2D<float4> TexBloomIn : register(t1);

RWTexture2D<float4> RWTexBloomOut : register(u0);

cbuffer BloomCB : register(b1)
{
	float Threshold : packoffset(c0.x);
	float UpsampleRadius : packoffset(c0.y);
	float UpsampleMult : packoffset(c0.z);
	float CurrentMipMult : packoffset(c0.w);
	float4 SourceUvScale : packoffset(c1);
};

SamplerState SampColor : register(s0);

float3 PrefilterSample(float3 a_col, float a_threshold)
{
	const bool3 bad = !(a_col < 0.0 || a_col > 0.0 || a_col == 0.0) || (a_col < 0.0);
	const float3 col = bad ? 0.0 : a_col;
	const float luma = Color::RGBToLuminance(col);
	if (luma <= 1e-6)
		return 0.0;
	return col * (max(0.0, luma - a_threshold) / luma);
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

	float4 fetches2x2[4];
	float4 fetches3x3[9];
	[unroll] for (int x = 0; x < 2; ++x)
		[unroll] for (int y = 0; y < 2; ++y)
			fetches2x2[x * 2 + y] = float4(PrefilterSample(TexColor.SampleLevel(SampColor, clamp(uv + (float2(x, y) - 0.5) * outPx, 0.0, uvMax), 0).rgb, threshold), 1.0);
	[unroll] for (int x = -1; x <= 1; ++x)
		[unroll] for (int y = -1; y <= 1; ++y)
			fetches3x3[(x + 1) * 3 + (y + 1)] = float4(PrefilterSample(TexColor.SampleLevel(SampColor, clamp(uv + float2(x, y) * outPx, 0.0, uvMax), 0).rgb, threshold), 1.0);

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
