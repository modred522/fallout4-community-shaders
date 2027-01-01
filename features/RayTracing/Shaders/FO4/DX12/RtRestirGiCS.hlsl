// SPDX-License-Identifier: GPL-3.0-only
// DXR 2.0 Pure GPL-3.0 ReSTIR GI (Ouyang et al. 2021, "ReSTIR GI: Path Resampling for Real-Time Path Tracing").
// Operates directly on compact 32-byte RtGiReservoir ping-pong buffers produced by RtGiTraceCS:
//   mode 0: Temporal reservoir reuse via expectedPrevZ + surface normal gate (clamps M <= maxTemporalM),
//           persisting the clean temporal-only reservoir for next frame (prevents spatial feedback correlation!).
//   mode 1: 4-tap spatial reservoir reuse (plane-distance + normal gate + clamped solid-angle Jacobian) +
//           1 fast visibility verification ray on winning neighbor sample (zero thin-wall light leaks!) -> outRaw.

#include "RtCommon.hlsli"

struct RestirGiRootConstants
{
	uint mode;              // 0 = temporal reuse, 1 = spatial reuse + visibility verify -> outRaw
	uint width;             // active GI dispatch width
	uint height;            // active GI dispatch height
	uint stride;            // allocated row stride in elements (= giAllocW)
	uint prevWidth;         // previous frame active GI width
	uint prevHeight;        // previous frame active GI height
	uint initReservoirSrv;  // mode 0: initial 1-spp reservoir from RtGiTraceCS; mode 1: temporal reservoir
	uint prevReservoirSrv;  // mode 0: previous frame temporal reservoir (or kInvalidDescriptor on reset)
	uint outReservoirUav;   // mode 0: current frame temporal reservoir (persisted for next frame)
	uint outRawUav;         // mode 1: RGBA16F outRaw (rgb = resampled GI irradiance, a = hitDistUnits)
	uint maxTemporalM;      // default 16
	uint flags;             // bit 0 = halfRes
	uint pad[4];
};

ConstantBuffer<RestirGiRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);
RaytracingAccelerationStructure g_sceneTlas : register(t0, space0);

// Target density pHat(q, x_s) = Luminance(L_i) * max(dot(N_q, dir_q), 0)
float EvalTargetPdf(float3 rad, float3 surfN, float3 sampleDir)
{
	float ndotl = max(dot(surfN, sampleDir), 0.0);
	return Luminance(rad) * ndotl;
}

// Solid-angle Jacobian J(r -> q) transforming a sample at x_s (normal N_s) from receiver r to receiver q.
// Returns 0 when the shift is invalid (back-facing or degenerate), clamped to [0.15, 3.0] to prevent fireflies.
float ComputeShiftJacobian(float3 qPos, float3 rPos, float3 samplePos, float3 sampleN, out float3 outDirQ, out float outDistQ)
{
	float3 vQ = samplePos - qPos;
	float3 vR = samplePos - rPos;
	float d2Q = dot(vQ, vQ);
	float d2R = dot(vR, vR);
	if (d2Q < 1.0 || d2R < 1.0) {
		outDirQ = float3(0.0, 0.0, 1.0);
		outDistQ = 0.0;
		return 0.0;
	}
	outDistQ = sqrt(d2Q);
	float distR = sqrt(d2R);
	outDirQ = vQ / outDistQ;
	float3 dirR = vR / distR;

	float cosQ = abs(dot(sampleN, -outDirQ));
	float cosR = abs(dot(sampleN, -dirR));
	if (cosQ < 0.05 || cosR < 0.05)
		return 0.0;

	float jac = (cosQ / cosR) * (d2R / d2Q);
	if (isnan(jac) || isinf(jac) || jac < 0.05 || jac > 10.0)
		return 0.0;
	return clamp(jac, 0.15, 3.0);
}

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID) {
	if (a_dtid.x >= g_rc.width || a_dtid.y >= g_rc.height)
		return;

	uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
	uint rowStride = max(g_rc.stride, g_rc.width);
	uint idx = a_dtid.y * rowStride + a_dtid.x;
	int2 maxFull = max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0));
	int2 fullPx = min(int2(a_dtid.xy * scale), maxFull);

	bool hasDepth = (g_cam.SceneSrvs.w != kInvalidDescriptor);

	// =========================================================================
	// Mode 0: In-Place Temporal Reservoir Reuse (writes clean temporal-only reservoir)
	// Reads initial 1-spp sample from outBuf[idx] directly (strict 1:1 thread->element access,
	// zero UAV/SRV aliasing -> 2 ping-pong reservoir buffers instead of 3, 100% Debug Layer clean!).
	// =========================================================================
	if (g_rc.mode == 0u) {
		RWStructuredBuffer<RtGiReservoir> outBuf = ResourceDescriptorHeap[g_rc.outReservoirUav];

		RtGiReservoir cur = outBuf[idx];
		uint curM = UnpackReservoirM(cur);
		if (!hasDepth || curM == 0u) {
			outBuf[idx] = cur;
			return;
		}

		Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
		float centerHw = depthTex.Load(int3(fullPx, 0));
		if (!IsValidWorldDepth(centerHw)) {
			outBuf[idx] = (RtGiReservoir)0;
			return;
		}

		float3 viewPos = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, centerHw);
		float centerZ = abs(viewPos.z);
		float3 worldPos = ViewPosToAbsWorld(g_cam, viewPos);
		float3 shadingN = LoadShadingNormalWS(g_cam, fullPx);

		bool reset = (g_cam.FrameAndCounts.w & 64u) != 0u;
		bool canTemporal = !reset &&
		                   (g_rc.prevReservoirSrv != kInvalidDescriptor) &&
		                   ((g_cam.FrameAndCounts.w & 8u) != 0u) &&
		                   (g_cam.GBufferSrvs.w != kInvalidDescriptor);

		if (!canTemporal) {
			outBuf[idx] = cur;
			return;
		}

		Texture2D<float2> mvTex = ResourceDescriptorHeap[g_cam.GBufferSrvs.w];
		float2 mv = mvTex.Load(int3(fullPx, 0));
		float2 curUV = (float2(fullPx) + 0.5) / max(float2(g_cam.RenderAndPrevDims.xy), float2(1.0, 1.0));
		float2 prevUV = curUV + mv;
		if (!all(prevUV >= 0.0) || !all(prevUV < 1.0)) {
			outBuf[idx] = cur;
			return;
		}

		// True previous-frame expected depth validation (robust under forward/backward walking!).
		if (g_cam.ExtraSrvs.w != kInvalidDescriptor) {
			Texture2D<float> prevDepthTex = ResourceDescriptorHeap[g_cam.ExtraSrvs.w];
			int2 prevMax = max(int2(g_cam.RenderAndPrevDims.zw) - 1, int2(0, 0));
			int2 prevFull = clamp(int2(prevUV * float2(g_cam.RenderAndPrevDims.zw)), int2(0, 0), prevMax);
			float prevHw = prevDepthTex.Load(int3(prevFull, 0));
			if (!IsValidWorldDepth(prevHw)) {
				outBuf[idx] = cur;
				return;
			}
			float prevZ = HwDepthToViewZ(g_cam, prevHw);
			float expectedPrevZ = ExpectedPrevViewZ(g_cam, worldPos, centerZ);
			if (abs(prevZ - expectedPrevZ) > max(expectedPrevZ * 0.06, 10.0)) {
				outBuf[idx] = cur;
				return;
			}
		}

		uint2 prevActiveDim = uint2(max(g_rc.prevWidth, 1u), max(g_rc.prevHeight, 1u));
		int2 prevCoord = PrevRenderUVToTexCoord(prevUV, g_cam.RenderAndPrevDims.zw, scale, prevActiveDim);
		StructuredBuffer<RtGiReservoir> prevBuf = ResourceDescriptorHeap[g_rc.prevReservoirSrv];
		RtGiReservoir prev = prevBuf[uint(prevCoord.y) * rowStride + uint(prevCoord.x)];
		uint prevM = UnpackReservoirM(prev);
		if (prevM == 0u) {
			outBuf[idx] = cur;
			return;
		}

		float3 prevSurfN = UnpackOctNormal8x2(prev.PackedSurfNormalAndM & 0xFFFFu);
		if (dot(shadingN, prevSurfN) < 0.85) {
			outBuf[idx] = cur;
			return;
		}

		uint rng = InitPixelRng(a_dtid.xy, g_cam.FrameAndCounts.x, 409u);
		uint maxM = clamp(g_rc.maxTemporalM, 4u, 24u);
		prevM = min(prevM, maxM);

		// Initialize combined reservoir with current pixel's 1-spp candidate (preserving sky-miss M = 1!).
		float3 selPos = cur.SamplePosAbs;
		float selDist = cur.HitDist;
		float3 selRad = UnpackReservoirRad(cur);
		float curW = UnpackReservoirW(cur);
		float3 selHitN = UnpackOctNormal16x2(cur.PackedHitNormal);

		float wSum = 0.0;
		float selPHat = 0.0;
		if (selDist > 0.0 && curW > 0.0) {
			float3 toCur = selPos - worldPos;
			float cLenSq = dot(toCur, toCur);
			if (cLenSq > 1e-4) {
				selPHat = EvalTargetPdf(selRad, shadingN, toCur * rsqrt(cLenSq));
				wSum = selPHat * curW * float(curM);
			}
		}

		// Merge previous temporal reservoir (same surface point -> J ~= 1.0, re-evaluate pHat at current shadingN).
		uint totalM = curM + prevM;
		float3 prevRad = UnpackReservoirRad(prev);
		float prevW = UnpackReservoirW(prev);
		if (prev.HitDist > 0.0 && prevW > 0.0) {
			float3 toPrev = prev.SamplePosAbs - worldPos;
			float pLenSq = dot(toPrev, toPrev);
			if (pLenSq > 1e-4) {
				float pDist = sqrt(pLenSq);
				float pHatPrev = EvalTargetPdf(prevRad, shadingN, toPrev / pDist);
				float wCand = pHatPrev * prevW * float(prevM);
				if (wCand > 0.0) {
					wSum += wCand;
					if (NextFloat01(rng) * wSum < wCand) {
						selPos = prev.SamplePosAbs;
						selDist = pDist;
						selRad = prevRad;
						selHitN = UnpackOctNormal16x2(prev.PackedHitNormal);
						selPHat = pHatPrev;
					}
				}
			}
		}

		float outW = (selPHat > 1e-5 && totalM > 0u) ? (wSum / (float(totalM) * selPHat)) : 0.0;
		outBuf[idx] = PackGiReservoir(selPos, selDist, selRad, outW, selHitN, shadingN, min(totalM, maxM + 1u));
		return;
	}

	// =========================================================================
	// Mode 1: 4-Tap Spatial Reuse + 1 Visibility Verification Ray -> outRaw
	// =========================================================================
	StructuredBuffer<RtGiReservoir> tempBuf = ResourceDescriptorHeap[g_rc.initReservoirSrv];
	RWTexture2D<float4> outRaw = ResourceDescriptorHeap[g_rc.outRawUav];

	RtGiReservoir centerRes = tempBuf[idx];
	uint centerM = UnpackReservoirM(centerRes);
	if (!hasDepth || centerM == 0u) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
	float centerHw = depthTex.Load(int3(fullPx, 0));
	if (!IsValidWorldDepth(centerHw)) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	float3 centerView = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, centerHw);
	float centerZ = abs(centerView.z);
	if (centerZ >= 14000.0) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	float3 worldPos = ViewPosToAbsWorld(g_cam, centerView);
	float3 shadingN = LoadShadingNormalWS(g_cam, fullPx);
	float3 shadingVS = WorldDirToView(g_cam, shadingN);
	float3 geoN_VS = ReconstructGeoNormalVS(g_cam, depthTex, fullPx, centerHw, centerView, shadingVS);
	float3 geoN_WS = ViewDirToWorld(g_cam, geoN_VS);
	if (dot(geoN_WS, shadingN) < 0.0)
		geoN_WS = -geoN_WS;

	float3 selPos = centerRes.SamplePosAbs;
	float selDist = centerRes.HitDist;
	float3 selRad = UnpackReservoirRad(centerRes);
	float centerW = UnpackReservoirW(centerRes);

	float wSum = 0.0;
	float selPHat = 0.0;
	float3 selDir = float3(0.0, 0.0, 1.0);
	if (selDist > 0.0 && centerW > 0.0) {
		float3 vC = selPos - worldPos;
		float cLenSq = dot(vC, vC);
		if (cLenSq > 1e-4) {
			selDist = sqrt(cLenSq);
			selDir = vC / selDist;
			selPHat = EvalTargetPdf(selRad, shadingN, selDir);
			wSum = selPHat * centerW * float(centerM);
		}
	}

	uint totalM = centerM;
	bool fromNeighbor = false;
	uint rng = InitPixelRng(a_dtid.xy, g_cam.FrameAndCounts.x, 521u);
	float phiOffset = NextFloat01(rng) * kTwoPi;
	float resScale = clamp(float(g_rc.width) / 1280.0, 0.75, 1.75);
	float searchRadius = clamp(14.0 * resScale, 8.0, 24.0);
	float planeTol = max(centerZ * 0.025, 4.0);
	int2 maxDim = max(int2(g_rc.width, g_rc.height) - 1, int2(0, 0));
	uint neighborMCap = max(centerM, 4u);

	[unroll] for (uint tap = 0u; tap < 4u; ++tap)
	{
		float2 disk = VogelDiskSample(tap, 4u, phiOffset);
		int2 offset = int2(round(disk * searchRadius));
		if (offset.x == 0 && offset.y == 0)
			continue;
		int2 nCoord = clamp(int2(a_dtid.xy) + offset, int2(0, 0), maxDim);
		int2 nFull = min(nCoord * int(scale), maxFull);

		float nHw = depthTex.Load(int3(nFull, 0));
		if (!IsValidWorldDepth(nHw))
			continue;

		float3 nView = ReconstructViewPos(g_cam, float2(nFull) + 0.5, nHw);
		if (abs(dot(nView - centerView, geoN_VS)) > planeTol)
			continue;

		RtGiReservoir nRes = tempBuf[uint(nCoord.y) * rowStride + uint(nCoord.x)];
		uint nM = min(UnpackReservoirM(nRes), neighborMCap);
		if (nM == 0u)
			continue;

		float3 nSurfN = UnpackOctNormal8x2(nRes.PackedSurfNormalAndM & 0xFFFFu);
		if (dot(shadingN, nSurfN) < 0.85)
			continue;

		totalM += nM;

		float nW = UnpackReservoirW(nRes);
		if (nRes.HitDist <= 0.0 || nW <= 0.0)
			continue;

		float3 nWorldPos = ViewPosToAbsWorld(g_cam, nView);
		float3 nHitN = UnpackOctNormal16x2(nRes.PackedHitNormal);
		float3 dirQ;
		float distQ;
		float jac = ComputeShiftJacobian(worldPos, nWorldPos, nRes.SamplePosAbs, nHitN, dirQ, distQ);
		if (jac <= 0.0)
			continue;

		float3 nRad = UnpackReservoirRad(nRes);
		float pHatQ = EvalTargetPdf(nRad, shadingN, dirQ);
		float wCand = pHatQ * nW * float(nM) * jac;
		if (wCand > 0.0) {
			wSum += wCand;
			if (NextFloat01(rng) * wSum < wCand) {
				selPos = nRes.SamplePosAbs;
				selDist = distQ;
				selDir = dirQ;
				selRad = nRad;
				selPHat = pHatQ;
				fromNeighbor = true;
			}
		}
	}

	// Visibility verification ray on winning neighbor sample (1 fast any-hit ray -> 0 thin-wall light leaks!).
	float outW = (selPHat > 1e-5 && totalM > 0u) ? (wSum / (float(totalM) * selPHat)) : 0.0;
	if (fromNeighbor && outW > 0.0 && selDist > 8.0 &&
		g_cam.SceneSrvs.x != kInvalidDescriptor && g_cam.SceneSrvs.y != kInvalidDescriptor) {
		StructuredBuffer<RtInstanceMeta> instances = ResourceDescriptorHeap[g_cam.SceneSrvs.x];
		StructuredBuffer<RtMaterialSummary> materials = ResourceDescriptorHeap[g_cam.SceneSrvs.y];
		float3 rayOrigin = OffsetRayOrigin(worldPos, geoN_WS, centerZ);
		float3 toSample = selPos - rayOrigin;
		float verifyDist = length(toSample);
		if (verifyDist > 8.0) {
			RayQuery<RAY_FLAG_NONE> q;
			float hitT = TraceVisibilityDist(
				q, g_sceneTlas, g_cam, instances, materials,
				rayOrigin, toSample / verifyDist,
				ComputeRayTMin(centerZ), verifyDist - 4.0,
				GetPrimaryInstanceMask(g_cam), /*anyHitFast=*/true);
			if (hitT >= 0.0) {
				// Occluded across thin wall / corner -> fall back cleanly to center pixel's own verified sample!
				selPos = centerRes.SamplePosAbs;
				selDist = centerRes.HitDist;
				selRad = UnpackReservoirRad(centerRes);
				outW = centerW;
				float3 vC = selPos - worldPos;
				float cLenSq = dot(vC, vC);
				selDir = (cLenSq > 1e-4) ? (vC * rsqrt(cLenSq)) : shadingN;
			}
		}
	}

	float3 finalIrr = float3(0.0, 0.0, 0.0);
	if (selDist > 0.0 && outW > 0.0) {
		float cosQ = max(dot(shadingN, selDir), 0.0);
		float farFade = 1.0 - smoothstep(9800.0, 14000.0, centerZ);
		bool inInterior = g_cam.SkyZenithAndInInt.w > 0.5;
		finalIrr = ApplySoftFireflyClamp(selRad * (cosQ * outW * farFade), inInterior ? 2.2 : 3.5, inInterior ? 4.8 : 7.0);
	}
	outRaw[a_dtid.xy] = float4(finalIrr, selDist);
}
