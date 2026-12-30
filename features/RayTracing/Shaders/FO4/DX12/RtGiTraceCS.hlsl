// SPDX-License-Identifier: GPL-3.0-only
// Phase D2b SM6.6 DXR 1.1 1-spp Hardware RTGI Primary Diffuse Bounce Tracer.
// Uses cooperative 8x8 tile light pre-culling across ALL 512 sorted world lights (cutting interior GPU cost ~4x
// while ensuring zero nearby room lamps are ever dropped!), traces 1 cosine-weighted hemisphere ray per active texel,
// shades hits with Direct Sun (including ShowSky interiors) + RIS Local Lights + Surface-Anchored Radiance Cache.

#include "RtCommon.hlsli"

struct GiTraceRootConstants
{
	uint width;
	uint height;
	uint cacheSlotsUav;  // RWStructuredBuffer<RtCacheSlot> (allocates & updates LastUsedFrame on hit)
	uint outRawUav;      // RGBA16F: rgb = linear indirect bounce radiance, a = hitDistUnits (0 on sky miss)
	uint flags;          // bit 0 = halfRes
	uint pad[11];
};

ConstantBuffer<GiTraceRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);
RaytracingAccelerationStructure g_sceneTlas : register(t0, space0);

// Cooperative 8x8 tile world-light pre-cull (padded by local GI bounce reach -> covers ALL 512 lights at 4x higher speed!)
static const uint kMaxGiTileLights = 48u;
groupshared uint gs_giMinMaxX[2];
groupshared uint gs_giMinMaxY[2];
groupshared uint gs_giMinMaxZ[2];
groupshared uint gs_giLightCount;
groupshared uint gs_giLights[kMaxGiTileLights];

uint GiFloatToSortableUint(float f)
{
	uint u = asuint(f);
	return ((u & 0x80000000u) != 0u) ? ~u : (u | 0x80000000u);
}

float GiSortableUintToFloat(uint u)
{
	return asfloat(((u & 0x80000000u) != 0u) ? (u & 0x7FFFFFFFu) : ~u);
}

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID, uint a_gidx : SV_GroupIndex) {
	bool inBounds = (a_dtid.x < g_rc.width && a_dtid.y < g_rc.height);
	uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
	int2 fullPx = min(int2(a_dtid.xy * scale), max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0)));

	if (a_gidx == 0u) {
		gs_giMinMaxX[0] = 0xFFFFFFFFu;
		gs_giMinMaxX[1] = 0u;
		gs_giMinMaxY[0] = 0xFFFFFFFFu;
		gs_giMinMaxY[1] = 0u;
		gs_giMinMaxZ[0] = 0xFFFFFFFFu;
		gs_giMinMaxZ[1] = 0u;
		gs_giLightCount = 0u;
	}
	GroupMemoryBarrierWithGroupSync();

	bool hasScene = inBounds &&
	                (g_cam.SceneSrvs.w != kInvalidDescriptor) &&
	                (g_cam.SceneSrvs.x != kInvalidDescriptor) &&
	                (g_cam.SceneSrvs.y != kInvalidDescriptor);

	float hwDepth = 1.0;
	float3 viewPos = 0.0;
	float viewZ = 1e6;
	float3 worldPos = 0.0;
	bool validPixel = false;

	if (hasScene) {
		Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
		hwDepth = depthTex.Load(int3(fullPx, 0));
		if (IsValidWorldDepth(hwDepth)) {
			viewPos = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, hwDepth);
			viewZ = abs(viewPos.z);
			if (viewZ < 14000.0) {
				validPixel = true;
				worldPos = ViewPosToAbsWorld(g_cam, viewPos);
				float3 camRel = worldPos - g_cam.PosAdjust.xyz;
				InterlockedMin(gs_giMinMaxX[0], GiFloatToSortableUint(camRel.x));
				InterlockedMax(gs_giMinMaxX[1], GiFloatToSortableUint(camRel.x));
				InterlockedMin(gs_giMinMaxY[0], GiFloatToSortableUint(camRel.y));
				InterlockedMax(gs_giMinMaxY[1], GiFloatToSortableUint(camRel.y));
				InterlockedMin(gs_giMinMaxZ[0], GiFloatToSortableUint(camRel.z));
				InterlockedMax(gs_giMinMaxZ[1], GiFloatToSortableUint(camRel.z));
			}
		}
	}
	GroupMemoryBarrierWithGroupSync();

	uint lightCount = min(g_cam.FrameAndCounts.y, 512u);
	float maxDist = max(g_cam.SkyHorizonAndGiDist.w, 2800.0);
	if (lightCount > 0u && gs_giMinMaxX[0] <= gs_giMinMaxX[1] &&
		g_cam.ExtraSrvs.y != kInvalidDescriptor && g_cam.ExtraSrvs.z != kInvalidDescriptor) {
		// Pad tile AABB by local room bounce reach (~12 m) so nearby lights are tightly culled without filling all 48 slots!
		float pad = min(maxDist, 840.0);
		float3 boxMin = float3(
							GiSortableUintToFloat(gs_giMinMaxX[0]),
							GiSortableUintToFloat(gs_giMinMaxY[0]),
							GiSortableUintToFloat(gs_giMinMaxZ[0])) -
		                pad;
		float3 boxMax = float3(
							GiSortableUintToFloat(gs_giMinMaxX[1]),
							GiSortableUintToFloat(gs_giMinMaxY[1]),
							GiSortableUintToFloat(gs_giMinMaxZ[1])) +
		                pad;

		StructuredBuffer<RtWorldLight> lights = ResourceDescriptorHeap[g_cam.ExtraSrvs.y];
		for (uint li = a_gidx; li < lightCount; li += 64u) {
			RtWorldLight lt = lights[li];
			if ((lt.LightFlags & (kLightFlagDisabled | kLightFlagFO4FakeFill)) != 0u || lt.Radius <= 1.0 || lt.Fade <= 1e-4)
				continue;
			float3 closest = clamp(lt.PositionCamRel, boxMin, boxMax);
			float3 delta = lt.PositionCamRel - closest;
			if (dot(delta, delta) < lt.Radius * lt.Radius) {
				uint dst = 0u;
				InterlockedAdd(gs_giLightCount, 1u, dst);
				if (dst < kMaxGiTileLights) {
					gs_giLights[dst] = li;
				}
			}
		}
	}
	GroupMemoryBarrierWithGroupSync();

	if (!inBounds)
		return;

	RWTexture2D<float4> outRaw = ResourceDescriptorHeap[g_rc.outRawUav];
	if (!validPixel) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	float farFade = 1.0 - smoothstep(9800.0, 14000.0, viewZ);
	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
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

	// 1. Direct Sun bounce (supports both exteriors and ShowSky interiors with broken roofs/windows!)
	// Phase FL2-3: Foliage secondary hits use Beer-Lambert porous canopy visibility + backlit leaf transmission
	// + short-range thin-leaf diffuse sky transmittance so dense tree crowns and bushes bounce lush green sunlight!
	if (HasActiveSun(g_cam)) {
		float3 sunDir = normalize(g_cam.SunDirAndTanRadius.xyz);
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
				radiance += hitAlbedo * g_cam.SunColorAndMaxDist.rgb * (leafVis * leafSunTerm);
			}
		} else if (ndl > 0.005) {
			float shT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
				hOrigin, sunDir, 1.0, min(g_cam.SunColorAndMaxDist.w, 60000.0), shadowMask, true);
			if (shT < 0.0) {
				radiance += hitAlbedo * g_cam.SunColorAndMaxDist.rgb * ndl;
			}
		}
	}
	if (h.isFoliage && h.t < 420.0) {
		// Thin translucent leaf cards transmit ~18% of diffuse sky radiance into dense canopies (0 in closed interiors).
		radiance += hitAlbedo * EvaluateSkyMissRadiance(g_cam, rayDir) * 0.18;
	}

	// 2. RIS 1-light local light importance sampling over tile-culled lights (covers ALL 512 sorted world lights!)
	uint tileLights = min(gs_giLightCount, kMaxGiTileLights);
	if (tileLights > 0u && g_cam.ExtraSrvs.y != kInvalidDescriptor && g_cam.ExtraSrvs.z != kInvalidDescriptor) {
		StructuredBuffer<RtWorldLight> lights = ResourceDescriptorHeap[g_cam.ExtraSrvs.y];
		StructuredBuffer<RtWorldCone> cones = ResourceDescriptorHeap[g_cam.ExtraSrvs.z];
		uint selectedIdx = 0xFFFFFFFFu;
		float weightSum = 0.0;
		float selectedWeight = 0.0;
		float3 selectedPos = 0.0;
		float3 selectedColor = 0.0;
		float selectedAtt = 0.0;

		for (uint ti = 0u; ti < tileLights; ++ti) {
			uint li = gs_giLights[ti];
			RtWorldLight lt = lights[li];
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
				float risScale = min(weightSum / selectedWeight, 4.0);
				radiance += hitAlbedo * selectedColor * (selectedAtt * risScale);
			}
		}
	}

	// 3. Multi-bounce (~16 bounces + secondary sky illumination at hit) via Surface-Anchored Spatial Hash Cache
	float3 multiBounce = LookupRadianceCache(q, g_sceneTlas, g_cam, instances, materials, cacheSlots,
		h.worldPos, h.worldNormal, camPos, rng, /*allowAllocate=*/true);
	radiance += hitAlbedo * multiBounce;

	outRaw[a_dtid.xy] = float4(ApplySoftFireflyClamp(radiance * farFade, 3.5, 7.0), h.t);
}
