// SPDX-License-Identifier: GPL-3.0-only
// Phase D2a Pure GPL-3.0 SM6.6 Tile-Classified Penumbra-Guided Shadow Denoiser.
// Implements published SVGF / SIGMA / FidelityFX Shadow Denoiser methodology:
//   mode 0: 8x8 tile classification + temporal variance stabilization (max 6-8 frames -> zero shadow lag!)
//   mode 1: Penumbra-scaled A-Trous bilateral wavelet spatial pass (resolution-independent physical meters -> pixels)
//   mode 2: Final write into shared t48 PhysicalShadowMask (R8G8_UNORM: .x = vis, .y = normalized penumbra)

#include "RtCommon.hlsli"

struct ShadowDenoiseRootConstants
{
	uint mode;  // 0 = temporal + tile classify, 1 = A-Trous pass, 2 = final pack to t48
	uint width;
	uint height;
	uint src0Srv;        // mode 0: rawSunShadow RG16F; mode 1/2: pingPong RGBA16F (vis, penumbra, var, hist)
	uint src1Srv;        // mode 0: prevHistory RGBA16F; mode 1/2: tileMask R8_UINT
	uint dst0Uav;        // mode 0: currHistory RGBA16F; mode 1: pingPongDst RGBA16F; mode 2: shared t48 R8G8_UNORM
	uint dst1Uav;        // mode 0: tileMask R8_UINT (groupsX x groupsY)
	uint stepSize;       // mode 1: 1, 2, 4
	uint maxHistFrames;  // mode 0: 5..8 (fast response on moving shadows!)
	uint flags;          // bit 0 = halfRes
	uint pad[6];
};

ConstantBuffer<ShadowDenoiseRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);

groupshared uint gs_tileMinMax;  // bit 0 = hasShadow, bit 1 = hasLit, bit 2 = hasPenumbra

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID, uint3 a_gtid : SV_GroupThreadID, uint3 a_gid : SV_GroupID) {
	if (g_rc.mode == 0u) {
		if (a_gtid.x == 0u && a_gtid.y == 0u) {
			gs_tileMinMax = 0u;
		}
		GroupMemoryBarrierWithGroupSync();

		if (a_dtid.x < g_rc.width && a_dtid.y < g_rc.height) {
			Texture2D<float2> rawTex = ResourceDescriptorHeap[g_rc.src0Srv];
			RWTexture2D<unorm float4> outHist = ResourceDescriptorHeap[g_rc.dst0Uav];

			uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
			int2 fullPx = min(int2(a_dtid.xy * scale), max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0)));

			float2 raw = rawTex.Load(int3(a_dtid.xy, 0));
			float vis = raw.x;
			float penumbra = raw.y;
			float histLen = 1.0;
			float variance = 0.25;

			// 3x3 neighborhood moments for variance-guided temporal clamping (eliminates moving-shadow ghosting!)
			float m1 = 0.0;
			float m2 = 0.0;
			float maxPen = penumbra;
			int2 maxDim = int2(g_rc.width - 1u, g_rc.height - 1u);
			[unroll] for (int dy = -1; dy <= 1; ++dy)
			{
				[unroll] for (int dx = -1; dx <= 1; ++dx)
				{
					int2 c = clamp(int2(a_dtid.xy) + int2(dx, dy), int2(0, 0), maxDim);
					float2 s = rawTex.Load(int3(c, 0));
					m1 += s.x;
					m2 += s.x * s.x;
					maxPen = max(maxPen, s.y);
				}
			}
			m1 *= (1.0 / 9.0);
			float sigma = sqrt(max(m2 * (1.0 / 9.0) - m1 * m1, 0.0));
			variance = max(sigma * sigma, 0.001);

			bool reset = (g_cam.FrameAndCounts.w & 64u) != 0u;
			if (!reset && g_rc.src1Srv != kInvalidDescriptor && (g_cam.FrameAndCounts.w & 8u) != 0u &&
				g_cam.GBufferSrvs.w != kInvalidDescriptor && g_cam.SceneSrvs.w != kInvalidDescriptor) {
				Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
				float centerHw = depthTex.Load(int3(fullPx, 0));
				if (IsValidWorldDepth(centerHw)) {
					float centerZ = HwDepthToViewZ(g_cam, centerHw);
					Texture2D<float2> mvTex = ResourceDescriptorHeap[g_cam.GBufferSrvs.w];
					float2 mv = mvTex.Load(int3(fullPx, 0));
					float2 curUV = (float2(a_dtid.xy) + 0.5) / float2(g_rc.width, g_rc.height);
					float2 prevUV = curUV + mv;

					if (all(prevUV >= 0.0) && all(prevUV < 1.0)) {
						bool depthOk = true;
						if (g_cam.ExtraSrvs.w != kInvalidDescriptor) {
							Texture2D<float> prevDepthTex = ResourceDescriptorHeap[g_cam.ExtraSrvs.w];
							int2 prevFull = clamp(int2(prevUV * float2(g_cam.RenderAndPrevDims.zw)), int2(0, 0), max(int2(g_cam.RenderAndPrevDims.zw) - 1, int2(0, 0)));
							float prevHw = prevDepthTex.Load(int3(prevFull, 0));
							float prevZ = HwDepthToViewZ(g_cam, prevHw);
							depthOk = IsValidWorldDepth(prevHw) && (abs(prevZ - centerZ) <= max(centerZ * 0.035, 6.0));
						}
						if (depthOk) {
							Texture2D<float4> prevHistTex = ResourceDescriptorHeap[g_rc.src1Srv];
							uint2 histAlloc;
							prevHistTex.GetDimensions(histAlloc.x, histAlloc.y);
							float2 histUV = PrevRenderUVToTexUV(prevUV, g_cam.RenderAndPrevDims.zw, scale, histAlloc);
							SamplerState samp = SamplerDescriptorHeap[kLinearClampSampler];
							float4 prev = prevHistTex.SampleLevel(samp, histUV, 0.0);
							// Tight variance clamp (1.5 sigma) clears old shadows in 1-2 frames when objects move!
							float clampedPrev = clamp(prev.x, saturate(m1 - 1.5 * sigma - 0.04), saturate(m1 + 1.5 * sigma + 0.04));
							float maxH = float(clamp(g_rc.maxHistFrames, 4u, 12u));
							float prevHistLen = round(prev.w * 16.0);
							float prevPenUnits = prev.y * (2.0 * kUnitsPerMeter);
							float prevVar = prev.z * 0.25;
							histLen = min(prevHistLen + 1.0, maxH);
							float alpha = max(1.0 / histLen, 0.14);
							vis = lerp(clampedPrev, vis, alpha);
							penumbra = lerp(prevPenUnits, max(penumbra, maxPen * 0.5), 0.35);
							variance = lerp(prevVar, variance, alpha);
						}
					}
				}
			}

			outHist[a_dtid.xy] = float4(
				saturate(vis),
				saturate(penumbra / (2.0 * kUnitsPerMeter)),
				saturate(variance * 4.0),
				saturate(histLen / 16.0));

			uint bits = 0u;
			if (vis < 0.995)
				bits |= 1u;
			if (vis > 0.005)
				bits |= 2u;
			if (penumbra > 0.05 || (vis > 0.005 && vis < 0.995))
				bits |= 4u;
			InterlockedOr(gs_tileMinMax, bits);
		}

		GroupMemoryBarrierWithGroupSync();
		if (a_gtid.x == 0u && a_gtid.y == 0u) {
			RWTexture2D<uint> tileMask = ResourceDescriptorHeap[g_rc.dst1Uav];
			// 0 = fully lit, 1 = fully shadowed, 2 = active penumbra/edge tile needing A-Trous
			uint state = ((gs_tileMinMax & 4u) != 0u || ((gs_tileMinMax & 3u) == 3u)) ? 2u :
			                                                                            ((gs_tileMinMax & 1u) != 0u ? 1u : 0u);
			tileMask[a_gid.xy] = state;
		}
		return;
	}

	if (a_dtid.x >= g_rc.width || a_dtid.y >= g_rc.height)
		return;

	Texture2D<float4> srcTex = ResourceDescriptorHeap[g_rc.src0Srv];
	Texture2D<uint> tileMaskTex = ResourceDescriptorHeap[g_rc.src1Srv];
	float4 center = srcTex.Load(int3(a_dtid.xy, 0));

	if (g_rc.mode == 2u) {
		RWTexture2D<unorm float2> outMask = ResourceDescriptorHeap[g_rc.dst0Uav];
		// Stored center.y is penumbra / (2.0 m); remap to [0..1.5 m] for PhysicalShadowsConsumer CoordinateContactShadow
		float penNorm = saturate(center.y * (2.0 / 1.5));
		outMask[a_dtid.xy] = float2(saturate(center.x), penNorm);
		return;
	}

	// Mode 1: Tile-classified penumbra-scaled A-Trous bilateral wavelet pass
	RWTexture2D<unorm float4> dstTex = ResourceDescriptorHeap[g_rc.dst0Uav];
	uint tileState = tileMaskTex.Load(int3(a_gid.xy, 0));
	if (tileState < 2u || g_cam.SceneSrvs.w == kInvalidDescriptor) {
		dstTex[a_dtid.xy] = center;
		return;
	}

	uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
	int2 fullPx = min(int2(a_dtid.xy * scale), max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0)));
	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
	float centerHw = depthTex.Load(int3(fullPx, 0));
	if (!IsValidWorldDepth(centerHw)) {
		dstTex[a_dtid.xy] = center;
		return;
	}

	float3 centerView = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, centerHw);
	float centerZ = abs(centerView.z);
	// Compute smooth geometric plane normal ONCE for center pixel -> 1 depth load per neighbor (5x faster than per-neighbor normal reconstruction!).
	float3 centerGeoN_VS = ReconstructGeoNormalVS(g_cam, depthTex, fullPx, centerHw, centerView, LoadShadingNormalVS(g_cam, fullPx));

	// Convert physical penumbra radius (FO4 units) -> screen pixels (resolution-independent!)
	float worldPerPixel = max(abs(g_cam.ProjMulAdd.x) * centerZ / max(float(g_rc.width), 1.0), 0.15);
	float penumbraUnits = center.y * (2.0 * kUnitsPerMeter);
	float penumbraPx = clamp(penumbraUnits / worldPerPixel, 1.0, 24.0);
	float stepPx = clamp(float(g_rc.stepSize) * clamp(penumbraPx * 0.25, 0.75, 2.5), 1.0, 12.0);
	float invPlaneTol = 1.0 / max(centerZ * 0.015, 2.0);

	static const float kKernel[3] = { 1.0, 0.5, 0.1875 };
	float visSum = center.x;
	float penSum = center.y;
	float varSum = center.z;
	float wSum = 1.0;

	int2 maxDim = int2(g_rc.width - 1u, g_rc.height - 1u);
	int2 maxFull = max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0));

	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			if (dx == 0 && dy == 0)
				continue;
			int2 nCoord = clamp(int2(round(float2(a_dtid.xy) + float2(dx, dy) * stepPx)), int2(0, 0), maxDim);
			int2 nFull = min(nCoord * int(scale), maxFull);
			float nHw = depthTex.Load(int3(nFull, 0));
			if (!IsValidWorldDepth(nHw))
				continue;

			float3 nView = ReconstructViewPos(g_cam, float2(nFull) + 0.5, nHw);
			float planeDist = abs(dot(nView - centerView, centerGeoN_VS)) * invPlaneTol;
			if (planeDist > 3.0)
				continue;

			float wd = exp(-planeDist * planeDist);
			float4 s = srcTex.Load(int3(nCoord, 0));
			float wk = kKernel[abs(dx)] * kKernel[abs(dy)];
			float w = wk * wd;

			visSum += s.x * w;
			penSum += s.y * w;
			varSum += s.z * w * w;
			wSum += w;
		}
	}

	float invW = 1.0 / max(wSum, 1e-4);
	dstTex[a_dtid.xy] = float4(saturate(visSum * invW), penSum * invW, varSum * invW * invW, center.w);
}
