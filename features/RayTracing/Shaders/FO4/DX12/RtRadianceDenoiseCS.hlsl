// SPDX-License-Identifier: GPL-3.0-only
// Phase D2b/D2c Pure GPL-3.0 SM6.6 Variance-Guided Spatio-Temporal Radiance Denoiser (SVGF / ReBLUR / FFX DNSR).
// Handles BOTH Diffuse RTGI (isSpecular == 0 -> t123 GINearField) and Specular RT Reflections (isSpecular == 1 -> t46 SSRDeferredTexture):
//   mode 0: Temporal accumulation with Karis tone compression, 1-spp firefly pre-clamping (eliminates dark-room running white dots!),
//           exact energy-conserving premultiplied specular blending (zero conf^2 double-darkening!), Salvi 2016 YCoCg variance clamping,
//           and Specular Stachowiak 2015 virtual-hit-point parallax reprojection.
//   mode 1: Fast geometric-plane + variance-guided A-Trous bilateral wavelet pass (uses smooth center geoN_VS, NEVER breaks on normal maps!).
//   mode 2: Final pack to shared D3D11/D3D12 consumer texture (t123 GINearField or premultiplied t46 SSRDeferredTexture).

#include "RtCommon.hlsli"

struct RadianceDenoiseRootConstants
{
	uint mode;  // 0 = temporal, 1 = A-Trous pass, 2 = final pack
	uint width;
	uint height;
	uint src0Srv;             // mode 0: rawTrace RGBA16F; mode 1/2: pingPong RGBA16F
	uint src1Srv;             // mode 0: prevHistory RGBA16F; mode 1/2: moments/meta RG16F (variance, histLen)
	uint src2Srv;             // mode 0: prevMoments RG16F; mode 1: hitData RG16F (specular only, else kInvalidDescriptor)
	uint src3Srv;             // mode 0: hitData RG16F (specular only, else kInvalidDescriptor)
	uint dst0Uav;             // mode 0: currHistory RGBA16F; mode 1: pingPongDst RGBA16F; mode 2: shared consumer RGBA16F
	uint dst1Uav;             // mode 0: currMoments RG16F; mode 1: momentsDst RG16F
	uint stepSize;            // mode 1: 1, 2, 4
	uint maxHistFrames;       // default 20 (GI) / 16 (Reflections)
	uint flags;               // bit 0 = halfRes, bit 1 = isSpecular
	float temporalStability;  // 0..0.96
	uint pad[3];
};

ConstantBuffer<RadianceDenoiseRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID) {
	if (a_dtid.x >= g_rc.width || a_dtid.y >= g_rc.height)
		return;

	bool isHalf = (g_rc.flags & 1u) != 0u;
	bool isSpec = (g_rc.flags & 2u) != 0u;
	uint scale = isHalf ? 2u : 1u;
	int2 maxDim = int2(g_rc.width - 1u, g_rc.height - 1u);
	int2 maxFull = max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0));
	int2 fullPx = min(int2(a_dtid.xy * scale), maxFull);

	// ---------------------------------------------------------------------
	// Mode 2: Final pack to shared D3D11/D3D12 consumer slot
	// ---------------------------------------------------------------------
	if (g_rc.mode == 2u) {
		Texture2D<float4> srcTex = ResourceDescriptorHeap[g_rc.src0Srv];
		RWTexture2D<float4> dstTex = ResourceDescriptorHeap[g_rc.dst0Uav];
		float4 v = srcTex.Load(int3(a_dtid.xy, 0));
		if (isSpec) {
			float conf = saturate(v.a);
			dstTex[a_dtid.xy] = float4(SanitizeHdr(v.rgb), conf);
		} else {
			dstTex[a_dtid.xy] = float4(SanitizeHdr(v.rgb), 1.0);
		}
		return;
	}

	// ---------------------------------------------------------------------
	// Mode 0: Temporal Accumulation + 1-spp Firefly Suppression + Variance Clamping
	// ---------------------------------------------------------------------
	if (g_rc.mode == 0u) {
		Texture2D<float4> rawTex = ResourceDescriptorHeap[g_rc.src0Srv];
		RWTexture2D<float4> outHist = ResourceDescriptorHeap[g_rc.dst0Uav];
		RWTexture2D<float2> outMom = ResourceDescriptorHeap[g_rc.dst1Uav];

		float4 raw = rawTex.Load(int3(a_dtid.xy, 0));
		float3 rawRgb = SanitizeHdr(raw.rgb);
		float rawAlpha = isSpec ? saturate(raw.a) : 1.0;

		if (g_cam.SceneSrvs.w == kInvalidDescriptor) {
			outHist[a_dtid.xy] = float4(rawRgb, rawAlpha);
			outMom[a_dtid.xy] = float2(0.25, 1.0);
			return;
		}

		Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
		float centerHw = depthTex.Load(int3(fullPx, 0));
		if (!IsValidWorldDepth(centerHw)) {
			outHist[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
			outMom[a_dtid.xy] = float2(0.0, 1.0);
			return;
		}

		float centerZ = HwDepthToViewZ(g_cam, centerHw);
		float3 centerView = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, centerHw);
		float3 centerWorld = ViewPosToAbsWorld(g_cam, centerView);

		float roughness = 0.85;
		float hitDistM = 0.0;
		if (isSpec && g_rc.src3Srv != kInvalidDescriptor) {
			Texture2D<float2> hitTex = ResourceDescriptorHeap[g_rc.src3Srv];
			float2 hd = hitTex.Load(int3(a_dtid.xy, 0));
			hitDistM = hd.x;
			roughness = hd.y;
		}

		// Operate directly on premultiplied rawRgb for BOTH diffuse (a=1) and specular (rad * conf):
		// Blending premultiplied radiance + alpha linearly is 100% energy-conserving (fixes specular conf^2 double-darkening!).
		float3 currComp = ToneCompress(rawRgb);
		float3 m1 = 0.0;
		float3 m2 = 0.0;
		float aMin = rawAlpha;
		float aMax = rawAlpha;
		float wSum = 0.0;
		float neighborMaxLuma = 0.0;
		float neighborSumLuma = 0.0;
		float neighborW = 0.0;

		[unroll] for (int dy = -1; dy <= 1; ++dy)
		{
			[unroll] for (int dx = -1; dx <= 1; ++dx)
			{
				int2 nPx = clamp(int2(a_dtid.xy) + int2(dx, dy), int2(0, 0), maxDim);
				int2 nFull = min(nPx * int(scale), maxFull);
				float nHw = depthTex.Load(int3(nFull, 0));
				float nZ = IsValidWorldDepth(nHw) ? HwDepthToViewZ(g_cam, nHw) : 1e6;
				float dw = (dx == 0 && dy == 0) ? 1.0 : exp(-abs(nZ - centerZ) / max(centerZ * 0.05, 6.0));
				float4 ns = rawTex.Load(int3(nPx, 0));
				float na = isSpec ? saturate(ns.a) : 1.0;
				float3 nComp = ToneCompress(SanitizeHdr(ns.rgb));
				float3 ycocg = RGBToYCoCg(nComp);
				m1 += ycocg * dw;
				m2 += ycocg * ycocg * dw;
				if (dw > 0.35) {
					aMin = min(aMin, na);
					aMax = max(aMax, na);
					if (!(dx == 0 && dy == 0)) {
						float nl = Luminance(nComp);
						neighborMaxLuma = max(neighborMaxLuma, nl);
						neighborSumLuma += nl * dw;
						neighborW += dw;
					}
				}
				wSum += dw;
			}
		}
		float invW = 1.0 / max(wSum, 1e-4);
		float3 mean = m1 * invW;
		float3 sigma = sqrt(max(0.0, m2 * invW - mean * mean));
		float spatialVar = max(sigma.x * sigma.x, 1e-4);

		// 1-spp isolated firefly suppressor (for diffuse GI & rough specular; mirror < 0.08 stays untouched!):
		// Prevents isolated 1-spp spikes from flashing as bright white dots when moving/disoccluding in dark interiors!
		if ((!isSpec || roughness > 0.10) && neighborW > 1.5) {
			float currL = Luminance(currComp);
			float avgNL = neighborSumLuma / neighborW;
			float fireflyCeil = max(neighborMaxLuma * 1.15, avgNL * 2.25 + 0.04);
			if (currL > fireflyCeil && currL > 1e-4) {
				currComp *= fireflyCeil / currL;
				rawRgb = SanitizeHdr(ToneDecompress(currComp));
			}
		}

		bool reset = (g_cam.FrameAndCounts.w & 64u) != 0u;
		bool canReproj = !reset &&
		                 (g_rc.temporalStability > 0.001) &&
		                 (g_rc.src1Srv != kInvalidDescriptor) &&
		                 (g_rc.src2Srv != kInvalidDescriptor) &&
		                 ((g_cam.FrameAndCounts.w & 8u) != 0u) &&
		                 (g_cam.GBufferSrvs.w != kInvalidDescriptor);

		if (canReproj) {
			Texture2D<float2> mvTex = ResourceDescriptorHeap[g_cam.GBufferSrvs.w];
			float2 mv = mvTex.Load(int3(fullPx, 0));
			float2 curUV = (float2(fullPx) + 0.5) / max(float2(g_cam.RenderAndPrevDims.xy), float2(1.0, 1.0));
			float2 prevUV = curUV + mv;

			// Specular virtual-hit-point parallax reprojection (Stachowiak 2015 / FFX DNSR)
			if (isSpec && roughness < 0.28 && hitDistM > 0.15) {
				float3 camPos = CameraWorldOrigin(g_cam);
				float3 viewDir = normalize(centerWorld - camPos);
				float3 virtualPos = centerWorld + viewDir * (hitDistM * kUnitsPerMeter);
				float virtPrevHw = 0.0;
				float2 uvVirt = ProjectWorldToPrevUV(g_cam, virtualPos, virtPrevHw);
				if (all(uvVirt >= 0.0) && all(uvVirt < 1.0) && g_cam.ExtraSrvs.w != kInvalidDescriptor) {
					Texture2D<float> prevDepthTex = ResourceDescriptorHeap[g_cam.ExtraSrvs.w];
					int2 virtFull = clamp(int2(uvVirt * float2(g_cam.RenderAndPrevDims.zw)), int2(0, 0), max(int2(g_cam.RenderAndPrevDims.zw) - 1, int2(0, 0)));
					float virtSurfHw = prevDepthTex.Load(int3(virtFull, 0));
					if (IsValidWorldDepth(virtSurfHw)) {
						float virtSurfZ = HwDepthToViewZ(g_cam, virtSurfHw);
						if (abs(virtSurfZ - centerZ) <= max(centerZ * 0.08, 12.0)) {
							prevUV = uvVirt;
						}
					}
				}
			}

			if (all(prevUV >= 0.0) && all(prevUV < 1.0)) {
				bool depthOk = true;
				if (g_cam.ExtraSrvs.w != kInvalidDescriptor) {
					Texture2D<float> prevDepthTex = ResourceDescriptorHeap[g_cam.ExtraSrvs.w];
					int2 prevFull = clamp(int2(prevUV * float2(g_cam.RenderAndPrevDims.zw)), int2(0, 0), max(int2(g_cam.RenderAndPrevDims.zw) - 1, int2(0, 0)));
					float prevHw = prevDepthTex.Load(int3(prevFull, 0));
					float prevZ = HwDepthToViewZ(g_cam, prevHw);
					depthOk = IsValidWorldDepth(prevHw) && (abs(prevZ - centerZ) <= max(centerZ * 0.06, 10.0));
				}

				if (depthOk) {
					Texture2D<float4> prevHistTex = ResourceDescriptorHeap[g_rc.src1Srv];
					Texture2D<float2> prevMomTex = ResourceDescriptorHeap[g_rc.src2Srv];
					uint2 histAlloc;
					prevHistTex.GetDimensions(histAlloc.x, histAlloc.y);
					float2 histUV = PrevRenderUVToTexUV(prevUV, g_cam.RenderAndPrevDims.zw, scale, histAlloc);
					SamplerState samp = SamplerDescriptorHeap[kLinearClampSampler];

					float4 prevSample = prevHistTex.SampleLevel(samp, histUV, 0.0);
					float2 prevMom = prevMomTex.SampleLevel(samp, histUV, 0.0);

					float prevA = isSpec ? saturate(prevSample.a) : 1.0;
					float3 prevYCoCg = RGBToYCoCg(ToneCompress(SanitizeHdr(prevSample.rgb)));

					float gamma = isSpec ? lerp(1.35, 1.90, saturate(roughness * 2.0)) : 2.0;
					float3 clampedPrevComp = max(0.0, YCoCgToRGB(clamp(prevYCoCg, mean - gamma * sigma, mean + gamma * sigma)));
					float clampedPrevA = isSpec ? clamp(prevA, aMin, aMax) : 1.0;

					float maxHist = float(clamp(g_rc.maxHistFrames, 4u, 32u));
					float newHist = min(max(prevMom.y, 0.0) + 1.0, maxHist);
					float minAlpha = 1.0 - saturate(g_rc.temporalStability);
					float alpha = max(1.0 / newHist, minAlpha);

					float3 blendedComp = lerp(clampedPrevComp, currComp, alpha);
					float3 blendedHdr = SanitizeHdr(ToneDecompress(blendedComp));
					float blendedA = isSpec ? lerp(clampedPrevA, rawAlpha, alpha) : 1.0;
					float blendedVar = lerp(prevMom.x, spatialVar, max(alpha, 0.15));

					outHist[a_dtid.xy] = float4(blendedHdr, blendedA);
					outMom[a_dtid.xy] = float2(blendedVar, newHist);
					return;
				}
			}
		}

		outHist[a_dtid.xy] = float4(rawRgb, rawAlpha);
		outMom[a_dtid.xy] = float2(spatialVar, 1.0);
		return;
	}

	// ---------------------------------------------------------------------
	// Mode 1: Fast Smooth Geo-Plane + Variance-Guided A-Trous Bilateral Pass
	// Uses smooth center geometric plane normal (never bumpy wood/brick normal map!)
	// -> eliminates dark-area flashing white dots & checkerboard waffle patterns!
	// ---------------------------------------------------------------------
	Texture2D<float4> srcTex = ResourceDescriptorHeap[g_rc.src0Srv];
	Texture2D<float2> momTex = ResourceDescriptorHeap[g_rc.src1Srv];
	RWTexture2D<float4> dstTex = ResourceDescriptorHeap[g_rc.dst0Uav];
	RWTexture2D<float2> dstMom = ResourceDescriptorHeap[g_rc.dst1Uav];

	float4 center = srcTex.Load(int3(a_dtid.xy, 0));
	float2 centerMom = momTex.Load(int3(a_dtid.xy, 0));

	if (g_cam.SceneSrvs.w == kInvalidDescriptor) {
		dstTex[a_dtid.xy] = center;
		dstMom[a_dtid.xy] = centerMom;
		return;
	}

	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
	float centerHw = depthTex.Load(int3(fullPx, 0));
	if (!IsValidWorldDepth(centerHw)) {
		dstTex[a_dtid.xy] = center;
		dstMom[a_dtid.xy] = centerMom;
		return;
	}

	float roughness = 0.85;
	if (isSpec && g_rc.src2Srv != kInvalidDescriptor) {
		Texture2D<float2> hitTex = ResourceDescriptorHeap[g_rc.src2Srv];
		roughness = hitTex.Load(int3(a_dtid.xy, 0)).y;
		// Mirror reflections (< 0.05 roughness) bypass spatial blurring to stay razor sharp!
		if (roughness < 0.05) {
			dstTex[a_dtid.xy] = center;
			dstMom[a_dtid.xy] = centerMom;
			return;
		}
	}

	float3 centerView = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, centerHw);
	float centerZ = abs(centerView.z);
	float3 centerShadingVS = LoadShadingNormalVS(g_cam, fullPx);
	float3 centerGeoN_VS = ReconstructGeoNormalVS(g_cam, depthTex, fullPx, centerHw, centerView, centerShadingVS);
	float invPlaneTol = 1.0 / max(centerZ * 0.018, 2.5);

	float centerLuma = Luminance(ToneCompress(SanitizeHdr(center.rgb)));
	// Wider luminance sigma when temporal history is fresh (< 4 frames, e.g. while running/turning) -> wipes 1-spp noise immediately!
	float freshBoost = lerp(2.0, 1.0, saturate((centerMom.y - 1.0) / 4.0));
	float sigmaL = max(sqrt(max(centerMom.x, 1e-5)) * (isSpec ? 2.5 : 4.0) * freshBoost, 0.06);

	// Keep Pass 0 (stepSize == 1) at stepPx == 1 so every 1-spp isolated spike is dissolved BEFORE widening!
	float resScale = clamp(float(g_rc.width) / 1920.0, 0.75, 1.5);
	float roughStepScale = isSpec ? lerp(0.50, 1.20, saturate(roughness * 2.0)) : 1.0;
	int stepPx = (g_rc.stepSize <= 1u) ? 1 : max(2, int(round(float(g_rc.stepSize) * resScale * roughStepScale)));

	static const float kAtrous[3] = { 1.0, 2.0 / 3.0, 1.0 / 6.0 };
	float4 sumVal = center;
	float sumVar = centerMom.x;
	float wSum = 1.0;

	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			if (dx == 0 && dy == 0)
				continue;
			int2 nCoord = clamp(int2(a_dtid.xy) + int2(dx, dy) * stepPx, int2(0, 0), maxDim);
			int2 nFull = min(nCoord * int(scale), maxFull);
			float nHw = depthTex.Load(int3(nFull, 0));
			if (!IsValidWorldDepth(nHw))
				continue;

			float3 nView = ReconstructViewPos(g_cam, float2(nFull) + 0.5, nHw);
			float planeDist = abs(dot(nView - centerView, centerGeoN_VS)) * invPlaneTol;
			if (planeDist > 3.0)
				continue;

			float wn = 1.0;
			if (isSpec) {
				// Specular reflections on curved metal respect gentle shading-normal alignment (exp 12 instead of 64)
				float3 nShadingVS = LoadShadingNormalVS(g_cam, nFull);
				wn = pow(saturate(dot(centerShadingVS, nShadingVS)), 12.0);
				if (wn < 1e-3)
					continue;
			}

			float4 s = srcTex.Load(int3(nCoord, 0));
			float sLuma = Luminance(ToneCompress(SanitizeHdr(s.rgb)));
			float wl = exp(-abs(sLuma - centerLuma) / sigmaL);
			float wd = exp(-planeDist * planeDist);
			float wk = kAtrous[abs(dx)] * kAtrous[abs(dy)];
			float w = wk * wd * wn * wl;

			sumVal += s * w;
			sumVar += momTex.Load(int3(nCoord, 0)).x * w * w;
			wSum += w;
		}
	}

	float invW = 1.0 / max(wSum, 1e-4);
	dstTex[a_dtid.xy] = sumVal * invW;
	dstMom[a_dtid.xy] = float2(sumVar * invW * invW, centerMom.y);
}
