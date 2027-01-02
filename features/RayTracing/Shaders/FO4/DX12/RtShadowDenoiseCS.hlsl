// SPDX-License-Identifier: GPL-3.0-only
// Phase D2a + O3-1 Pure GPL-3.0 SM6.6 Tile-Classified Penumbra-Guided Shadow Denoiser.
// Implements published SVGF / SIGMA / FidelityFX Shadow Denoiser methodology:
//   mode 0: Cooperative 10x10 FP16 LDS 3x3 moments + 8x8 tile classification + temporal variance stabilization
//   mode 1: Tile-culled penumbra-scaled A-Trous bilateral wavelet pass (optional fused final pack via flags bit 2
//           writes shared t48 R8G8_UNORM directly and skips srcTex/depthTex on uniform lit/shadow tiles!)
//   mode 2: Standalone final pack fallback when sunAtrous is even (0, 2).

#include "RtCommon.hlsli"

struct ShadowDenoiseRootConstants
{
	uint mode;  // 0 = temporal + tile classify, 1 = A-Trous pass, 2 = final pack to t48
	uint width;
	uint height;
	uint src0Srv;        // mode 0: rawSunShadow RG16F; mode 1/2: pingPong RGBA8_UNORM (vis, penumbra, var, hist)
	uint src1Srv;        // mode 0: prevHistory RGBA8_UNORM; mode 1/2: tileMask R8_UINT
	uint dst0Uav;        // mode 0: currHistory; mode 1: pingPongDst (or shared t48 R8G8_UNORM when flags&4); mode 2: shared t48
	uint dst1Uav;        // mode 0: tileMask R8_UINT (groupsX x groupsY)
	uint stepSize;       // mode 1: 1, 2, 4
	uint maxHistFrames;  // mode 0: 5..8 (fast response on moving shadows!)
	uint flags;          // bit 0 = halfRes, bit 2 = fusedFinalPack
	uint pad[6];
};

ConstantBuffer<ShadowDenoiseRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);

groupshared uint gs_tileMinMax;  // bit 0 = hasShadow, bit 1 = hasLit, bit 2 = hasPenumbra
groupshared half2 gs_raw[100];   // Phase O3-1: 10x10 FP16 LDS tile cache (400 B -> 9x fewer global loads in Mode 0!)
groupshared half4 gs_sun[100];   // Mode 1 (stepSize <= 1) 10x10 FP16 LDS cache (800 B -> 0 extra global reads!)
groupshared float gs_sunDepth[100];

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID, uint3 a_gtid : SV_GroupThreadID, uint3 a_gid : SV_GroupID, uint a_gidx : SV_GroupIndex) {
	if (g_rc.mode == 0u) {
		if (a_gidx == 0u) {
			gs_tileMinMax = 0u;
		}
		Texture2D<float2> rawTex = ResourceDescriptorHeap[g_rc.src0Srv];
		int2 maxDim = max(int2(g_rc.width, g_rc.height) - 1, int2(0, 0));
		int2 tileBase = int2(a_gid.xy * 8u) - int2(1, 1);
		for (uint idx = a_gidx; idx < 100u; idx += 64u) {
			int2 lxy = int2(idx % 10u, idx / 10u);
			int2 c = clamp(tileBase + lxy, int2(0, 0), maxDim);
			gs_raw[idx] = half2(rawTex.Load(int3(c, 0)));
		}
		GroupMemoryBarrierWithGroupSync();

		if (a_dtid.x < g_rc.width && a_dtid.y < g_rc.height) {
			RWTexture2D<unorm float4> outHist = ResourceDescriptorHeap[g_rc.dst0Uav];

			uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
			int2 fullPx = min(int2(a_dtid.xy * scale), max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0)));

			uint centerLds = (a_gtid.y + 1u) * 10u + (a_gtid.x + 1u);
			float2 raw = float2(gs_raw[centerLds]);
			float vis = raw.x;
			float penumbra = raw.y;
			float histLen = 1.0;
			float variance = 0.25;

			float centerHw = 1.0;
			bool validDepth = false;
			if (g_cam.SceneSrvs.w != kInvalidDescriptor) {
				Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
				centerHw = depthTex.Load(int3(fullPx, 0));
				validDepth = IsValidWorldDepth(centerHw);
			}

			// Phase P6-P1: Skip 3x3 LDS moments and temporal reprojection on sky pixels (validDepth == false).
			if (validDepth) {
				// 3x3 neighborhood moments read 100% from 10x10 FP16 LDS (0 extra global loads!)
				float m1 = 0.0;
				float m2 = 0.0;
				float maxPen = penumbra;
				[unroll] for (int dy = -1; dy <= 1; ++dy)
				{
					uint rowBase = (uint(int(a_gtid.y) + 1 + dy)) * 10u;
					[unroll] for (int dx = -1; dx <= 1; ++dx)
					{
						float2 s = float2(gs_raw[rowBase + uint(int(a_gtid.x) + 1 + dx)]);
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
					g_cam.GBufferSrvs.w != kInvalidDescriptor) {
					float3 centerView = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, centerHw);
					float centerZ = abs(centerView.z);
					float3 centerWorld = ViewPosToAbsWorld(g_cam, centerView);
					float expectedPrevZ = ExpectedPrevViewZ(g_cam, centerWorld, centerZ);
					Texture2D<float2> mvTex = ResourceDescriptorHeap[g_cam.GBufferSrvs.w];
					float2 mv = mvTex.Load(int3(fullPx, 0));
					float2 curUV = (float2(fullPx) + 0.5) / max(float2(g_cam.RenderAndPrevDims.xy), float2(1.0, 1.0));
					float2 prevUV = curUV + mv;

					if (all(prevUV >= 0.0) && all(prevUV < 1.0)) {
						bool depthOk = true;
						if (g_cam.ExtraSrvs.w != kInvalidDescriptor) {
							Texture2D<float> prevDepthTex = ResourceDescriptorHeap[g_cam.ExtraSrvs.w];
							int2 prevFull = clamp(int2(prevUV * float2(g_cam.RenderAndPrevDims.zw)), int2(0, 0), max(int2(g_cam.RenderAndPrevDims.zw) - 1, int2(0, 0)));
							float prevHw = prevDepthTex.Load(int3(prevFull, 0));
							float prevZ = HwDepthToViewZ(g_cam, prevHw);
							depthOk = IsValidWorldDepth(prevHw) && (abs(prevZ - expectedPrevZ) <= max(expectedPrevZ * 0.04, 6.0));
						}
						if (depthOk) {
							Texture2D<float4> prevHistTex = ResourceDescriptorHeap[g_rc.src1Srv];
							uint2 histAlloc;
							prevHistTex.GetDimensions(histAlloc.x, histAlloc.y);
							float2 histUV = PrevRenderUVToTexUV(prevUV, g_cam.RenderAndPrevDims.zw, scale, histAlloc);
							SamplerState samp = SamplerDescriptorHeap[kLinearClampSampler];
							float4 prev = prevHistTex.SampleLevel(samp, histUV, 0.0);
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
			// Only pixels with partial visibility belong to active penumbras; deep-umbra pixels (vis <= 0.005)
			// must NOT set bit 4 so solid shadow interiors qualify for tileState==1 A-Trous skip & anyHitFast!
			if (vis > 0.005 && vis < 0.995)
				bits |= 4u;
			// Phase P5-D (C-7): Wave-level OR cuts 64 LDS atomics/tile down to 2!
			uint waveBits = WaveActiveBitOr(bits);
			if (WaveIsFirstLane() && waveBits != 0u)
				InterlockedOr(gs_tileMinMax, waveBits);
		}

		GroupMemoryBarrierWithGroupSync();
		if (a_gidx == 0u) {
			RWTexture2D<uint> tileMask = ResourceDescriptorHeap[g_rc.dst1Uav];
			// 0 = fully lit, 1 = fully shadowed, 2 = active penumbra/edge tile needing A-Trous
			uint state = ((gs_tileMinMax & 4u) != 0u || ((gs_tileMinMax & 3u) == 3u)) ? 2u :
			                                                                            ((gs_tileMinMax & 1u) != 0u ? 1u : 0u);
			tileMask[a_gid.xy] = state;
		}
		return;
	}

	bool inBounds = (a_dtid.x < g_rc.width && a_dtid.y < g_rc.height);
	Texture2D<float4> srcTex = ResourceDescriptorHeap[g_rc.src0Srv];
	Texture2D<uint> tileMaskTex = ResourceDescriptorHeap[g_rc.src1Srv];
	bool fusedFinal = (g_rc.flags & 4u) != 0u;
	float cloudFade = (g_cam.SkyZenithAndInInt.w < 0.5) ? smoothstep(0.015, 0.04, g_cam.CloudTransmittance.w) : 1.0;

	if (g_rc.mode == 2u) {
		if (!inBounds)
			return;
		float4 center = srcTex.Load(int3(a_dtid.xy, 0));
		RWTexture2D<unorm float2> outMask = ResourceDescriptorHeap[g_rc.dst0Uav];
		float penNorm = saturate(center.y * (2.0 / 1.5));
		outMask[a_dtid.xy] = float2(lerp(1.0, saturate(center.x), cloudFade), penNorm * cloudFade);
		return;
	}

	// Mode 1: Tile-classified Nyquist-safe penumbra A-Trous pass.
	// tileState is strictly threadgroup-uniform (same a_gid.xy for all 64 lanes), so uniform early-out is barrier-safe!
	uint tileState = tileMaskTex.Load(int3(a_gid.xy, 0));
	if (tileState < 2u) {
		if (!inBounds)
			return;
		if (fusedFinal) {
			// Uniform lit (0) or fully shadowed (1) tile: zero srcTex/depthTex reads!
			RWTexture2D<unorm float2> outMask = ResourceDescriptorHeap[g_rc.dst0Uav];
			float uVis = (tileState == 0u) ? 1.0 : lerp(1.0, 0.0, cloudFade);
			outMask[a_dtid.xy] = float2(uVis, 0.0);
		} else {
			// Phase P6-P1: Uniform lit/umbra non-final pass writes exact constant directly (0 srcTex.Load reads!).
			RWTexture2D<unorm float4> dstTex = ResourceDescriptorHeap[g_rc.dst0Uav];
			dstTex[a_dtid.xy] = float4(tileState == 0u ? 1.0 : 0.0, 0.0, 0.0, 1.0);
		}
		return;
	}

	uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
	int2 maxDim = max(int2(g_rc.width, g_rc.height) - 1, int2(0, 0));
	int2 maxFull = max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0));
	bool hasDepth = (g_cam.SceneSrvs.w != kInvalidDescriptor);
	bool useLds = (g_rc.stepSize <= 1u) && hasDepth;

	if (useLds) {
		Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
		int2 tileBase = int2(a_gid.xy * 8u) - int2(1, 1);
		for (uint idx = a_gidx; idx < 100u; idx += 64u) {
			int2 lxy = int2(idx % 10u, idx / 10u);
			int2 p = clamp(tileBase + lxy, int2(0, 0), maxDim);
			int2 pFull = min(p * int(scale), maxFull);
			gs_sun[idx] = half4(srcTex.Load(int3(p, 0)));
			gs_sunDepth[idx] = depthTex.Load(int3(pFull, 0));
		}
		GroupMemoryBarrierWithGroupSync();
	}

	if (!inBounds)
		return;

	uint centerLds = (a_gtid.y + 1u) * 10u + (a_gtid.x + 1u);
	float4 center = useLds ? float4(gs_sun[centerLds]) : srcTex.Load(int3(a_dtid.xy, 0));
	if (!hasDepth) {
		if (fusedFinal) {
			RWTexture2D<unorm float2> outMask = ResourceDescriptorHeap[g_rc.dst0Uav];
			outMask[a_dtid.xy] = float2(lerp(1.0, saturate(center.x), cloudFade), saturate(center.y * (2.0 / 1.5)) * cloudFade);
		} else {
			RWTexture2D<unorm float4> dstTex = ResourceDescriptorHeap[g_rc.dst0Uav];
			dstTex[a_dtid.xy] = center;
		}
		return;
	}

	int2 fullPx = min(int2(a_dtid.xy * scale), maxFull);
	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
	float centerHw = useLds ? gs_sunDepth[centerLds] : depthTex.Load(int3(fullPx, 0));
	if (!IsValidWorldDepth(centerHw)) {
		if (fusedFinal) {
			RWTexture2D<unorm float2> outMask = ResourceDescriptorHeap[g_rc.dst0Uav];
			outMask[a_dtid.xy] = float2(lerp(1.0, saturate(center.x), cloudFade), saturate(center.y * (2.0 / 1.5)) * cloudFade);
		} else {
			RWTexture2D<unorm float4> dstTex = ResourceDescriptorHeap[g_rc.dst0Uav];
			dstTex[a_dtid.xy] = center;
		}
		return;
	}

	float3 centerView = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, centerHw);
	float centerZ = abs(centerView.z);
	float3 centerShadingVS = LoadShadingNormalVS(g_cam, fullPx);
	// Phase P6-P1: At full-res stepSize==1, reuse the 10x10 LDS depth halo directly (saves 4 global depth loads/pixel!).
	float3 centerGeoN_VS = (useLds && scale == 1u) ?
	                           ReconstructGeoNormalVSFrom4(
								   g_cam, fullPx, centerHw, centerView, centerShadingVS,
								   gs_sunDepth[centerLds - 1u], gs_sunDepth[centerLds + 1u],
								   gs_sunDepth[centerLds - 10u], gs_sunDepth[centerLds + 10u]) :
	                           ReconstructGeoNormalVS(g_cam, depthTex, fullPx, centerHw, centerView, centerShadingVS);

	// Pass 0 (stepSize <= 1) stays strictly at stepPx = 1 (contiguous 3x3 LDS) to satisfy Nyquist sampling
	// and prevent overhead foliage canopies from ghost-cloning into floating circular dots!
	float worldPerPixel = max(abs(g_cam.ProjMulAdd.x) * centerZ / max(float(g_rc.width), 1.0), 0.15);
	float penumbraUnits = center.y * (2.0 * kUnitsPerMeter);
	float penumbraPx = clamp(penumbraUnits / worldPerPixel, 1.0, 24.0);
	int stepPx = (g_rc.stepSize <= 1u) ?
	                 1 :
	                 clamp(int(round(float(g_rc.stepSize) * clamp(penumbraPx * 0.20, 0.75, 1.75))), int(g_rc.stepSize), 7);
	float invPlaneTol = 1.0 / max(centerZ * 0.015, 2.0);
	float sigmaVis = max(sqrt(max(center.z * 0.25, 1e-4)) * 2.4 + saturate(penumbraPx * 0.15) * 0.35, 0.16);

	static const float kKernel[3] = { 1.0, 0.5, 0.1875 };
	float visSum = center.x;
	float penSum = center.y;
	float varSum = center.z;
	float wSum = 1.0;

	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		uint rowBase = (uint(int(a_gtid.y) + 1 + dy)) * 10u;
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			if (dx == 0 && dy == 0)
				continue;
			int2 nCoord = clamp(int2(a_dtid.xy) + int2(dx, dy) * stepPx, int2(0, 0), maxDim);
			int2 nFull = min(nCoord * int(scale), maxFull);
			uint lidx = rowBase + uint(int(a_gtid.x) + 1 + dx);

			float nHw = useLds ? gs_sunDepth[lidx] : depthTex.Load(int3(nFull, 0));
			if (!IsValidWorldDepth(nHw))
				continue;

			float3 nView = ReconstructViewPos(g_cam, float2(nFull) + 0.5, nHw);
			float planeDist = abs(dot(nView - centerView, centerGeoN_VS)) * invPlaneTol;
			if (planeDist > 3.0)
				continue;

			float4 s = useLds ? float4(gs_sun[lidx]) : srcTex.Load(int3(nCoord, 0));
			float wd = exp2((-1.44269504) * planeDist * planeDist);
			float wv = exp2((-1.44269504) * abs(s.x - center.x) / sigmaVis);
			float wk = kKernel[abs(dx)] * kKernel[abs(dy)];
			float w = wk * wd * wv;

			visSum += s.x * w;
			penSum += s.y * w;
			varSum += s.z * w * w;
			wSum += w;
		}
	}

	float invW = 1.0 / max(wSum, 1e-4);
	float outVis = saturate(visSum * invW);
	float outPen = penSum * invW;
	if (fusedFinal) {
		RWTexture2D<unorm float2> outMask = ResourceDescriptorHeap[g_rc.dst0Uav];
		outMask[a_dtid.xy] = float2(lerp(1.0, outVis, cloudFade), saturate(outPen * (2.0 / 1.5)) * cloudFade);
	} else {
		RWTexture2D<unorm float4> dstTex = ResourceDescriptorHeap[g_rc.dst0Uav];
		dstTex[a_dtid.xy] = float4(outVis, outPen, varSum * invW * invW, center.w);
	}
}
