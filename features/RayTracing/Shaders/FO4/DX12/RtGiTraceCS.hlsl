// SPDX-License-Identifier: GPL-3.0-only
// Phase D2b SM6.6 DXR 1.1 1-spp Hardware RTGI Primary Diffuse Bounce Tracer.
// Uses deterministic O(1) 16x16x8 3D Coarse Light Grid at the bounce hit point (eliminating 8x8 tile atomic
// overflow in dense multi-light interiors & exteriors while evaluating fewer lights per hit), traces 1
// cosine-weighted hemisphere ray per active texel, and shades hits with Direct Sun + RIS Local Lights +
// Surface-Anchored Radiance Cache.

#include "RtCommon.hlsli"

struct GiTraceRootConstants
{
	uint width;
	uint height;
	uint cacheSlotsUav;     // RWStructuredBuffer<RtCacheSlot> (allocates & updates LastUsedFrame on hit)
	uint outRawUav;         // RGBA16F: rgb = linear indirect bounce radiance, a = hitDistUnits (0 on sky miss)
	uint flags;             // bit 0 = halfRes
	uint lightGridSrv;      // StructuredBuffer<RtLightGridCell> (16x16x8), or kInvalidDescriptor
	float gridOriginX;      // camera-relative grid min X (FO4 units)
	float gridOriginY;      // camera-relative grid min Y
	float gridOriginZ;      // camera-relative grid min Z
	float gridInvCellSize;  // 1.0 / cellSizeUnits (e.g. 1 / 560 = 8 m cells)
	uint pad[6];
};

ConstantBuffer<GiTraceRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);
RaytracingAccelerationStructure g_sceneTlas : register(t0, space0);

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID) {
	if (a_dtid.x >= g_rc.width || a_dtid.y >= g_rc.height)
		return;

	uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
	int2 fullPx = min(int2(a_dtid.xy * scale), max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0)));
	RWTexture2D<float4> outRaw = ResourceDescriptorHeap[g_rc.outRawUav];

	bool hasScene = (g_cam.SceneSrvs.w != kInvalidDescriptor) &&
	                (g_cam.SceneSrvs.x != kInvalidDescriptor) &&
	                (g_cam.SceneSrvs.y != kInvalidDescriptor);
	if (!hasScene) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
	float hwDepth = depthTex.Load(int3(fullPx, 0));
	if (!IsValidWorldDepth(hwDepth)) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	float3 viewPos = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, hwDepth);
	float viewZ = abs(viewPos.z);
	if (viewZ >= 14000.0) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	float3 worldPos = ViewPosToAbsWorld(g_cam, viewPos);
	float farFade = 1.0 - smoothstep(9800.0, 14000.0, viewZ);
	float3 shadingN = LoadShadingNormalWS(g_cam, fullPx);
	float3 geoN = ReconstructGeoNormalWS(g_cam, depthTex, fullPx, hwDepth, viewPos, shadingN);
	float3 rayOrigin = OffsetRayOrigin(worldPos, geoN, viewZ);
	float3 camPos = CameraWorldOrigin(g_cam);

	uint rng = InitPixelRng(a_dtid.xy, g_cam.FrameAndCounts.x, 197u);
	float2 u = float2(NextFloat01(rng), NextFloat01(rng));
	float3 rayDir = SampleCosineHemisphere(shadingN, u);
	if (dot(rayDir, geoN) < 0.02) {
		rayDir = SampleCosineHemisphere(geoN, u);
	}

	StructuredBuffer<RtInstanceMeta> instances = ResourceDescriptorHeap[g_cam.SceneSrvs.x];
	StructuredBuffer<RtMaterialSummary> materials = ResourceDescriptorHeap[g_cam.SceneSrvs.y];
	RWStructuredBuffer<RtCacheSlot> cacheSlots = ResourceDescriptorHeap[g_rc.cacheSlotsUav];

	uint primaryMask = GetPrimaryInstanceMask(g_cam);
	uint shadowMask = GetShadowInstanceMask(g_cam);
	float maxDist = max(g_cam.SkyHorizonAndGiDist.w, 2800.0);

	// ONE RayQuery local reused for primary bounce + shadow + cache visibility!
	RayQuery<RAY_FLAG_NONE> q;
	RtHitSurface h;
	float tMin = ComputeRayTMin(viewZ);
	TraceSurface(q, g_sceneTlas, g_cam, instances, materials, rayOrigin, rayDir, tMin, maxDist, primaryMask, h);

	if (!h.hit) {
		// Primary sky miss excluded from E_bounce -> strictly orthogonal to Skylighting x SkyIBL!
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	float3 hitAlbedo = min(h.albedo, 0.80);
	float3 radiance = h.emissive;
	float3 hOrigin = h.worldPos + h.worldNormal * 2.0;

	// 1. Direct Sun bounce (cloud-deck attenuated via EffectiveSunColor; supports ShowSky interiors!)
	// Phase FL2-3: Foliage secondary hits use Beer-Lambert porous canopy visibility + backlit leaf transmission
	// + short-range thin-leaf diffuse sky transmittance so dense tree crowns and bushes bounce lush green sunlight!
	if (HasActiveSunBeam(g_cam)) {
		float3 sunDir = normalize(g_cam.SunDirAndTanRadius.xyz);
		float3 sunCol = EffectiveSunColor(g_cam);
		float ndl = dot(h.worldNormal, sunDir);
		if (h.isFoliage) {
			float3 leafSunOrigin = h.worldPos + ((ndl >= 0.0) ? h.worldNormal : -h.worldNormal) * 2.0 + sunDir * 2.0;
			float leafHitT = -1.0;
			float leafVis = TraceFoliageSunVisibility(q, g_sceneTlas, g_cam, instances, materials,
				leafSunOrigin, sunDir, 1.0, min(g_cam.SunColorAndMaxDist.w, 60000.0), shadowMask, leafHitT);
			if (leafVis > 0.0) {
				float3 leafSunTerm = (ndl >= 0.0) ?
				                         (ndl * 1.0).xxx :
				                         ((-ndl) * 0.55) * float3(1.12, 1.08, 0.68);
				radiance += hitAlbedo * sunCol * (leafVis * leafSunTerm);
			}
		} else if (ndl > 0.005) {
			float shT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
				hOrigin, sunDir, 1.0, min(g_cam.SunColorAndMaxDist.w, 60000.0), shadowMask, true);
			if (shT < 0.0) {
				radiance += hitAlbedo * sunCol * ndl;
			}
		}
	}
	if (h.isFoliage && h.t < 420.0) {
		// Thin translucent leaf cards transmit ~18% of diffuse sky radiance into dense canopies (0 in closed interiors).
		radiance += hitAlbedo * EvaluateSkyMissRadiance(g_cam, rayDir) * 0.18;
	}

	// 2. RIS 1-light local light importance sampling via deterministic O(1) 16x16x8 3D Light Grid at hit point
	//    (graceful full-list fallback on cell overflow or out-of-grid hits).
	uint lightCount = min(g_cam.FrameAndCounts.y, 512u);
	if (lightCount > 0u && g_cam.ExtraSrvs.y != kInvalidDescriptor && g_cam.ExtraSrvs.z != kInvalidDescriptor) {
		StructuredBuffer<RtWorldLight> lights = ResourceDescriptorHeap[g_cam.ExtraSrvs.y];
		StructuredBuffer<RtWorldCone> cones = ResourceDescriptorHeap[g_cam.ExtraSrvs.z];
		float3 hitCamRel = h.worldPos - g_cam.PosAdjust.xyz;
		uint selectedIdx = 0xFFFFFFFFu;
		float weightSum = 0.0;
		float selectedWeight = 0.0;
		float3 selectedPos = 0.0;
		float3 selectedColor = 0.0;
		float selectedAtt = 0.0;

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
						float w = Luminance(lCol) * att;
						if (w <= 1e-4)
							continue;
						weightSum += w;
						if (NextFloat01(rng) * weightSum < w) {
							selectedIdx = li;
							selectedWeight = w;
							selectedPos = lp;
							selectedColor = lCol;
							selectedAtt = att;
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
				float w = Luminance(lCol) * att;
				if (w <= 1e-4)
					continue;
				weightSum += w;
				if (NextFloat01(rng) * weightSum < w) {
					selectedIdx = li;
					selectedWeight = w;
					selectedPos = lp;
					selectedColor = lCol;
					selectedAtt = att;
				}
			}
		}

		if (selectedIdx != 0xFFFFFFFFu && selectedWeight > 1e-5) {
			float3 toL = selectedPos - hOrigin;
			float d = length(toL);
			bool lit = true;
			// Skip secondary shadow ray for negligible dim bounce contributions (< 0.03 linear); 36 u (0.51 m) fixture clearance!
			if (d > 38.0 && selectedWeight > 0.03) {
				float shT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
					hOrigin, toL / d, 1.0, d - 36.0, shadowMask, true);
				lit = (shT < 0.0);
			}
			if (lit) {
				float risCap = (g_cam.SkyZenithAndInInt.w > 0.5) ? 2.5 : 4.0;
				float risScale = min(weightSum / selectedWeight, risCap);
				radiance += hitAlbedo * selectedColor * (selectedAtt * risScale);
			}
		}
	}

	// 3. Multi-bounce (~16 bounces + secondary sky illumination at hit) via Surface-Anchored Spatial Hash Cache
	float3 multiBounce = LookupRadianceCache(q, g_sceneTlas, g_cam, instances, materials, cacheSlots,
		h.worldPos, h.worldNormal, camPos, rng, /*allowAllocate=*/true);
	radiance += hitAlbedo * multiBounce;

	bool inInterior = g_cam.SkyZenithAndInInt.w > 0.5;
	outRaw[a_dtid.xy] = float4(ApplySoftFireflyClamp(radiance * farFade, inInterior ? 2.2 : 3.5, inInterior ? 4.8 : 7.0), h.t);
}
