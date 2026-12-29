// SPDX-License-Identifier: GPL-3.0-only
// Phase D2c SM6.6 DXR 1.1 1-spp GGX VNDF Specular Hardware RT Reflections.
// Traces 1 GGX-VNDF specular ray for surfaces with roughness <= maxRoughness (metals, glass, wet puddles),
// outputs premultiplied HDR radiance (rgb * conf, conf) where sky misses carry conf = 0 so DFComposite
// seamlessly blends into DynamicCubemaps (physical atmosphere + volumetric clouds) with zero horizon seams.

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

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID) {
	if (a_dtid.x >= g_rc.width || a_dtid.y >= g_rc.height)
		return;

	RWTexture2D<float4> outRaw = ResourceDescriptorHeap[g_rc.outRawUav];
	RWTexture2D<float2> outHit = ResourceDescriptorHeap[g_rc.outHitDataUav];

	if (g_cam.SceneSrvs.w == kInvalidDescriptor ||
		g_cam.SceneSrvs.x == kInvalidDescriptor ||
		g_cam.SceneSrvs.y == kInvalidDescriptor) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		outHit[a_dtid.xy] = float2(0.0, 1.0);
		return;
	}

	uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
	int2 fullPx = min(int2(a_dtid.xy * scale), max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0)));

	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
	float hwDepth = depthTex.Load(int3(fullPx, 0));
	if (!IsValidWorldDepth(hwDepth)) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		outHit[a_dtid.xy] = float2(0.0, 1.0);
		return;
	}

	float roughness, metallic, wetPuddle;
	bool eligible = LoadSurfaceReflectionMaterial(g_cam, fullPx, roughness, metallic, wetPuddle);

	float maxRough = clamp(g_rc.maxRoughness, 0.15, 0.85);
	// Early out on dry matte surfaces & non-reflective foliage -> 0 rays wasted; smooth fallback to DynamicCubemaps!
	if (!eligible || (roughness >= maxRough && wetPuddle <= 0.02)) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		outHit[a_dtid.xy] = float2(0.0, roughness);
		return;
	}

	float3 viewPos = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, hwDepth);
	float3 worldPos = ViewPosToAbsWorld(g_cam, viewPos);
	float3 shadingN = LoadShadingNormalWS(g_cam, fullPx);
	float3 geoN = ReconstructGeoNormalWS(g_cam, depthTex, fullPx, hwDepth, viewPos, shadingN);
	float3 camPos = CameraWorldOrigin(g_cam);
	float3 V = normalize(camPos - worldPos);

	uint rng = InitPixelRng(a_dtid.xy, g_cam.FrameAndCounts.x, 311u);
	// Bias GGX VNDF tail slightly to reduce fireflies while preserving accurate gloss lobe width.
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

	uint instMask = (g_cam.FrameAndCounts.z != 0u) ? g_cam.FrameAndCounts.z : 0xFFu;
	float maxDist = max(g_rc.maxDistUnits, 7000.0);

	// ONE RayQuery local reused for reflection + direct shadow + cache check!
	RayQuery<RAY_FLAG_NONE> q;
	RtHitSurface h;
	float tMin = ComputeRayTMin(abs(viewPos.z));
	TraceSurface(q, g_sceneTlas, g_cam, instances, materials, rayOrigin, rayDir, tMin, maxDist, instMask, h);

	if (!h.hit) {
		// Sky miss -> conf = 0.0 so DFComposite smoothly shows full-res DynamicCubemaps (volumetric clouds + sky)!
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		outHit[a_dtid.xy] = float2(maxDist * (1.0 / kUnitsPerMeter), roughness);
		return;
	}

	float3 hitAlbedo = min(h.albedo, 0.85);
	float3 radiance = h.emissive;
	float3 hOrigin = h.worldPos + h.worldNormal * 2.0;

	// 1. Direct Sun on reflected surface
	float3 sunDir = normalize(g_cam.SunDirAndTanRadius.xyz);
	float3 sunCol = g_cam.SunColorAndMaxDist.rgb;
	bool hasSun = (g_cam.SkyZenithAndInInt.w < 0.5) && (dot(sunCol, float3(1, 1, 1)) > 1e-4);
	if (hasSun) {
		float ndl = dot(h.worldNormal, sunDir);
		if (ndl > 0.005) {
			float shT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
				hOrigin, sunDir, 1.0, min(g_cam.SunColorAndMaxDist.w, 60000.0), instMask, true);
			if (shT < 0.0) {
				radiance += hitAlbedo * sunCol * ndl;
			}
		}
	}

	// 2. Top Local Light on reflected surface (reflects interior lamps & neon cleanly in puddles/metals!)
	uint lightCount = min(g_cam.FrameAndCounts.y, 128u);
	if (lightCount > 0u && g_cam.ExtraSrvs.y != kInvalidDescriptor && g_cam.ExtraSrvs.z != kInvalidDescriptor) {
		StructuredBuffer<RtWorldLight> lights = ResourceDescriptorHeap[g_cam.ExtraSrvs.y];
		StructuredBuffer<RtWorldCone> cones = ResourceDescriptorHeap[g_cam.ExtraSrvs.z];
		uint bestI = 0xFFFFFFFFu;
		float bestScore = 0.0;
		float3 bestPos = 0.0;
		float3 bestCol = 0.0;
		float bestAtt = 0.0;
		for (uint li = 0u; li < lightCount; ++li) {
			RtWorldLight lt = lights[li];
			if ((lt.LightFlags & (kLightFlagDisabled | kLightFlagFO4FakeFill)) != 0u)
				continue;
			float3 lp;
			float ld;
			float att = EvaluateWorldLightContribution(g_cam, lt, cones[li], h.worldPos, h.worldNormal, lp, ld);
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
		if (bestI != 0xFFFFFFFFu && bestScore > 1e-3) {
			float3 toL = bestPos - hOrigin;
			float d = length(toL);
			bool lit = true;
			if (d > 24.0) {
				float shT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
					hOrigin, toL / d, 1.0, d - 20.0, instMask, true);
				lit = (shT < 0.0);
			}
			if (lit) {
				radiance += hitAlbedo * bestCol * bestAtt;
			}
		}
	}

	// 3. Ambient / Multi-bounce at reflected hit (cache if warm, else physical sky/DALC floor so shadowed walls aren't pitch black)
	float3 multiBounce = LookupRadianceCache(q, g_sceneTlas, g_cam, instances, materials, cacheSlots,
		h.worldPos, h.worldNormal, camPos, rng, /*allowAllocate=*/false);
	float3 hitAmbient = (dot(multiBounce, float3(1, 1, 1)) > 1e-4) ? multiBounce : (EvaluateSkyMissRadiance(g_cam, h.worldNormal) * 0.55);
	radiance += hitAlbedo * hitAmbient;

	// Smooth roughness fadeout over [maxRough * 0.72 .. maxRough] + distance fade at far end of trace range.
	float roughFade = 1.0 - smoothstep(maxRough * 0.72, maxRough, roughness);
	if (wetPuddle > 0.05) {
		roughFade = max(roughFade, smoothstep(0.05, 0.35, wetPuddle));
	}
	float distFade = 1.0 - smoothstep(maxDist * 0.80, maxDist, h.t);
	float conf = saturate(roughFade * distFade);
	float3 cleanRad = SanitizeHdr(radiance);

	outRaw[a_dtid.xy] = float4(cleanRad * conf, conf);
	outHit[a_dtid.xy] = float2(h.t * (1.0 / kUnitsPerMeter), roughness);
}
