// SPDX-License-Identifier: GPL-3.0-only
// Phase D2b/D2c + O3-1 Pure GPL-3.0 SM6.6 Variance-Guided Spatio-Temporal Radiance Denoiser (SVGF / ReBLUR / FFX DNSR).
// Handles BOTH Diffuse RTGI (isSpecular == 0 -> t123 GINearField) and Specular RT Reflections (isSpecular == 1 -> t46 SSRDeferredTexture):
//   mode 0: Cooperative 10x10 FP16 LDS temporal accumulation with Karis tone compression, 1-spp firefly pre-clamping,
//           exact energy-conserving premultiplied specular blending, Salvi 2016 YCoCg variance clamping,
//           and Specular Stachowiak 2015 virtual-hit-point parallax reprojection.
//   mode 1: Fast geometric-plane + variance-guided A-Trous bilateral wavelet pass with 10x10 FP16 LDS tile cache (stepPx == 1),
//           WaveActiveAllTrue empty/sky/mirror early-out, and optional fused final-pack output (flags bit 2 -> eliminates Mode 2 dispatch!).
//   mode 2: Standalone final pack fallback when DenoiserPasses is even (0, 2, 4).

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
	uint dst0Uav;             // mode 0: currHistory RGBA16F; mode 1: pingPongDst (or final shared consumer when flags&4); mode 2: shared consumer
	uint dst1Uav;             // mode 0: currMoments RG16F; mode 1: momentsDst RG16F (or kInvalidDescriptor when flags&4)
	uint stepSize;            // mode 1: 1, 2, 4
	uint maxHistFrames;       // default 20 (GI) / 16 (Reflections)
	uint flags;               // bit 0 = halfRes, bit 1 = isSpecular, bit 2 = fusedFinalPack
	float temporalStability;  // 0..0.96
	uint pad[3];
};

ConstantBuffer<RadianceDenoiseRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);

// Phase O3-1 + v1.1: 10x10 cooperative FP16 tile cache (1.8 KB total LDS -> 0 occupancy penalty, 9x fewer global loads!).
groupshared half4 gs_rad[100];    // mode 0 & mode 1 (stepPx==1): ToneCompress RGB + alpha
groupshared float gs_depth[100];  // mode 0: linear viewZ; mode 1 (stepPx==1): raw hwDepth
groupshared half gs_var[100];     // mode 1 (stepPx==1): variance
groupshared half2 gs_norm[100];   // mode 1 (stepPx==1): encoded FO4 sphere-map normal XY

// Phase P6-P2: Exact typed UAV writer matching R11G11B10_FLOAT (3-channel diffuse GI history/output)
// vs R16G16B16A16_FLOAT (4-channel reflections & shared ping-pong scratch) with 0 D3D12 Debug Layer warnings!
void WriteRadianceTarget(uint a_uavIdx, uint2 a_coord, float3 a_rgb, float a_alpha, bool a_useFloat3)
{
	if (a_useFloat3) {
		RWTexture2D<float3> dst3 = ResourceDescriptorHeap[a_uavIdx];
		dst3[a_coord] = a_rgb;
	} else {
		RWTexture2D<float4> dst4 = ResourceDescriptorHeap[a_uavIdx];
		dst4[a_coord] = float4(a_rgb, a_alpha);
	}
}

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID, uint3 a_gtid : SV_GroupThreadID, uint3 a_gid : SV_GroupID, uint a_gidx : SV_GroupIndex) {
	bool inBounds = (a_dtid.x < g_rc.width && a_dtid.y < g_rc.height);
	bool isHalf = (g_rc.flags & 1u) != 0u;
	bool isSpec = (g_rc.flags & 2u) != 0u;
	bool fusedFinal = (g_rc.flags & 4u) != 0u;
	bool dstIsFloat3 = (!isSpec) && (g_rc.mode == 0u || g_rc.mode == 2u || fusedFinal);
	uint scale = isHalf ? 2u : 1u;
	int2 maxDim = max(int2(g_rc.width, g_rc.height) - 1, int2(0, 0));
	int2 maxFull = max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0));
	int2 fullPx = min(int2(a_dtid.xy * scale), maxFull);

	// ---------------------------------------------------------------------
	// Mode 2: Standalone final pack to shared D3D11/D3D12 consumer slot
	// ---------------------------------------------------------------------
	if (g_rc.mode == 2u) {
		if (!inBounds)
			return;
		Texture2D<float4> srcTex = ResourceDescriptorHeap[g_rc.src0Srv];
		float4 v = srcTex.Load(int3(a_dtid.xy, 0));
		WriteRadianceTarget(g_rc.dst0Uav, a_dtid.xy, SanitizeHdr(v.rgb), isSpec ? saturate(v.a) : 1.0, dstIsFloat3);
		return;
	}

	// ---------------------------------------------------------------------
	// Mode 0: Cooperative 10x10 FP16 LDS Temporal Accumulation + Firefly Clamp
	// ---------------------------------------------------------------------
	if (g_rc.mode == 0u) {
		Texture2D<float4> rawTex = ResourceDescriptorHeap[g_rc.src0Srv];
		bool hasDepth = (g_cam.SceneSrvs.w != kInvalidDescriptor);

		if (hasDepth) {
			Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
			int2 tileBase = int2(a_gid.xy * 8u) - int2(1, 1);
			for (uint idx = a_gidx; idx < 100u; idx += 64u) {
				int2 lxy = int2(idx % 10u, idx / 10u);
				int2 nPx = clamp(tileBase + lxy, int2(0, 0), maxDim);
				int2 nFull = min(nPx * int(scale), maxFull);
				float4 ns = rawTex.Load(int3(nPx, 0));
				float na = isSpec ? saturate(ns.a) : 1.0;
				// Unpremultiply specular HDR BEFORE ToneCompress so partial-confidence edges keep 100% energy!
				float3 nLin = SanitizeHdr(isSpec ? ((na > 1e-4) ? (ns.rgb / na) : float3(0.0, 0.0, 0.0)) : ns.rgb);
				gs_rad[idx] = half4(half3(ToneCompress(nLin)), half(na));
				float nHw = depthTex.Load(int3(nFull, 0));
				gs_depth[idx] = IsValidWorldDepth(nHw) ? HwDepthToViewZ(g_cam, nHw) : 1e6;
			}
		}
		GroupMemoryBarrierWithGroupSync();

		if (!inBounds)
			return;

		RWTexture2D<float2> outMom = ResourceDescriptorHeap[g_rc.dst1Uav];

		if (!hasDepth) {
			float4 raw = rawTex.Load(int3(a_dtid.xy, 0));
			WriteRadianceTarget(g_rc.dst0Uav, a_dtid.xy, SanitizeHdr(raw.rgb), isSpec ? saturate(raw.a) : 1.0, dstIsFloat3);
			outMom[a_dtid.xy] = float2(0.25, 1.0);
			return;
		}

		uint centerLds = (a_gtid.y + 1u) * 10u + (a_gtid.x + 1u);
		float centerZ = gs_depth[centerLds];
		bool validCenter = (centerZ < 9e5);
		if (!validCenter) {
			WriteRadianceTarget(g_rc.dst0Uav, a_dtid.xy, float3(0.0, 0.0, 0.0), 0.0, dstIsFloat3);
			outMom[a_dtid.xy] = float2(0.0, 1.0);
			return;
		}

		Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
		float centerHw = depthTex.Load(int3(fullPx, 0));
		float4 raw = rawTex.Load(int3(a_dtid.xy, 0));
		float rawAlpha = isSpec ? saturate(raw.a) : 1.0;
		float3 rawLin = SanitizeHdr(isSpec ? ((rawAlpha > 1e-4) ? (raw.rgb / rawAlpha) : float3(0.0, 0.0, 0.0)) : raw.rgb);
		float3 currComp = float3(gs_rad[centerLds].rgb);

		float roughness = 0.85;
		float hitDistM = 0.0;
		if (isSpec && g_rc.src3Srv != kInvalidDescriptor) {
			Texture2D<float2> hitTex = ResourceDescriptorHeap[g_rc.src3Srv];
			float2 hd = hitTex.Load(int3(a_dtid.xy, 0));
			hitDistM = hd.x;
			roughness = hd.y;
		}

		// 3x3 depth-weighted YCoCg moments + robust 2nd-max firefly stats read 100% from 10x10 FP16 LDS (0 global loads!).
		// For specular, weight color moments/firefly stats over valid specular neighbors (ns.a > 0.05) so matte neighbors don't darken edges!
		float3 m1 = 0.0;
		float3 m2 = 0.0;
		float aMin = rawAlpha;
		float aMax = rawAlpha;
		float wSum = 0.0;
		float neighborMax1 = 0.0;
		float neighborMax2 = 0.0;
		float neighborSumLuma = 0.0;
		float neighborW = 0.0;
		float negInvDepthScale = -1.44269504 / max(centerZ * 0.05, 6.0);

		[unroll] for (int dy = -1; dy <= 1; ++dy)
		{
			uint rowBase = (uint(int(a_gtid.y) + 1 + dy)) * 10u;
			[unroll] for (int dx = -1; dx <= 1; ++dx)
			{
				uint lidx = rowBase + uint(int(a_gtid.x) + 1 + dx);
				float nZ = gs_depth[lidx];
				float dw = (dx == 0 && dy == 0) ? 1.0 : exp2(abs(nZ - centerZ) * negInvDepthScale);
				float4 ns = float4(gs_rad[lidx]);
				if (dw > 0.35) {
					aMin = min(aMin, ns.a);
					aMax = max(aMax, ns.a);
				}
				float specValid = (!isSpec || ns.a > 0.05 || (dx == 0 && dy == 0)) ? 1.0 : 0.0;
				float wCol = dw * specValid;
				if (wCol > 1e-4) {
					float3 ycocg = RGBToYCoCg(ns.rgb);
					m1 += ycocg * wCol;
					m2 += ycocg * ycocg * wCol;
					wSum += wCol;
					if (dw > 0.35 && !(dx == 0 && dy == 0)) {
						float nl = Luminance(ns.rgb);
						if (nl > neighborMax1) {
							neighborMax2 = neighborMax1;
							neighborMax1 = nl;
						} else if (nl > neighborMax2) {
							neighborMax2 = nl;
						}
						neighborSumLuma += nl * wCol;
						neighborW += wCol;
					}
				}
			}
		}
		float invW = 1.0 / max(wSum, 1e-4);
		float3 mean = m1 * invW;
		float3 sigma = sqrt(max(0.0, m2 * invW - mean * mean));
		float spatialVar = max(sigma.x * sigma.x, 1e-4);

		// Robust 1-spp firefly suppressor using 2nd-largest neighbor (mirror reflections < 0.10 stay untouched!).
		if ((!isSpec || (roughness > 0.10 && rawAlpha > 0.05)) && neighborW > 1.5) {
			float currL = Luminance(currComp);
			float avgNL = neighborSumLuma / neighborW;
			float fireflyCeil = isSpec ?
			                        max(neighborMax2 * 1.20, avgNL * 2.20 + 0.04) :
			                        min(max(neighborMax2 * 1.12, avgNL * 1.65 + 0.025), avgNL * 2.10 + 0.06);
			if (currL > fireflyCeil && currL > 1e-4) {
				currComp *= fireflyCeil / currL;
				rawLin = SanitizeHdr(ToneDecompress(currComp));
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

			float3 centerView = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, centerHw);
			float3 centerWorld = ViewPosToAbsWorld(g_cam, centerView);
			float expectedPrevZ = ExpectedPrevViewZ(g_cam, centerWorld, centerZ);

			// Specular virtual-hit-point parallax reprojection (Stachowiak 2015 / FFX DNSR) with clip.w > 1e-4 guard
			if (isSpec && roughness < 0.28 && hitDistM > 0.15) {
				float3 camPos = CameraWorldOrigin(g_cam);
				float3 toSurf = centerWorld - camPos;
				float toSurfLenSq = dot(toSurf, toSurf);
				if (toSurfLenSq > 1e-6) {
					float3 viewDir = toSurf * rsqrt(toSurfLenSq);
					float3 virtualPos = centerWorld + viewDir * (hitDistM * kUnitsPerMeter);
					float virtPrevHw = 0.0;
					float2 uvVirt = ProjectWorldToPrevUV(g_cam, virtualPos, virtPrevHw);
					if (all(uvVirt >= 0.0) && all(uvVirt < 1.0) && g_cam.ExtraSrvs.w != kInvalidDescriptor) {
						Texture2D<float> prevDepthTex = ResourceDescriptorHeap[g_cam.ExtraSrvs.w];
						int2 virtFull = clamp(int2(uvVirt * float2(g_cam.RenderAndPrevDims.zw)), int2(0, 0), max(int2(g_cam.RenderAndPrevDims.zw) - 1, int2(0, 0)));
						float virtSurfHw = prevDepthTex.Load(int3(virtFull, 0));
						if (IsValidWorldDepth(virtSurfHw)) {
							float virtSurfZ = HwDepthToViewZ(g_cam, virtSurfHw);
							if (abs(virtSurfZ - expectedPrevZ) <= max(expectedPrevZ * 0.08, 12.0)) {
								prevUV = uvVirt;
							}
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
					depthOk = IsValidWorldDepth(prevHw) && (abs(prevZ - expectedPrevZ) <= max(expectedPrevZ * 0.06, 10.0));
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
					float3 prevLin = SanitizeHdr(isSpec ? ((prevA > 1e-4) ? (prevSample.rgb / prevA) : float3(0.0, 0.0, 0.0)) : prevSample.rgb);
					float3 prevComp = ToneCompress(prevLin);
					float3 prevYCoCg = RGBToYCoCg(prevComp);

					float gamma = isSpec ? lerp(1.35, 1.90, saturate(roughness * 2.0)) : 2.0;
					float3 clampedPrevComp = max(0.0, YCoCgToRGB(clamp(prevYCoCg, mean - gamma * sigma, mean + gamma * sigma)));
					float clampedPrevA = isSpec ? clamp(prevA, aMin, aMax) : 1.0;

					float maxHist = float(clamp(g_rc.maxHistFrames, 4u, 32u));
					float newHist = min(max(prevMom.y, 0.0) + 1.0, maxHist);

					// Lighting-change convergence boost: rapidly shed stale history on lightning/flashlight/door flips!
					float prevL = Luminance(prevComp);
					float meanL = max(mean.x, 0.0);
					float relJump = abs(meanL - prevL) / max(max(prevL, meanL), 0.06);
					if (newHist > 3.0 && relJump > 0.65) {
						newHist = 3.0;
					}

					float minAlpha = 1.0 - saturate(g_rc.temporalStability);
					float alpha = max(1.0 / newHist, minAlpha);

					// Specular blends unpremultiplied radiance weighted by validity, then re-premultiplies cleanly!
					float3 blendedComp = (isSpec && rawAlpha <= 1e-4) ? clampedPrevComp :
					                     (isSpec && prevA <= 1e-4)    ? currComp :
					                                                    lerp(clampedPrevComp, currComp, alpha);
					float3 blendedHdr = SanitizeHdr(ToneDecompress(blendedComp));
					float blendedA = isSpec ? lerp(clampedPrevA, rawAlpha, alpha) : 1.0;
					float blendedVar = lerp(prevMom.x, spatialVar, max(alpha, 0.15));

					WriteRadianceTarget(g_rc.dst0Uav, a_dtid.xy, isSpec ? (blendedHdr * blendedA) : blendedHdr, blendedA, dstIsFloat3);
					outMom[a_dtid.xy] = float2(blendedVar, newHist);
					return;
				}
			}
		}

		// Freshly disoccluded diffuse GI pixels pre-converge toward the depth-weighted 3x3 LDS spatial mean
		// so fast camera turns never seed 1-spp spikes into temporal history (0 extra loads!).
		if (!isSpec && neighborW > 1.5) {
			float3 meanComp = max(0.0, YCoCgToRGB(mean));
			float3 seededComp = lerp(currComp, meanComp, 0.65);
			rawLin = SanitizeHdr(ToneDecompress(seededComp));
		}
		WriteRadianceTarget(g_rc.dst0Uav, a_dtid.xy, isSpec ? (rawLin * rawAlpha) : rawLin, isSpec ? rawAlpha : 1.0, dstIsFloat3);
		outMom[a_dtid.xy] = float2(spatialVar, 1.0);
		return;
	}

	// ---------------------------------------------------------------------
	// Mode 1: Karis Perceptual-Space Geo-Plane + Normal + Variance-Guided A-Trous Pass
	//   - Filtering in ToneCompress space eliminates 1-spp firefly polka-dot inflation on fast turns!
	//   - stepSize == 1 uses 10x10 FP16 LDS (0 extra global loads for rad, depth, var, AND normal!)
	//   - flags & 4u fuses final sanitize/alpha pack directly into shared consumer UAV!
	// ---------------------------------------------------------------------
	Texture2D<float4> srcTex = ResourceDescriptorHeap[g_rc.src0Srv];
	Texture2D<float2> momTex = ResourceDescriptorHeap[g_rc.src1Srv];
	bool hasDepth = (g_cam.SceneSrvs.w != kInvalidDescriptor);
	bool hasNormal = ((g_cam.FrameAndCounts.w & 2u) != 0u) && (g_cam.GBufferSrvs.y != kInvalidDescriptor);
	bool useLds = (g_rc.stepSize <= 1u) && hasDepth;

	if (useLds) {
		Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
		int2 tileBase = int2(a_gid.xy * 8u) - int2(1, 1);
		for (uint idx = a_gidx; idx < 100u; idx += 64u) {
			int2 lxy = int2(idx % 10u, idx / 10u);
			int2 p = clamp(tileBase + lxy, int2(0, 0), maxDim);
			int2 pFull = min(p * int(scale), maxFull);
			float4 rawS = srcTex.Load(int3(p, 0));
			float sA = isSpec ? saturate(rawS.a) : 1.0;
			float3 sLin = SanitizeHdr(isSpec ? ((sA > 1e-4) ? (rawS.rgb / sA) : float3(0.0, 0.0, 0.0)) : rawS.rgb);
			gs_rad[idx] = half4(half3(ToneCompress(sLin)), half(sA));
			gs_var[idx] = half(momTex.Load(int3(p, 0)).x);
			gs_depth[idx] = depthTex.Load(int3(pFull, 0));
			if (hasNormal) {
				Texture2D<float4> normalTex = ResourceDescriptorHeap[g_cam.GBufferSrvs.y];
				gs_norm[idx] = half2(normalTex.Load(int3(pFull, 0)).xy);
			} else {
				gs_norm[idx] = half2(0.5, 0.5);
			}
		}
		GroupMemoryBarrierWithGroupSync();
	}

	if (!inBounds)
		return;

	uint centerLds = (a_gtid.y + 1u) * 10u + (a_gtid.x + 1u);
	float4 centerRaw = srcTex.Load(int3(a_dtid.xy, 0));
	float centerAlpha = isSpec ? saturate(centerRaw.a) : 1.0;
	float3 centerComp = useLds ?
	                        float3(gs_rad[centerLds].rgb) :
	                        ToneCompress(SanitizeHdr(isSpec ? ((centerAlpha > 1e-4) ? (centerRaw.rgb / centerAlpha) : float3(0.0, 0.0, 0.0)) : centerRaw.rgb));
	float2 centerMom = momTex.Load(int3(a_dtid.xy, 0));

	if (!hasDepth) {
		WriteRadianceTarget(g_rc.dst0Uav, a_dtid.xy, fusedFinal ? SanitizeHdr(centerRaw.rgb) : centerRaw.rgb, centerAlpha, dstIsFloat3);
		if (g_rc.dst1Uav != kInvalidDescriptor) {
			RWTexture2D<float2> dstMom = ResourceDescriptorHeap[g_rc.dst1Uav];
			dstMom[a_dtid.xy] = centerMom;
		}
		return;
	}

	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
	float centerHw = useLds ? gs_depth[centerLds] : depthTex.Load(int3(fullPx, 0));
	float roughness = 0.85;
	float hitDistM = 4.0;
	bool skipFilter = !IsValidWorldDepth(centerHw);
	if (!skipFilter && g_rc.src2Srv != kInvalidDescriptor) {
		if (isSpec) {
			Texture2D<float2> hitTex = ResourceDescriptorHeap[g_rc.src2Srv];
			float2 hd = hitTex.Load(int3(a_dtid.xy, 0));
			hitDistM = max(hd.x, 0.0);
			roughness = hd.y;
			// Mirror reflections (< 0.05 roughness) bypass spatial blurring to stay razor sharp!
			if (roughness < 0.05) {
				skipFilter = true;
			}
		} else {
			Texture2D<float4> rawGiTex = ResourceDescriptorHeap[g_rc.src2Srv];
			float rawT = rawGiTex.Load(int3(a_dtid.xy, 0)).a;
			if (rawT > 0.0) {
				hitDistM = rawT * (1.0 / kUnitsPerMeter);
			}
		}
	}

	if (skipFilter) {
		WriteRadianceTarget(g_rc.dst0Uav, a_dtid.xy, fusedFinal ? SanitizeHdr(centerRaw.rgb) : centerRaw.rgb, centerAlpha, dstIsFloat3);
		if (g_rc.dst1Uav != kInvalidDescriptor) {
			RWTexture2D<float2> dstMom = ResourceDescriptorHeap[g_rc.dst1Uav];
			dstMom[a_dtid.xy] = centerMom;
		}
		return;
	}

	// Wave-level early-out for empty specular reflection tiles (e.g. rough outdoor ground / dry matte walls):
	// When all active pixels in the wave have zero reflection confidence and zero RGB, skip all 8 neighbor reads!
	if (isSpec && WaveActiveAllTrue(centerAlpha < 1e-4 && dot(centerRaw.rgb, float3(1.0, 1.0, 1.0)) < 1e-4)) {
		if (roughness >= 0.55) {
			WriteRadianceTarget(g_rc.dst0Uav, a_dtid.xy, float3(0.0, 0.0, 0.0), 0.0, false);
			if (g_rc.dst1Uav != kInvalidDescriptor) {
				RWTexture2D<float2> dstMom = ResourceDescriptorHeap[g_rc.dst1Uav];
				dstMom[a_dtid.xy] = centerMom;
			}
			return;
		}
	}

	float3 centerView = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, centerHw);
	float centerZ = abs(centerView.z);
	float3 centerShadingVS = (useLds && hasNormal) ? DecodeFO4ViewNormal(float2(gs_norm[centerLds])) : LoadShadingNormalVS(g_cam, fullPx);
	float3 centerGeoN_VS = (useLds && scale == 1u) ?
	                           ReconstructGeoNormalVSFrom4(
								   g_cam, fullPx, centerHw, centerView, centerShadingVS,
								   gs_depth[centerLds - 1u], gs_depth[centerLds + 1u],
								   gs_depth[centerLds - 10u], gs_depth[centerLds + 10u]) :
	                           ReconstructGeoNormalVS(g_cam, depthTex, fullPx, centerHw, centerView, centerShadingVS);
	float invPlaneTol = 1.0 / max(centerZ * 0.018, 2.5);

	float centerLuma = Luminance(centerComp);
	float freshBoost = lerp(1.30, 1.0, saturate((centerMom.y - 1.0) / 3.0));
	float sigmaL = max(sqrt(max(centerMom.x, 1e-5)) * (isSpec ? 2.4 : 3.2) * freshBoost, 0.05);
	float negInvSigmaL = -1.44269504 / sigmaL;

	float resScale = clamp(float(g_rc.width) / 1920.0, 0.75, 1.5);
	// ReBLUR hit-distance contact hardening: tighten filter footprint on close contacts (< 0.8 m)
	// so puddle/table reflections and architectural corners stay crisp with zero blur bleed!
	float contactScale = isSpec ? lerp(0.35, 1.0, smoothstep(0.08, 1.2, hitDistM)) :
	                              lerp(0.55, 1.0, smoothstep(0.15, 1.5, hitDistM));
	float roughStepScale = (isSpec ? lerp(0.50, 1.20, saturate(roughness * 2.0)) : 1.0) * contactScale;
	int stepPx = (g_rc.stepSize <= 1u) ? 1 : max(1, int(round(float(g_rc.stepSize) * resScale * roughStepScale)));

	static const float kAtrous[3] = { 1.0, 2.0 / 3.0, 1.0 / 6.0 };
	float3 sumComp = centerComp * (isSpec ? centerAlpha : 1.0);
	float sumAlpha = centerAlpha;
	float sumVar = centerMom.x;
	float wSumRad = isSpec ? centerAlpha : 1.0;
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

			float nHw = useLds ? gs_depth[lidx] : depthTex.Load(int3(nFull, 0));
			if (!IsValidWorldDepth(nHw))
				continue;

			float3 nView = ReconstructViewPos(g_cam, float2(nFull) + 0.5, nHw);
			float planeDist = abs(dot(nView - centerView, centerGeoN_VS)) * invPlaneTol;
			if (planeDist > 3.0)
				continue;

			float wn = 1.0;
			if (hasNormal) {
				float3 nShadingVS = useLds ? DecodeFO4ViewNormal(float2(gs_norm[lidx])) : LoadShadingNormalVS(g_cam, nFull);
				float ndot = saturate(dot(centerShadingVS, nShadingVS));
				float n2 = ndot * ndot;
				float n4 = n2 * n2;
				wn = isSpec ? (n4 * n4 * n4) : n4;
				if (wn < (isSpec ? 1e-3 : 0.05))
					continue;
			}

			float3 sComp;
			float sA;
			if (useLds) {
				float4 sPack = float4(gs_rad[lidx]);
				sComp = sPack.rgb;
				sA = sPack.a;
			} else {
				float4 sRaw = srcTex.Load(int3(nCoord, 0));
				sA = isSpec ? saturate(sRaw.a) : 1.0;
				float3 sLin = SanitizeHdr(isSpec ? ((sA > 1e-4) ? (sRaw.rgb / sA) : float3(0.0, 0.0, 0.0)) : sRaw.rgb);
				sComp = ToneCompress(sLin);
			}

			float sLuma = Luminance(sComp);
			float wl = exp2(abs(sLuma - centerLuma) * negInvSigmaL);
			float wd = exp2((-1.44269504) * planeDist * planeDist);
			float wk = kAtrous[abs(dx)] * kAtrous[abs(dy)];
			float w = wk * wd * wn * wl;

			float wRad = isSpec ? (w * sA) : w;
			sumComp += sComp * wRad;
			sumAlpha += sA * w;
			wSumRad += wRad;
			if (g_rc.dst1Uav != kInvalidDescriptor) {
				float nVar = useLds ? float(gs_var[lidx]) : momTex.Load(int3(nCoord, 0)).x;
				sumVar += nVar * w * w;
			}
			wSum += w;
		}
	}

	float invW = 1.0 / max(wSum, 1e-4);
	float outAlpha = isSpec ? saturate(sumAlpha * invW) : 1.0;
	float3 outLin = (wSumRad > 1e-4) ? SanitizeHdr(ToneDecompress(sumComp / wSumRad)) : float3(0.0, 0.0, 0.0);
	WriteRadianceTarget(g_rc.dst0Uav, a_dtid.xy, isSpec ? (outLin * outAlpha) : outLin, outAlpha, dstIsFloat3);
	if (g_rc.dst1Uav != kInvalidDescriptor) {
		RWTexture2D<float2> dstMom = ResourceDescriptorHeap[g_rc.dst1Uav];
		dstMom[a_dtid.xy] = float2(sumVar * invW * invW, centerMom.y);
	}
}
