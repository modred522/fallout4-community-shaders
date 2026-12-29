// SPDX-License-Identifier: GPL-3.0-only
// Phase D2b Surface-Anchored World-Space Spatial Hash Radiance Cache (multi-bounce ~16 bounces, 0 thin-wall leaks!).
//   mode 0: Evict stale cells unused for > 300 frames & compact active cell list.
//   mode 1: Trace cosine hemisphere rays from active cells (budget-capped), shading hits with Direct Sun +
//           Top Local Lights + Sky Miss + recursive Cache lookup -> exponential moving average!

#include "RtCommon.hlsli"

struct CacheRootConstants
{
	uint mode;             // 0 = evict & compact, 1 = trace & update active cells
	uint cacheSlotsUav;    // RWStructuredBuffer<RtCacheSlot> (262,144 entries)
	uint activeListUav;    // RWStructuredBuffer<uint> (active slot indices)
	uint counterUav;       // RWByteAddressBuffer (uint activeCount at byte 0)
	uint maxRaysPerFrame;  // default 49152
	uint raysPerCell;      // default 4
	uint maxHistory;       // default 6 (fast room-light response + steady multi-bounce)
	uint pad[9];
};

ConstantBuffer<CacheRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);
RaytracingAccelerationStructure g_sceneTlas : register(t0, space0);

[numthreads(64, 1, 1)] void main(uint3 a_dtid : SV_DispatchThreadID) {
	RWStructuredBuffer<RtCacheSlot> cacheSlots = ResourceDescriptorHeap[g_rc.cacheSlotsUav];
	RWStructuredBuffer<uint> activeList = ResourceDescriptorHeap[g_rc.activeListUav];
	RWByteAddressBuffer counterBuf = ResourceDescriptorHeap[g_rc.counterUav];

	if (g_rc.mode == 0u) {
		uint slotIdx = a_dtid.x;
		if (slotIdx >= kCacheNumSlots)
			return;
		RtCacheSlot s = cacheSlots[slotIdx];
		if (s.KeyLo == 0u && s.KeyHi == 0u)
			return;

		uint curFrame = g_cam.FrameAndCounts.x;
		bool reset = (g_cam.FrameAndCounts.w & 64u) != 0u;
		if (reset || (curFrame > s.LastUsedFrame + 300u)) {
			cacheSlots[slotIdx] = (RtCacheSlot)0;
			return;
		}
		// Only trace cells queried within the last 2 frames!
		if (curFrame <= s.LastUsedFrame + 2u && s.SamplePosAndPad.w > 0.5) {
			uint dstIdx = 0u;
			counterBuf.InterlockedAdd(0u, 1u, dstIdx);
			if (dstIdx < kCacheNumSlots) {
				activeList[dstIdx] = slotIdx;
			}
		}
		return;
	}

	// Mode 1: Update active cells (strided across frames when activeCount exceeds ray budget)
	uint activeCount = min(counterBuf.Load(0u), kCacheNumSlots);
	if (activeCount == 0u)
		return;
	uint raysPerCell = clamp(g_rc.raysPerCell, 1u, 8u);
	uint maxCells = max(g_rc.maxRaysPerFrame / raysPerCell, 1u);
	uint dispatchIdx = a_dtid.x;
	if (dispatchIdx >= min(activeCount, maxCells))
		return;

	uint stride = max((activeCount + maxCells - 1u) / maxCells, 1u);
	uint listIdx = (dispatchIdx * stride + (g_cam.FrameAndCounts.x % stride)) % activeCount;
	uint slotIdx = activeList[listIdx];
	RtCacheSlot s = cacheSlots[slotIdx];
	if (s.KeyLo == 0u && s.KeyHi == 0u)
		return;

	// Reconstruct canonical face normal from stored faceIdx
	static const float3 kFaceNormals[6] = {
		float3(1, 0, 0), float3(-1, 0, 0),
		float3(0, 1, 0), float3(0, -1, 0),
		float3(0, 0, 1), float3(0, 0, -1)
	};
	uint faceIdx = min(uint(s.AnchorPosAndPad.w + 0.5), 5u);
	float3 cellN = kFaceNormals[faceIdx];
	float3 origin = s.SamplePosAndPad.xyz + cellN * 2.5;
	float3 camPos = CameraWorldOrigin(g_cam);

	StructuredBuffer<RtInstanceMeta> instances = ResourceDescriptorHeap[g_cam.SceneSrvs.x];
	StructuredBuffer<RtMaterialSummary> materials = ResourceDescriptorHeap[g_cam.SceneSrvs.y];
	uint primaryMask = GetPrimaryInstanceMask(g_cam);
	uint shadowMask = GetShadowInstanceMask(g_cam);
	float maxGiDist = max(g_cam.SkyHorizonAndGiDist.w, 2800.0);

	uint rng = PcgHash(slotIdx ^ PcgHash(g_cam.FrameAndCounts.x * 747796405u + 31u));
	float3 sunDir = normalize(g_cam.SunDirAndTanRadius.xyz);
	float3 sunCol = g_cam.SunColorAndMaxDist.rgb;
	bool hasSun = HasActiveSun(g_cam);
	uint lightCount = min(g_cam.FrameAndCounts.y, 512u);
	bool hasLights = (lightCount > 0u) && (g_cam.ExtraSrvs.y != kInvalidDescriptor) && (g_cam.ExtraSrvs.z != kInvalidDescriptor);

	// ONE single RayQuery local reused for primary bounce + shadow + recursive cache visibility!
	RayQuery<RAY_FLAG_NONE> q;
	float3 accumRad = 0.0;

	for (uint r = 0u; r < raysPerCell; ++r) {
		float2 u = float2(NextFloat01(rng), NextFloat01(rng));
		float3 dir = SampleCosineHemisphere(cellN, u);

		RtHitSurface h;
		TraceSurface(q, g_sceneTlas, g_cam, instances, materials, origin, dir, 1.0, maxGiDist, primaryMask, h);
		if (!h.hit) {
			accumRad += EvaluateSkyMissRadiance(g_cam, dir);
			continue;
		}

		float3 directLit = h.emissive;
		float3 hOrigin = h.worldPos + h.worldNormal * 2.0;

		// Direct Sun contribution at secondary hit (DirLightColor is already pi-scaled in FO4)
		float3 hitAlbedo = min(h.albedo, 0.80);
		if (hasSun) {
			float ndl = dot(h.worldNormal, sunDir);
			if (ndl > 0.005) {
				float shT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
					hOrigin, sunDir, 1.0, min(g_cam.SunColorAndMaxDist.w, 60000.0), shadowMask, true);
				if (shT < 0.0) {
					directLit += hitAlbedo * sunCol * ndl;
				}
			}
		}

		// Direct top local light at hit across ALL sorted lights (fast sphere reject -> covers all 280+ interior lamps!)
		if (hasLights) {
			StructuredBuffer<RtWorldLight> lights = ResourceDescriptorHeap[g_cam.ExtraSrvs.y];
			StructuredBuffer<RtWorldCone> cones = ResourceDescriptorHeap[g_cam.ExtraSrvs.z];
			float3 hitCamRel = h.worldPos - g_cam.PosAdjust.xyz;
			uint bestI = 0xFFFFFFFFu;
			float bestScore = 0.0;
			float3 bestPos = 0.0;
			float3 bestCol = 0.0;
			float bestAtt = 0.0;
			for (uint li = 0u; li < lightCount; ++li) {
				RtWorldLight lt = lights[li];
				if ((lt.LightFlags & (kLightFlagDisabled | kLightFlagFO4FakeFill)) != 0u || lt.Radius <= 1.0)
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
					directLit += hitAlbedo * bestCol * bestAtt;
				}
			}
		}

		// Recursive multi-bounce lookup (does NOT allocate new cells to avoid exponential table pressure!)
		float3 multiBounce = LookupRadianceCache(q, g_sceneTlas, g_cam, instances, materials, cacheSlots,
			h.worldPos, h.worldNormal, camPos, rng, /*allowAllocate=*/false);
		accumRad += directLit + hitAlbedo * multiBounce;
	}

	float3 sampleIrr = min(accumRad * (1.0 / float(raysPerCell)), 12.0);
	uint hist = s.FlagsAndHist & 0xFFFFu;
	uint openStreak = min(((s.FlagsAndHist >> 16u) & 0xFFu) + 1u, 31u);
	uint closedBit = s.FlagsAndHist & (1u << 24u);
	uint newHist = min(hist + 1u, max(g_rc.maxHistory, 2u));
	float alpha = 1.0 / float(newHist);
	float3 blended = (hist == 0u) ? sampleIrr : lerp(s.RadianceAndPad.rgb, sampleIrr, alpha);

	cacheSlots[slotIdx].RadianceAndPad = float4(blended, 0.0);
	cacheSlots[slotIdx].FlagsAndHist = (newHist & 0xFFFFu) | ((openStreak & 0xFFu) << 16u) | closedBit;
}
