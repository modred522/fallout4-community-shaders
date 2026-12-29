// SPDX-License-Identifier: GPL-3.0-only
// Phase D2b SM6.6 DXR 1.1 1-spp Hardware RTGI Primary Diffuse Bounce Tracer.
// Traces 1 cosine-weighted hemisphere ray per active texel (half-res or full-res) against the 5-layer TLAS,
// shades the hit with Direct Sun + RIS Local Light + Surface-Anchored Spatial Hash Radiance Cache (~16 bounces),
// and strictly excludes open-sky primary misses so 0-bounce sky remains orthogonal to Skylighting x SkyIBL.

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

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID) {
	if (a_dtid.x >= g_rc.width || a_dtid.y >= g_rc.height)
		return;

	RWTexture2D<float4> outRaw = ResourceDescriptorHeap[g_rc.outRawUav];
	if (g_cam.SceneSrvs.w == kInvalidDescriptor ||
		g_cam.SceneSrvs.x == kInvalidDescriptor ||
		g_cam.SceneSrvs.y == kInvalidDescriptor) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
	int2 fullPx = min(int2(a_dtid.xy * scale), max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0)));

	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
	float hwDepth = depthTex.Load(int3(fullPx, 0));
	if (!IsValidWorldDepth(hwDepth)) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	float3 viewPos = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, hwDepth);
	float viewZ = abs(viewPos.z);
	// Fade out RTGI smoothly into atmospheric aerial perspective beyond 140-200 m (matching DDGI near/probe horizon)
	// so distant 300-2000 m .snan proxy meshes never self-intersect or add bright haze over aerial fog.
	if (viewZ >= 14000.0) {
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}
	float farFade = 1.0 - smoothstep(9800.0, 14000.0, viewZ);

	float3 worldPos = ViewPosToAbsWorld(g_cam, viewPos);
	float3 shadingN = LoadShadingNormalWS(g_cam, fullPx);
	float3 geoN = ReconstructGeoNormalWS(g_cam, depthTex, fullPx, hwDepth, viewPos, shadingN);
	float3 rayOrigin = OffsetRayOrigin(worldPos, geoN, viewZ);
	float3 camPos = CameraWorldOrigin(g_cam);

	uint rng = InitPixelRng(a_dtid.xy, g_cam.FrameAndCounts.x, 197u);
	float2 u = float2(NextFloat01(rng), NextFloat01(rng));
	float3 rayDir = SampleCosineHemisphere(shadingN, u);
	// Keep ray above geometric horizon so normal maps never trace into the solid surface behind the pixel.
	if (dot(rayDir, geoN) < 0.02) {
		rayDir = SampleCosineHemisphere(geoN, u);
	}

	StructuredBuffer<RtInstanceMeta> instances = ResourceDescriptorHeap[g_cam.SceneSrvs.x];
	StructuredBuffer<RtMaterialSummary> materials = ResourceDescriptorHeap[g_cam.SceneSrvs.y];
	RWStructuredBuffer<RtCacheSlot> cacheSlots = ResourceDescriptorHeap[g_rc.cacheSlotsUav];

	uint instMask = (g_cam.FrameAndCounts.z != 0u) ? g_cam.FrameAndCounts.z : 0xFFu;
	float maxDist = max(g_cam.SkyHorizonAndGiDist.w, 2800.0);

	// ONE RayQuery local reused for primary bounce + shadow + cache visibility!
	RayQuery<RAY_FLAG_NONE> q;
	RtHitSurface h;
	float tMin = ComputeRayTMin(abs(viewPos.z));
	TraceSurface(q, g_sceneTlas, g_cam, instances, materials, rayOrigin, rayDir, tMin, maxDist, instMask, h);

	if (!h.hit) {
		// Primary sky miss excluded from E_bounce -> strictly orthogonal to Skylighting x SkyIBL!
		outRaw[a_dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	float3 hitAlbedo = min(h.albedo, 0.80);
	float3 radiance = h.emissive;
	float3 hOrigin = h.worldPos + h.worldNormal * 2.0;

	// 1. Direct Sun bounce (DirLightColor is already pi-scaled in FO4)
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

	// 2. RIS 1-light local light importance sampling at the bounce hit (illuminates interior walls/floors!)
	uint lightCount = min(g_cam.FrameAndCounts.y, 128u);
	if (lightCount > 0u && g_cam.ExtraSrvs.y != kInvalidDescriptor && g_cam.ExtraSrvs.z != kInvalidDescriptor) {
		StructuredBuffer<RtWorldLight> lights = ResourceDescriptorHeap[g_cam.ExtraSrvs.y];
		StructuredBuffer<RtWorldCone> cones = ResourceDescriptorHeap[g_cam.ExtraSrvs.z];
		uint selectedIdx = 0xFFFFFFFFu;
		float weightSum = 0.0;
		float selectedWeight = 0.0;
		float3 selectedPos = 0.0;
		float3 selectedColor = 0.0;
		float selectedAtt = 0.0;

		for (uint li = 0u; li < lightCount; ++li) {
			RtWorldLight lt = lights[li];
			if ((lt.LightFlags & (kLightFlagDisabled | kLightFlagFO4FakeFill)) != 0u)
				continue;
			float3 lp;
			float ld;
			float att = EvaluateWorldLightContribution(g_cam, lt, cones[li], h.worldPos, h.worldNormal, lp, ld);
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
			if (d > 24.0) {
				float shT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
					hOrigin, toL / d, 1.0, d - 20.0, instMask, true);
				lit = (shT < 0.0);
			}
			if (lit) {
				float risScale = min(weightSum / selectedWeight, 3.0);
				radiance += hitAlbedo * selectedColor * (selectedAtt * risScale);
			}
		}
	}

	// 3. Multi-bounce (~16 bounces + secondary sky illumination at hit) via Surface-Anchored Spatial Hash Cache
	float3 multiBounce = LookupRadianceCache(q, g_sceneTlas, g_cam, instances, materials, cacheSlots,
		h.worldPos, h.worldNormal, camPos, rng, /*allowAllocate=*/true);
	radiance += hitAlbedo * multiBounce;

	outRaw[a_dtid.xy] = float4(ApplySoftFireflyClamp(radiance * farFade, 4.5, 9.0), h.t);
}
