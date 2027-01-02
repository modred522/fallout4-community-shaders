// SPDX-License-Identifier: GPL-3.0-only
// Phase D2c SM6.6 DXR 1.1 Hybrid 1-spp GGX VNDF Specular Hardware RT Reflections.
// Traces 1 GGX-VNDF specular ray against the 5-layer TLAS, augmented with:
//   - Near-field screen-space trace against CanonDepth strictly in front of TLAS hit h.t to catch
//     foreground non-TLAS objects (clutter, bottles, weapons, props) cleanly from PrevSceneColor.
//   - On-screen TLAS hits (verified against PrevCanonDepth): sample crisp textured HDR PrevSceneColor directly.
//   - Off-screen / behind-camera / occluded hits: shade deterministically with Direct Sun +
//     O(1) 16x16x8 3D Coarse Light Grid (eliminating 8x8 tile atomic overflow) + physical metallic diffuse
//     attenuation + Surface-Anchored Radiance Cache + sky-visibility-gated ambient fallback!
//   - Sky misses: output conf = 0 so DFComposite seamlessly reveals DynamicCubemaps (volumetric clouds + sky).

#include "RtCommon.hlsli"

struct ReflectionsRootConstants
{
	uint width;
	uint height;
	uint cacheSlotsUav;     // RWStructuredBuffer<RtCacheSlot>
	uint outRawUav;         // RGBA16F: rgb = premultiplied HDR (rad * conf), a = conf [0..1]
	uint outHitDataUav;     // RG16F: x = hitDistMeters, y = effectiveRoughness
	uint flags;             // bit 0 = halfRes
	float maxRoughness;     // default 0.55
	float maxDistUnits;     // default 28000 (400 m)
	uint lightGridSrv;      // StructuredBuffer<RtLightGridCell> (16x16x8), or kInvalidDescriptor
	float gridOriginX;      // camera-relative grid min X (FO4 units)
	float gridOriginY;      // camera-relative grid min Y
	float gridOriginZ;      // camera-relative grid min Z
	float gridInvCellSize;  // 1.0 / cellSizeUnits (e.g. 1 / 560 = 8 m cells)
	float blendWeight;      // Smooth VRAM Guard L2 fade weight [0..1]
	uint pad[2];
};

ConstantBuffer<ReflectionsRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);
RaytracingAccelerationStructure g_sceneTlas : register(t0, space0);

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID) {
	if (a_dtid.x >= g_rc.width || a_dtid.y >= g_rc.height)
		return;

	uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
	int2 fullPx = min(int2(a_dtid.xy * scale), max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0)));

	RWTexture2D<float4> outRaw = ResourceDescriptorHeap[g_rc.outRawUav];
	RWTexture2D<float2> outHit = ResourceDescriptorHeap[g_rc.outHitDataUav];

	bool hasScene = (g_cam.SceneSrvs.w != kInvalidDescriptor) &&
	                (g_cam.SceneSrvs.x != kInvalidDescriptor) &&
	                (g_cam.SceneSrvs.y != kInvalidDescriptor);

	float hwDepth = 1.0;
	float roughness = 1.0;
	float metallic = 0.0;
	float wetPuddle = 0.0;
	float maxRough = clamp(g_rc.maxRoughness, 0.15, 0.85);

	if (!hasScene) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		outHit[a_dtid.xy] = float2(0.0, roughness);
		return;
	}

	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
	hwDepth = depthTex.Load(int3(fullPx, 0));
	if (!IsValidWorldDepth(hwDepth) ||
		!LoadSurfaceReflectionMaterial(g_cam, fullPx, roughness, metallic, wetPuddle) ||
		!(roughness < maxRough || wetPuddle > 0.02)) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		outHit[a_dtid.xy] = float2(0.0, roughness);
		return;
	}

	float3 viewPos = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, hwDepth);
	float3 worldPos = ViewPosToAbsWorld(g_cam, viewPos);
	float3 shadingN = LoadShadingNormalWS(g_cam, fullPx);
	float3 geoN = ReconstructGeoNormalWS(g_cam, depthTex, fullPx, hwDepth, viewPos, shadingN);
	float3 camPos = CameraWorldOrigin(g_cam);
	float3 toCam = camPos - worldPos;
	float toCamLenSq = dot(toCam, toCam);
	float3 V = (toCamLenSq > 1e-8) ? (toCam * rsqrt(toCamLenSq)) : float3(0.0, 0.0, 1.0);

	uint rng = InitPixelRng(a_dtid.xy, g_cam.FrameAndCounts.x, 311u);
	float2 u = float2(NextFloat01(rng) * 0.85, NextFloat01(rng));
	float3 rayDir = (roughness < 0.06) ? reflect(-V, shadingN) : SampleGgxVndf(V, shadingN, roughness, u);
	if (dot(rayDir, geoN) < 0.01) {
		rayDir = reflect(-V, geoN);
	}
	if (dot(rayDir, geoN) < 0.0) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		outHit[a_dtid.xy] = float2(0.0, roughness);
		return;
	}

	float3 rayOrigin = OffsetRayOrigin(worldPos, geoN, abs(viewPos.z));
	StructuredBuffer<RtInstanceMeta> instances = ResourceDescriptorHeap[g_cam.SceneSrvs.x];
	StructuredBuffer<RtMaterialSummary> materials = ResourceDescriptorHeap[g_cam.SceneSrvs.y];
	RWStructuredBuffer<RtCacheSlot> cacheSlots = ResourceDescriptorHeap[g_rc.cacheSlotsUav];

	uint primaryMask = GetPrimaryInstanceMask(g_cam);
	uint shadowMask = GetShadowInstanceMask(g_cam);
	float maxDist = max(g_rc.maxDistUnits, 7000.0);
	float tMin = ComputeRayTMin(abs(viewPos.z));

	float3 radiance = 0.0;
	bool usedScreenColor = false;
	bool hasPrevColor = ((g_cam.FrameAndCounts.w & 1024u) != 0u) &&
	                    (g_cam.ExtraSrvs2.y != kInvalidDescriptor) &&
	                    (g_cam.ExtraSrvs.w != kInvalidDescriptor) &&
	                    (g_cam.ExtraSrvs2.z > 0u) && (g_cam.ExtraSrvs2.w > 0u);

	RtHitSurface h = (RtHitSurface)0;

	// DXR 2.0 REVERSED HYBRID TRACE: Roughness-graded screen-space depth march FIRST!
	// Mirror/puddle surfaces (<0.18) get full 12-step march + 3 binary steps; glossy [0.18..0.38) uses lean 8 steps;
	// rough (>=0.38) or distant (>85 m) surfaces skip SS pre-march and go straight to DXR TLAS (avoids wasted double-trace!).
	float ssStartT = max(tMin, 1.5);
	float ssMaxT = min(maxDist, 1400.0);
	if (hasPrevColor && ssMaxT > ssStartT + 2.0 && abs(viewPos.z) < 6000.0 && roughness < 0.38 && dot(rayDir, geoN) > 0.04) {
		float3 origVS = AbsWorldToViewPos(g_cam, rayOrigin);
		float3 dirVS = WorldDirToView(g_cam, rayDir);
		int2 curMax = max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0));
		float jitter = NextFloat01(rng);
		float prevT = ssStartT;
		float prevDiff = -1.0;
		bool ssHit = false;
		float ssHitT = 0.0;
		uint ssSteps = (roughness < 0.18) ? 12u : 8u;
		float invSsSteps = rcp(float(ssSteps));

		[loop] for (uint si = 0u; si < ssSteps; ++si)
		{
			float f = (float(si) + jitter) * invSsSteps;
			float t = lerp(ssStartT, ssMaxT, f * f);
			float3 pVS = origVS + dirVS * t;
			float2 uvCur;
			if (!ProjectViewPosToCurrUV(g_cam, pVS, uvCur))
				break;
			int2 pxCur = clamp(int2(uvCur * float2(g_cam.RenderAndPrevDims.xy)), int2(0, 0), curMax);
			if (abs(pxCur.x - fullPx.x) + abs(pxCur.y - fullPx.y) < 3) {
				prevT = t;
				continue;
			}
			float surfHw = depthTex.Load(int3(pxCur, 0));
			if (!IsValidWorldDepth(surfHw)) {
				prevDiff = -1.0;
				prevT = t;
				continue;
			}
			float surfZ = HwDepthToViewZ(g_cam, surfHw);
			float diff = pVS.z - surfZ;
			float thick = clamp(surfZ * 0.06, 6.0, 28.0);
			if (diff > 0.0 && diff < thick && prevDiff <= 1.5) {
				float lo = prevT;
				float hi = t;
				[unroll] for (uint bi = 0u; bi < 3u; ++bi)
				{
					float mid = 0.5 * (lo + hi);
					float3 mVS = origVS + dirVS * mid;
					float2 mUV;
					if (ProjectViewPosToCurrUV(g_cam, mVS, mUV)) {
						int2 mPx = clamp(int2(mUV * float2(g_cam.RenderAndPrevDims.xy)), int2(0, 0), curMax);
						float mHw = depthTex.Load(int3(mPx, 0));
						float mDiff = IsValidWorldDepth(mHw) ? (mVS.z - HwDepthToViewZ(g_cam, mHw)) : -1.0;
						if (mDiff > 0.0)
							hi = mid;
						else
							lo = mid;
					}
				}
				ssHitT = hi;
				ssHit = true;
				break;
			}
			prevDiff = diff;
			prevT = t;
		}

		if (ssHit) {
			float3 ssWorldPos = rayOrigin + rayDir * ssHitT;
			float ssPrevHw = 0.0;
			float2 ssPrevUV = ProjectWorldToPrevUV(g_cam, ssWorldPos, ssPrevHw);
			if (all(ssPrevUV >= 0.005) && all(ssPrevUV <= 0.995) && IsValidWorldDepth(ssPrevHw)) {
				Texture2D<float> prevDepthTex = ResourceDescriptorHeap[g_cam.ExtraSrvs.w];
				int2 prevMax = max(int2(g_cam.RenderAndPrevDims.zw) - 1, int2(0, 0));
				int2 prevFull = clamp(int2(ssPrevUV * float2(g_cam.RenderAndPrevDims.zw)), int2(0, 0), prevMax);
				float prevSurfHw = prevDepthTex.Load(int3(prevFull, 0));
				if (IsValidWorldDepth(prevSurfHw)) {
					float ssPrevZ = HwDepthToViewZ(g_cam, ssPrevHw);
					float prevSurfZ = HwDepthToViewZ(g_cam, prevSurfHw);
					if (abs(ssPrevZ - prevSurfZ) <= max(ssPrevZ * 0.06, 12.0)) {
						Texture2D<float4> prevColorTex = ResourceDescriptorHeap[g_cam.ExtraSrvs2.y];
						uint2 colAlloc;
						prevColorTex.GetDimensions(colAlloc.x, colAlloc.y);
						float2 colUV = PrevSceneColorUV(ssPrevUV, g_cam.ExtraSrvs2.zw, colAlloc);
						SamplerState samp = SamplerDescriptorHeap[kLinearClampSampler];
						radiance = SanitizeHdr(prevColorTex.SampleLevel(samp, colUV, 0.0).rgb);
						h.hit = true;
						h.t = ssHitT;
						usedScreenColor = true;
					}
				}
			}
		}
	}

	// ONE RayQuery local used ONLY on screen-space miss / rough surface / off-screen DXR fallback!
	RayQuery<RAY_FLAG_NONE> q;
	if (!usedScreenColor) {
		TraceSurface(q, g_sceneTlas, g_cam, instances, materials, rayOrigin, rayDir, tMin, maxDist, primaryMask, h);
	}

	if (!h.hit) {
		// Sky miss -> conf = 0.0 so DFComposite smoothly shows full-res DynamicCubemaps (volumetric clouds + sky)!
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		outHit[a_dtid.xy] = float2(maxDist * (1.0 / kUnitsPerMeter), roughness);
		return;
	}

	// HYBRID PATH (for distant >20 m DXR hits still on screen): sample crisp textured HDR PrevSceneColor!
	if (!usedScreenColor && !h.backFaceOccluded && hasPrevColor) {
		float hitPrevHw = 0.0;
		float2 hitPrevUV = ProjectWorldToPrevUV(g_cam, h.worldPos, hitPrevHw);
		if (all(hitPrevUV >= 0.005) && all(hitPrevUV <= 0.995) && IsValidWorldDepth(hitPrevHw)) {
			Texture2D<float> prevDepthTex = ResourceDescriptorHeap[g_cam.ExtraSrvs.w];
			int2 prevMax = max(int2(g_cam.RenderAndPrevDims.zw) - 1, int2(0, 0));
			int2 prevFull = clamp(int2(hitPrevUV * float2(g_cam.RenderAndPrevDims.zw)), int2(0, 0), prevMax);
			float prevSurfHw = prevDepthTex.Load(int3(prevFull, 0));
			if (IsValidWorldDepth(prevSurfHw)) {
				float hitPrevZ = HwDepthToViewZ(g_cam, hitPrevHw);
				float prevSurfZ = HwDepthToViewZ(g_cam, prevSurfHw);
				if (abs(hitPrevZ - prevSurfZ) <= max(hitPrevZ * 0.05, 16.0)) {
					Texture2D<float4> prevColorTex = ResourceDescriptorHeap[g_cam.ExtraSrvs2.y];
					uint2 colAlloc;
					prevColorTex.GetDimensions(colAlloc.x, colAlloc.y);
					float2 colUV = PrevSceneColorUV(hitPrevUV, g_cam.ExtraSrvs2.zw, colAlloc);
					SamplerState samp = SamplerDescriptorHeap[kLinearClampSampler];
					radiance = SanitizeHdr(prevColorTex.SampleLevel(samp, colUV, 0.0).rgb);
					usedScreenColor = true;
				}
			}
		}
	}

	if (!usedScreenColor && !h.backFaceOccluded) {
		// Physically attenuate Lambertian direct diffuse on conductors (metallic surfaces reflect environment
		// rather than scattering 100% diffuse light -> matches PrevSceneColor brightness cleanly on disocclusions!).
		float3 hitAlbedo = min(h.albedo, 0.85);
		float3 hitDiffuse = hitAlbedo * (1.0 - saturate(h.metallic) * 0.85);
		float3 hitIndirect = hitAlbedo * lerp(1.0, 0.55, saturate(h.metallic));
		radiance = h.emissive;
		float3 hOrigin = h.worldPos + h.worldNormal * 2.0;

		// 1. Direct Sun on off-screen reflected surface (cloud-deck attenuated so storm puddles never reflect golden sunlit trees!)
		if (HasActiveSunBeam(g_cam)) {
			float3 sunDir = normalize(g_cam.SunDirAndTanRadius.xyz);
			float3 sunCol = EffectiveSunColor(g_cam);
			float ndl = dot(h.worldNormal, sunDir);
			if (ndl > 0.005) {
				float shT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
					hOrigin, sunDir, 1.0, min(g_cam.SunColorAndMaxDist.w, 60000.0), shadowMask, true);
				if (shT < 0.0) {
					radiance += hitDiffuse * sunCol * ndl;
				}
			}
		}

		// 2. Top Local Light on off-screen reflected surface via deterministic O(1) 16x16x8 3D Light Grid
		//    (eliminates 8x8 tile atomic overflow & evaluates lights at the true reflection hit position!).
		uint lightCount = min(g_cam.FrameAndCounts.y, 512u);
		if (lightCount > 0u && g_cam.ExtraSrvs.y != kInvalidDescriptor && g_cam.ExtraSrvs.z != kInvalidDescriptor) {
			StructuredBuffer<RtWorldLight> lights = ResourceDescriptorHeap[g_cam.ExtraSrvs.y];
			StructuredBuffer<RtWorldCone> cones = ResourceDescriptorHeap[g_cam.ExtraSrvs.z];
			float3 hitCamRel = h.worldPos - g_cam.PosAdjust.xyz;
			uint bestI = 0xFFFFFFFFu;
			float bestScore = 0.0;
			float3 bestPos = 0.0;
			float3 bestCol = 0.0;
			float bestAtt = 0.0;

			bool usedGrid = false;
			if (g_rc.lightGridSrv != kInvalidDescriptor && g_rc.gridInvCellSize > 0.0) {
				float3 gridOrigin = float3(g_rc.gridOriginX, g_rc.gridOriginY, g_rc.gridOriginZ);
				int3 gc = int3(floor((hitCamRel - gridOrigin) * g_rc.gridInvCellSize));
				if (gc.x >= 0 && gc.x < int(kLightGridDimX) &&
					gc.y >= 0 && gc.y < int(kLightGridDimY) &&
					gc.z >= 0 && gc.z < int(kLightGridDimZ)) {
					StructuredBuffer<RtLightGridCell> lightGrid = ResourceDescriptorHeap[g_rc.lightGridSrv];
					uint cellIdx = (uint(gc.z) * kLightGridDimY + uint(gc.y)) * kLightGridDimX + uint(gc.x);
					RtLightGridCell cell = lightGrid[cellIdx];
					if ((cell.CountAndFlags & 0x10000u) == 0u) {
						usedGrid = true;
						uint cnt = min(cell.CountAndFlags & 0xFFFFu, kLightGridMaxPerCell);
						for (uint ci = 0u; ci < cnt; ++ci) {
							uint li = UnpackLightGridIndex(cell, ci);
							RtWorldLight lt = lights[li];
							float3 dVec = lt.PositionCamRel - hitCamRel;
							if (dot(dVec, dVec) >= lt.Radius * lt.Radius)
								continue;
							float3 lp;
							float ld;
							float att = EvaluateWorldLightContribution(g_cam, lt, cones[li], h.worldPos, h.worldNormal, lp, ld);
							if (att <= 1e-4)
								continue;
							float3 lCol = DecodeWorldLightColor(lt);
							float sc = Luminance(lCol) * att;
							if (sc > bestScore) {
								bestScore = sc;
								bestI = li;
								bestPos = lp;
								bestCol = lCol;
								bestAtt = att;
							}
						}
					}
				}
			}

			if (!usedGrid) {
				for (uint li = 0u; li < lightCount; ++li) {
					RtWorldLight lt = lights[li];
					if ((lt.LightFlags & (kLightFlagDisabled | kLightFlagFO4FakeFill)) != 0u || lt.Radius <= 1.0 || lt.Fade <= 1e-4)
						continue;
					float3 dVec = lt.PositionCamRel - hitCamRel;
					if (dot(dVec, dVec) >= lt.Radius * lt.Radius)
						continue;
					float3 lp;
					float ld;
					float att = EvaluateWorldLightContribution(g_cam, lt, cones[li], h.worldPos, h.worldNormal, lp, ld);
					if (att <= 1e-4)
						continue;
					float3 lCol = DecodeWorldLightColor(lt);
					float sc = Luminance(lCol) * att;
					if (sc > bestScore) {
						bestScore = sc;
						bestI = li;
						bestPos = lp;
						bestCol = lCol;
						bestAtt = att;
					}
				}
			}

			if (bestI != 0xFFFFFFFFu && bestScore > 1e-4) {
				float3 toL = bestPos - hOrigin;
				float d = length(toL);
				bool lit = true;
				if (d > 38.0) {
					float shT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
						hOrigin, toL / d, 1.0, d - 36.0, shadowMask, true);
					lit = (shT < 0.0);
				}
				if (lit) {
					radiance += hitDiffuse * bestCol * bestAtt;
				}
			}
		}

		// 3. Multi-bounce / Ambient at off-screen hit (Radiance Cache -> sky-visibility-gated fallback)
		//    Allocates nearby reflected surfaces (< 40 m) so enclosed rooms converge in 1-2 frames, and
		//    gates SkyIBL fallback on cache miss with a fast sky-visibility check to prevent indoor cyan sky leaks.
		float3 multiBounce = LookupRadianceCache(q, g_sceneTlas, g_cam, instances, materials, cacheSlots,
			h.worldPos, h.worldNormal, camPos, rng, /*allowAllocate=*/(h.t < 2800.0));
		float3 hitAmbient = multiBounce;
		if (dot(multiBounce, float3(1.0, 1.0, 1.0)) <= 1e-4) {
			float3 skyRad = EvaluateSkyMissRadiance(g_cam, h.worldNormal);
			if (dot(skyRad, float3(1.0, 1.0, 1.0)) > 1e-4) {
				float3 skyDir = normalize(h.worldNormal * 0.45 + float3(0.0, 0.0, 1.0));
				float skyHit = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
					hOrigin, skyDir, 1.0, 2100.0, shadowMask, true);
				hitAmbient = (skyHit < 0.0) ? (skyRad * 0.55) : (EvaluateDalcLinear(g_cam, h.worldNormal) * 0.16);
			} else {
				hitAmbient = EvaluateDalcLinear(g_cam, h.worldNormal) * 0.16;
			}
		}
		radiance += hitIndirect * hitAmbient;
	}

	// Smooth roughness fadeout over [maxRough * 0.72 .. maxRough] + distance fade at far end of trace range.
	float roughFade = 1.0 - smoothstep(maxRough * 0.72, maxRough, roughness);
	if (wetPuddle > 0.05) {
		roughFade = max(roughFade, smoothstep(0.05, 0.35, wetPuddle));
	}
	float distFade = 1.0 - smoothstep(maxDist * 0.80, maxDist, h.t);
	float conf = saturate(roughFade * distFade) * saturate(g_rc.blendWeight);
	float3 cleanRad = ApplySoftFireflyClamp(radiance, 6.0, 12.0);

	outRaw[a_dtid.xy] = float4(cleanRad * conf, conf);
	outHit[a_dtid.xy] = float2(h.t * (1.0 / kUnitsPerMeter), roughness);
}
