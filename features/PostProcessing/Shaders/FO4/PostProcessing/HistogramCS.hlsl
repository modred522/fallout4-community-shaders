// FO4: upstream HistogramAutoExposure/histogram.cs.hlsl with the trimmed range read from the constants, so the
// metering can weight highlights like ENB's adaptation (upstream fixes 10-90 %). The constant layout is upstream's;
// its two padding floats carry the low and high percent.

cbuffer AutoExposureCB : register(b1)
{
	float2 AdaptArea;
	float2 AdaptationRange;
	float AdaptLerp;
	float ExposureCompensation;
	float PurkinjeStartEV;
	float PurkinjeMaxEV;
	float PurkinjeStrength;
	float ExposureTarget;

	float LowPercent;
	float HighPercent;
	// FO4: the sky's share of a pixel's weight (1 weighs it as any pixel; TexDepth is bound only below 1) and the lerp in
	// stops toward a darker level (AdaptLerp is toward a brighter one).
	float SkyWeight;
	float AdaptLerpDarker;
	float2 Reserved;
};
#include "Common/PreExposure.hlsli"
/// By ProfJack/五脚猫, 2024-2-17 UTC
/// ref:
/// https://bruop.github.io/exposure/
/// https://knarkowicz.wordpress.com/2016/01/09/automatic-exposure/

#include "Common/Color.hlsli"

RWStructuredBuffer<uint> RWBufferHistogram : register(u0);
RWStructuredBuffer<float> RWBufferAdaptation : register(u1);

Texture2D<float4> TexColor : register(t0);
// The main depth, whose far plane is the sky (bound while SkyWeight < 1; it may be at the render resolution).
Texture2D<float> TexDepth : register(t1);

// Cover moonless/rainy W3 ground radiance (~0.00003 = -15 EV) without piling up in bin 1 (postfx_b3 sign-off).
const static float MinLogLum = -16.0;
const static float LogLumRange = 34.0;
const static float RcpLogLumRange = rcp(LogLumRange);
const static uint HistogramBins = 256;
const static uint FirstLuminanceBin = 1;
const static uint LastLuminanceBin = HistogramBins - 1;
const static uint SampleStride = 8;
const static uint HistogramWeightScale = 16;
const static uint SampleWeight = SampleStride * SampleStride * HistogramWeightScale;

// Increased thread count per group for better occupancy
groupshared uint histogramShared[256];

// Optimized hash function using fewer operations
float2 hash2D(float2 p)
{
	float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
	p3 += dot(p3, p3.yzx + 33.33);
	return frac((p3.xx + p3.yz) * p3.zy);
}

[numthreads(32, 32, 1)] void CS_Histogram(uint2 tid : SV_DispatchThreadID, uint gidx : SV_GroupIndex) {
	uint2 texDims;
	TexColor.GetDimensions(texDims.x, texDims.y);
	const uint2 dims = Reserved.x > 0.5 && Reserved.y > 0.5 ? min(uint2(Reserved + 0.5), texDims) : texDims;

	// Initialize shared memory - only need to do this once per group
	if (gidx < 256) {
		histogramShared[gidx] = 0;
	}
	GroupMemoryBarrierWithGroupSync();

	uint2 baseCoord = tid * SampleStride;
	bool validSample = !any(baseCoord >= dims);

	// Jitter inside each sampled cell to reduce structured aliasing while avoiding edge duplication.
	uint2 jitter = uint2(hash2D(tid) * SampleStride);
	uint2 pxCoord = min(baseCoord + jitter, dims - 1);

	if (validSample) {
		// UE5-style smooth center-weighted metering (FWHM = AdaptArea, 1.0 at center, 0.5 at AdaptArea edge,
		// smooth peripheral taper toward corners so panning lamps/horizons never cause hard box-edge jumps).
		const float2 uv = (float2(pxCoord) + 0.5) / float2(dims);
		const float2 halfArea = max(AdaptArea * 0.5, 0.05);
		const float2 delta = (uv - 0.5) / halfArea;
		const float areaWeight = exp(-0.69314718 * dot(delta, delta));

		float3 color = TexColor[pxCoord].rgb;
		float luma = PreExposure::Decode(Color::RGBToLuminance(color));

		if (luma > 1e-10) {
			float histogramPos = saturate((log2(luma) - MinLogLum) * RcpLogLumRange);
			float fBin = FirstLuminanceBin + histogramPos * (LastLuminanceBin - FirstLuminanceBin);
			uint bin0 = min((uint)fBin, LastLuminanceBin);
			uint bin1 = min(bin0 + 1, LastLuminanceBin);
			float weight1 = frac(fBin);
			float weight0 = 1.0 - weight1;

			float sampleWeight = SampleWeight * areaWeight;
			[branch] if (SkyWeight < 1.0)
			{
				uint2 depthDims;
				TexDepth.GetDimensions(depthDims.x, depthDims.y);
				const uint2 depthCoord = (depthDims.x == texDims.x && depthDims.y == texDims.y) ? pxCoord : min(pxCoord * depthDims / dims, depthDims - 1);
				if (TexDepth[depthCoord] >= 1.0)
					sampleWeight *= SkyWeight;
			}
			InterlockedAdd(histogramShared[bin0], (uint)(weight0 * sampleWeight + 0.5));
			InterlockedAdd(histogramShared[bin1], (uint)(weight1 * sampleWeight + 0.5));
		}
	}

	GroupMemoryBarrierWithGroupSync();

	// Save to texture - only need to do this once per group
	if (gidx < 256) {
		InterlockedAdd(RWBufferHistogram[gidx], histogramShared[gidx]);
	}
};

[numthreads(256, 1, 1)] void CS_Average(uint gidx : SV_GroupIndex) {
	if (gidx == 0) {
		float totalWeight = 0.0;
		[loop] for (uint i = FirstLuminanceBin; i < HistogramBins; ++i)
		{
			totalWeight += (float)RWBufferHistogram[i];
		}

		float avgLum = max(1e-6, RWBufferAdaptation[0]);
		if (totalWeight > 0.0) {
			float lowCut = totalWeight * LowPercent;
			float highCut = totalWeight * HighPercent;
			float weightedLogLum = 0.0;
			float keptWeight = 0.0;

			[loop] for (uint bin = FirstLuminanceBin; bin < HistogramBins; ++bin)
			{
				float binWeight = (float)RWBufferHistogram[bin];

				float lowDiscard = min(binWeight, lowCut);
				binWeight -= lowDiscard;
				lowCut -= lowDiscard;
				highCut = max(highCut - lowDiscard, 0.0);

				binWeight = min(binWeight, max(highCut, 0.0));
				highCut -= binWeight;

				float histogramPos = ((float)bin - FirstLuminanceBin) / (LastLuminanceBin - FirstLuminanceBin);
				float logLum = histogramPos * LogLumRange + MinLogLum;
				weightedLogLum += logLum * binWeight;
				keptWeight += binWeight;
			}

			if (keptWeight > 0.0)
				avgLum = exp2(weightedLogLum / keptWeight);
		}

		[loop] for (uint clearBin = 0; clearBin < HistogramBins; ++clearBin)
		{
			RWBufferHistogram[clearBin] = 0;
		}

		const float previous = max(1e-6, RWBufferAdaptation[0]);
		// FO4: in stops, each direction at its own rate (upstream lerps the luminance at one rate).
		RWBufferAdaptation[0] = exp2(lerp(log2(previous), log2(max(avgLum, 1e-6)), avgLum > previous ? AdaptLerp : AdaptLerpDarker));
	}
}
