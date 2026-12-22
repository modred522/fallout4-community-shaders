// Tile-culled, penumbra-guided, edge-preserving separable cross-bilateral denoiser for PhysicalShadows.
//
// Executed as two 1D passes (BILATERAL_HORIZONTAL: SunMask -> SunMaskTemp, BILATERAL_VERTICAL: SunMaskTemp -> SunMask):
// - Pure lit (0), pure umbra (1), and razor-sharp contact edge (2) tiles skip filtering completely:
//     * Pass H copies center texel directly so Pass V has clean boundary reads.
//     * Pass V early-returns immediately with zero texture reads or writes (SunMask already holds exact values).
// - Wide-penumbra tiles (3) compute a resolution-independent filter radius directly from world-meter penumbra width
//   projected to screen pixels, bridging only Vogel-disk inter-tap spacing while preserving contact edges,
//   90-degree corners, depth silhouettes, and sharp nearby shadows via 4 edge-stopping weights.
// - Purely spatial (zero temporal history) -> guaranteed zero shadow ghosting or smearing on camera/character motion.

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "FO4/GBuffer.hlsli"

cbuffer BilateralCB : register(b0)
{
	// x = maxPenumbraMeters, y = bilateralStrength, z = maxRadiusPx, w = unused.
	float4 BilateralParams;
	// x = renderW, y = renderH, z = 0, w = 0.
	uint4 RenderDims;
};

Texture2D<unorm float2> InputShadowMask : register(t0);
Texture2D<uint> TileFlags : register(t1);
Texture2D<float2> GBufferNormal : register(t2);

RWTexture2D<unorm float2> OutputShadowMask : register(u0);

static const float kMetersPerUnit = 1.0 / 70.0;

// 9-tap symmetric Gaussian weights (sigma = 1.85 taps) normalized dynamically by bilateral weightSum.
static const float kSpatialWeights[5] = {
	1.000000,
	0.864071,
	0.557489,
	0.268337,
	0.096410
};

[numthreads(8, 8, 1)] void main(
	uint3 dispatchID : SV_DispatchThreadID,
	uint3 groupID : SV_GroupID) {
	const int2 pixel = int2(dispatchID.xy);
	const int2 renderSize = int2(RenderDims.xy);
	if (any(pixel >= renderSize))
		return;

	const uint tileFlag = TileFlags.Load(int3(groupID.xy, 0));

	// Only tiles containing wide multi-texel penumbra (flag == 3) require spatial denoising.
	if (tileFlag < 3u) {
#if defined(BILATERAL_HORIZONTAL)
		// Pass H copies center value into temp buffer so adjacent active tiles reading across tile borders stay clean.
		OutputShadowMask[pixel] = InputShadowMask.Load(int3(pixel, 0));
#endif
		// Pass V writes back into the primary SunMask, which already contains the exact unblurred value -> instant exit!
		return;
	}

	const float2 centerMask = InputShadowMask.Load(int3(pixel, 0));
	const float centerDepth = SharedData::DepthTexture.Load(int3(pixel, 0)).x;
	if (centerDepth >= 0.999999 || centerMask.y <= 0.004) {
		OutputShadowMask[pixel] = centerMask;
		return;
	}

	const float centerLinearDepth = SharedData::GetScreenDepth(centerDepth);
	const float centerPenumbraMeters = centerMask.y * BilateralParams.x;

	// Resolution-independent screen-space penumbra width: project physical world meters to pixels via CameraProj._22.
	const float depthMeters = max(centerLinearDepth * kMetersPerUnit, 0.05);
	const float focalPx = max(0.5 * float(renderSize.y) * abs(FrameBuffer::CameraProj._22), 1.0);
	const float metersPerPixel = depthMeters / focalPx;
	const float penumbraPx = centerPenumbraMeters / max(metersPerPixel, 1e-4);

	// Bridge only Vogel-disk inter-tap spacing (~0.28x penumbra width), never smearing wider than physical penumbra.
	const float filterRadiusPx = clamp(penumbraPx * 0.28 * BilateralParams.y, 0.0, BilateralParams.z);
	if (filterRadiusPx < 0.65) {
		OutputShadowMask[pixel] = centerMask;
		return;
	}

	const float3 centerNormalView = FO4GBuffer::DecodeViewNormal(GBufferNormal.Load(int3(pixel, 0)).xy);

	// Grazing-angle-aware linear depth tolerance (blocks silhouettes/steps without rejecting sloped concrete roads).
	const float baseDepthTol = max(centerLinearDepth * 0.012, 1.8);
	const float depthTol = min(baseDepthTol / max(abs(centerNormalView.z), 0.18), centerLinearDepth * 0.12);
	const float invDepthTol = rcp(max(depthTol, 0.5));

#if defined(BILATERAL_HORIZONTAL)
	const int2 stepDir = int2(1, 0);
#else
	const int2 stepDir = int2(0, 1);
#endif
	const int2 maxPixel = renderSize - 1;
	const float tapStride = max(filterRadiusPx * 0.25, 1.0);

	float visSum = centerMask.x;
	float weightSum = 1.0;

	[unroll] for (int k = 1; k <= 4; ++k)
	{
		const int stepPx = max(int(round(float(k) * tapStride)), k);
		const float wSpatial = kSpatialWeights[k];

		[unroll] for (int signDir = -1; signDir <= 1; signDir += 2)
		{
			const int2 tapPixel = clamp(pixel + stepDir * (signDir * stepPx), int2(0, 0), maxPixel);
			const float nbDepth = SharedData::DepthTexture.Load(int3(tapPixel, 0)).x;
			if (nbDepth >= 0.999999)
				continue;

			const float nbLinearDepth = SharedData::GetScreenDepth(nbDepth);
			const float depthDelta = abs(nbLinearDepth - centerLinearDepth);
			if (depthDelta > depthTol * 3.0)
				continue;

			const float3 nbNormalView = FO4GBuffer::DecodeViewNormal(GBufferNormal.Load(int3(tapPixel, 0)).xy);
			const float NdotN = saturate(dot(centerNormalView, nbNormalView));
			if (NdotN < 0.70)
				continue;

			const float2 nbMask = InputShadowMask.Load(int3(tapPixel, 0));

			// 4 edge-stopping weights: spatial Gaussian * depth * normal^32 * penumbra similarity.
			const float dNorm = depthDelta * invDepthTol;
			const float wDepth = exp(-0.5 * dNorm * dNorm);
			float n2 = NdotN * NdotN;
			float n4 = n2 * n2;
			float n8 = n4 * n4;
			float n16 = n8 * n8;
			const float wNormal = n16 * n16;
			const float wPenumbra = exp(-abs(nbMask.y - centerMask.y) * 5.0);

			const float w = wSpatial * wDepth * wNormal * wPenumbra;
			visSum += nbMask.x * w;
			weightSum += w;
		}
	}

	// Preserve exact unblurred physical penumbra width in .y for Pass V, DebugView 3, and Bend SSS coordination.
	OutputShadowMask[pixel] = float2(saturate(visSum / weightSum), centerMask.y);
}
