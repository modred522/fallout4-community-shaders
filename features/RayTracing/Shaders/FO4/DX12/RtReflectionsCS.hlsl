// SPDX-License-Identifier: GPL-3.0-only
// Phase D2c SM6.6 DXR 1.1 Hybrid 1-spp GGX VNDF Specular Hardware RT Reflections.
// Traces 1 GGX-VNDF specular ray against the 5-layer TLAS:
//   - On-screen hits (verified against PrevCanonDepth): sample crisp textured HDR PrevSceneColor directly
//     (bricks, windows, neon, decals, fire -> 2x faster + sharp textured detail!).
//   - Off-screen / behind-camera / occluded hits: seamlessly shade with Direct Sun + Tile-Culled Local Lights +
//     Surface-Anchored Radiance Cache + physical SkyIBL!
//   - Sky misses: output conf = 0 so DFComposite seamlessly reveals DynamicCubemaps (volumetric clouds + sky).

#include "RtCommon.hlsli"

struct ReflectionsRootConstants
{
	uint width;
	uint height;
	uint cacheSlotsUav;  // RWStructuredBuffer<RtCacheSlot> (read-only lookup, no allocation pressure)
	uint outRawUav;      // RGBA16F: rgb = premultiplied HDR (rad * conf), a = conf [0..1]
	uint outHitDataUav;  // RG16F: x = hitDistMeters, y = effectiveRoughness
	uint flags;          // bit 0 = halfRes
	float maxRoughness;  // default 0.55
	float maxDistUnits;  // default 28000 (400 m)
	uint pad[8];
};

ConstantBuffer<ReflectionsRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);
RaytracingAccelerationStructure g_sceneTlas : register(t0, space0);

// Cooperative 8x8 tile world-light pre-cull for off-screen reflection hit shading
static const uint kMaxReflTileLights = 48u;
groupshared uint gs_rfMinMaxX[2];
groupshared uint gs_rfMinMaxY[2];
groupshared uint gs_rfMinMaxZ[2];
groupshared uint gs_rfLightCount;
groupshared uint gs_rfLights[kMaxReflTileLights];

uint RfFloatToSortableUint(float f)
{
	uint u = asuint(f);
	return ((u & 0x80000000u) != 0u) ? ~u : (u | 0x80000000u);
}

float RfSortableUintToFloat(uint u)
{
	return asfloat(((u & 0x80000000u) != 0u) ? (u & 0x7FFFFFFFu) : ~u);
}

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID, uint a_gidx : SV_GroupIndex) {
	bool inBounds = (a_dtid.x < g_rc.width && a_dtid.y < g_rc.height);
	uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
	int2 fullPx = min(int2(a_dtid.xy * scale), max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0)));

	if (a_gidx == 0u) {
		gs_rfMinMaxX[0] = 0xFFFFFFFFu;
		gs_rfMinMaxX[1] = 0u;
		gs_rfMinMaxY[0] = 0xFFFFFFFFu;
		gs_rfMinMaxY[1] = 0u;
		gs_rfMinMaxZ[0] = 0xFFFFFFFFu;
		gs_rfMinMaxZ[1] = 0u;
		gs_rfLightCount = 0u;
	}
	GroupMemoryBarrierWithGroupSync();

	bool hasScene = inBounds &&
	                (g_cam.SceneSrvs.w != kInvalidDescriptor) &&
	                (g_cam.SceneSrvs.x != kInvalidDescriptor) &&
	                (g_cam.SceneSrvs.y != kInvalidDescriptor);

	float hwDepth = 1.0;
	float roughness = 1.0;
	float metallic = 0.0;
	float wetPuddle = 0.0;
	float3 viewPos = 0.0;
	float3 worldPos = 0.0;
	bool activePixel = false;
	float maxRough = clamp(g_rc.maxRoughness, 0.15, 0.85);

	if (hasScene) {
		Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
		hwDepth = depthTex.Load(int3(fullPx, 0));
		if (IsValidWorldDepth(hwDepth)) {
			bool eligible = LoadSurfaceReflectionMaterial(g_cam, fullPx, roughness, metallic, wetPuddle);
			if (eligible && (roughness < maxRough || wetPuddle > 0.02)) {
				activePixel = true;
				viewPos = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, hwDepth);
				worldPos = ViewPosToAbsWorld(g_cam, viewPos);
				float3 camRel = worldPos - g_cam.PosAdjust.xyz;
				InterlockedMin(gs_rfMinMaxX[0], RfFloatToSortableUint(camRel.x));
				InterlockedMax(gs_rfMinMaxX[1], RfFloatToSortableUint(camRel.x));
				InterlockedMin(gs_rfMinMaxY[0], RfFloatToSortableUint(camRel.y));
				InterlockedMax(gs_rfMinMaxY[1], RfFloatToSortableUint(camRel.y));
				InterlockedMin(gs_rfMinMaxZ[0], RfFloatToSortableUint(camRel.z));
				InterlockedMax(gs_rfMinMaxZ[1], RfFloatToSortableUint(camRel.z));
			}
		}
	}
	GroupMemoryBarrierWithGroupSync();

	uint lightCount = min(g_cam.FrameAndCounts.y, 512u);
	if (lightCount > 0u && gs_rfMinMaxX[0] <= gs_rfMinMaxX[1] &&
		g_cam.ExtraSrvs.y != kInvalidDescriptor && g_cam.ExtraSrvs.z != kInvalidDescriptor) {
		float pad = 2100.0;  // ~30 m local reflection light reach
		float3 boxMin = float3(
							RfSortableUintToFloat(gs_rfMinMaxX[0]),
							RfSortableUintToFloat(gs_rfMinMaxY[0]),
							RfSortableUintToFloat(gs_rfMinMaxZ[0])) -
		                pad;
		float3 boxMax = float3(
							RfSortableUintToFloat(gs_rfMinMaxX[1]),
							RfSortableUintToFloat(gs_rfMinMaxY[1]),
							RfSortableUintToFloat(gs_rfMinMaxZ[1])) +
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
				InterlockedAdd(gs_rfLightCount, 1u, dst);
				if (dst < kMaxReflTileLights) {
					gs_rfLights[dst] = li;
				}
			}
		}
	}
	GroupMemoryBarrierWithGroupSync();

	if (!inBounds)
		return;

	RWTexture2D<float4> outRaw = ResourceDescriptorHeap[g_rc.outRawUav];
	RWTexture2D<float2> outHit = ResourceDescriptorHeap[g_rc.outHitDataUav];

	if (!activePixel) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		outHit[a_dtid.xy] = float2(0.0, roughness);
		return;
	}

	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
	float3 shadingN = LoadShadingNormalWS(g_cam, fullPx);
	float3 geoN = ReconstructGeoNormalWS(g_cam, depthTex, fullPx, hwDepth, viewPos, shadingN);
	float3 camPos = CameraWorldOrigin(g_cam);
	float3 V = normalize(camPos - worldPos);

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

	// ONE RayQuery local reused for reflection + optional off-screen direct shadow + cache check!
	RayQuery<RAY_FLAG_NONE> q;
	RtHitSurface h;
	float tMin = ComputeRayTMin(abs(viewPos.z));
	TraceSurface(q, g_sceneTlas, g_cam, instances, materials, rayOrigin, rayDir, tMin, maxDist, primaryMask, h);

	if (!h.hit) {
		// Sky miss -> conf = 0.0 so DFComposite smoothly shows full-res DynamicCubemaps (volumetric clouds + sky)!
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		outHit[a_dtid.xy] = float2(maxDist * (1.0 / kUnitsPerMeter), roughness);
		return;
	}

	float3 radiance = 0.0;
	bool usedScreenColor = false;

	// HYBRID PATH: Reproject DXR hit into previous frame's crisp textured HDR PrevSceneColor!
	// Gives razor-sharp bricks, windows, fire, posters & specular while skipping ALL secondary shadow/light rays!
	if ((g_cam.FrameAndCounts.w & 1024u) != 0u &&
		g_cam.ExtraSrvs2.y != kInvalidDescriptor &&
		g_cam.ExtraSrvs.w != kInvalidDescriptor) {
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
					float2 colUV = PrevRenderUVToTexUV(hitPrevUV, g_cam.RenderAndPrevDims.zw, 2u, colAlloc);
					SamplerState samp = SamplerDescriptorHeap[kLinearClampSampler];
					radiance = SanitizeHdr(prevColorTex.SampleLevel(samp, colUV, 0.0).rgb);
					usedScreenColor = true;
				}
			}
		}
	}

	if (!usedScreenColor) {
		float3 hitAlbedo = min(h.albedo, 0.85);
		radiance = h.emissive;
		float3 hOrigin = h.worldPos + h.worldNormal * 2.0;

		// 1. Direct Sun on off-screen reflected surface
		if (HasActiveSun(g_cam)) {
			float3 sunDir = normalize(g_cam.SunDirAndTanRadius.xyz);
			float ndl = dot(h.worldNormal, sunDir);
			if (ndl > 0.005) {
				float shT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
					hOrigin, sunDir, 1.0, min(g_cam.SunColorAndMaxDist.w, 60000.0), shadowMask, true);
				if (shT < 0.0) {
					radiance += hitAlbedo * g_cam.SunColorAndMaxDist.rgb * ndl;
				}
			}
		}

		// 2. Top Local Light on off-screen reflected surface (tile-culled over ALL 512 sorted lights!)
		uint tileLights = min(gs_rfLightCount, kMaxReflTileLights);
		if (tileLights > 0u && g_cam.ExtraSrvs.y != kInvalidDescriptor && g_cam.ExtraSrvs.z != kInvalidDescriptor) {
			StructuredBuffer<RtWorldLight> lights = ResourceDescriptorHeap[g_cam.ExtraSrvs.y];
			StructuredBuffer<RtWorldCone> cones = ResourceDescriptorHeap[g_cam.ExtraSrvs.z];
			uint bestI = 0xFFFFFFFFu;
			float bestScore = 0.0;
			float3 bestPos = 0.0;
			float3 bestCol = 0.0;
			float bestAtt = 0.0;
			for (uint ti = 0u; ti < tileLights; ++ti) {
				uint li = gs_rfLights[ti];
				RtWorldLight lt = lights[li];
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
					radiance += hitAlbedo * bestCol * bestAtt;
				}
			}
		}

		// 3. Multi-bounce / Ambient at off-screen hit (Radiance Cache -> physical SkyIBL fallback)
		float3 multiBounce = LookupRadianceCache(q, g_sceneTlas, g_cam, instances, materials, cacheSlots,
			h.worldPos, h.worldNormal, camPos, rng, /*allowAllocate=*/false);
		float3 hitAmbient = (dot(multiBounce, float3(1, 1, 1)) > 1e-4) ? multiBounce : (EvaluateSkyMissRadiance(g_cam, h.worldNormal) * 0.55);
		radiance += hitAlbedo * hitAmbient;
	}

	// Smooth roughness fadeout over [maxRough * 0.72 .. maxRough] + distance fade at far end of trace range.
	float roughFade = 1.0 - smoothstep(maxRough * 0.72, maxRough, roughness);
	if (wetPuddle > 0.05) {
		roughFade = max(roughFade, smoothstep(0.05, 0.35, wetPuddle));
	}
	float distFade = 1.0 - smoothstep(maxDist * 0.80, maxDist, h.t);
	float conf = saturate(roughFade * distFade);
	float3 cleanRad = ApplySoftFireflyClamp(radiance, 6.0, 12.0);

	outRaw[a_dtid.xy] = float4(cleanRad * conf, conf);
	outHit[a_dtid.xy] = float2(h.t * (1.0 / kUnitsPerMeter), roughness);
}
