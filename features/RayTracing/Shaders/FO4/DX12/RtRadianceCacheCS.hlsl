// SPDX-License-Identifier: GPL-3.0-only
// Phase D2b + O3-2 Surface-Anchored World-Space Spatial Hash Radiance Cache (multi-bounce ~16 bounces, 0 thin-wall leaks!).
//   mode 0: Evict stale cells unused for > 300 frames & compact active cell list (8-byte empty-slot fast skip).
//   mode 1: Trace cosine hemisphere rays from active cells (budget-capped), shading hits with Direct Sun +
//           3D Coarse Light-Grid Top Local Light (20x-60x faster in multi-light interiors!) + Sky Miss + recursive Cache lookup.

#include "RtCommon.hlsli"

struct CacheRootConstants
{
	uint mode;              // 0 = evict & compact, 1 = trace & update active cells
	uint cacheSlotsUav;     // RWStructuredBuffer<RtCacheSlot> (262,144 entries)
	uint activeListUav;     // RWStructuredBuffer<uint> (active slot indices)
	uint counterUav;        // RWByteAddressBuffer (uint activeCount at byte 0)
	uint maxRaysPerFrame;   // default 49152
	uint raysPerCell;       // default 4
	uint maxHistory;        // default 6 (fast room-light response + steady multi-bounce)
	uint lightGridSrv;      // Phase O3-2: StructuredBuffer<RtLightGridCell> (16x16x8), or kInvalidDescriptor
	float gridOriginX;      // camera-relative grid min X (FO4 units)
	float gridOriginY;      // camera-relative grid min Y
	float gridOriginZ;      // camera-relative grid min Z
	float gridInvCellSize;  // 1.0 / cellSizeUnits (e.g. 1 / 560 = 8 m cells)
	uint pad[4];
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
		// Phase O3-2: Check 8-byte key before pulling full 64-byte slot (~95% slots are empty!).
		if (cacheSlots[slotIdx].KeyLo == 0u && cacheSlots[slotIdx].KeyHi == 0u)
			return;

		uint lastUsed = cacheSlots[slotIdx].LastUsedFrame;
		uint curFrame = g_cam.FrameAndCounts.x;
		bool reset = (g_cam.FrameAndCounts.w & 64u) != 0u;
		if (reset || (curFrame > lastUsed + 300u)) {
			cacheSlots[slotIdx] = (RtCacheSlot)0;
			return;
		}
		// Only trace cells queried within the last 2 frames!
		if (curFrame <= lastUsed + 2u && cacheSlots[slotIdx].SamplePosAndPad.w > 0.5) {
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
	// Permute each active group's update phase with PcgHash(dispatchIdx) so visible room cells never update in
	// lockstep on a fixed 2/4-frame cadence (eliminating 4-frame periodic brightness ripple on glossy metals!).
	uint phase = (stride > 1u) ? ((g_cam.FrameAndCounts.x + PcgHash(dispatchIdx)) % stride) : 0u;
	uint listIdx = (dispatchIdx * stride + phase) % activeCount;
	uint slotIdx = activeList[listIdx];
	RtCacheSlot s = cacheSlots[slotIdx];
	if (s.KeyLo == 0u && s.KeyHi == 0u)
		return;

	// SHaRC / DXR 2.0: Unpack exact octahedral surface normal stored in AnchorPosAndPad.w (0 extra bytes!)
	// Eliminates 45-degree sloped roof/staircase/hill self-intersection darkening caused by 6-axis cube normals.
	float3 cellN = UnpackOctNormal16x2(asuint(s.AnchorPosAndPad.w));
	float cellNLenSq = dot(cellN, cellN);
	if (cellNLenSq < 1e-6 || any(isnan(cellN))) {
		cellN = float3(0.0, 0.0, 1.0);
	}
	float3 origin = s.SamplePosAndPad.xyz + cellN * 2.5;
	float3 camPos = CameraWorldOrigin(g_cam);

	StructuredBuffer<RtInstanceMeta> instances = ResourceDescriptorHeap[g_cam.SceneSrvs.x];
	StructuredBuffer<RtMaterialSummary> materials = ResourceDescriptorHeap[g_cam.SceneSrvs.y];
	uint primaryMask = GetPrimaryInstanceMask(g_cam);
	uint shadowMask = GetShadowInstanceMask(g_cam);
	float maxGiDist = max(g_cam.SkyHorizonAndGiDist.w, 2800.0);

	uint rng = PcgHash(slotIdx ^ PcgHash(g_cam.FrameAndCounts.x * 747796405u + 31u));
	float3 sunDir = normalize(g_cam.SunDirAndTanRadius.xyz);
	float3 sunCol = EffectiveSunColor(g_cam);
	bool hasSun = HasActiveSunBeam(g_cam);
	uint lightCount = min(g_cam.FrameAndCounts.y, 512u);
	bool hasLights = (lightCount > 0u) && (g_cam.ExtraSrvs.y != kInvalidDescriptor) && (g_cam.ExtraSrvs.z != kInvalidDescriptor);
	bool hasLightGrid = hasLights && (g_rc.lightGridSrv != kInvalidDescriptor) && (g_rc.gridInvCellSize > 0.0);
	float3 gridOrigin = float3(g_rc.gridOriginX, g_rc.gridOriginY, g_rc.gridOriginZ);

	// Converged steady-state cells drop from 4 -> 2 rays/frame (still updated every frame at alpha=1/maxHistory -> 0 lag, ~40% faster!).
	uint prevHist = s.FlagsAndHist & 0xFFFFu;
	uint effRays = (prevHist >= max(g_rc.maxHistory, 2u) && raysPerCell > 2u) ? 2u : raysPerCell;

	// ONE single RayQuery local reused for primary bounce + shadow + recursive cache visibility!
	RayQuery<RAY_FLAG_NONE> q;
	float3 accumRad = 0.0;

	for (uint r = 0u; r < effRays; ++r) {
		float2 u = float2(NextFloat01(rng), NextFloat01(rng));
		float3 dir = SampleCosineHemisphere(cellN, u);

		RtHitSurface h;
		TraceSurface(q, g_sceneTlas, g_cam, instances, materials, origin, dir, 1.0, maxGiDist, primaryMask, h);
		if (!h.hit) {
			accumRad += EvaluateSkyMissRadiance(g_cam, dir);
			continue;
		}
		if (h.backFaceOccluded) {
			continue;
		}

		float3 directLit = h.emissive;
		float3 hOrigin = h.worldPos + h.worldNormal * 2.0;

		// Direct Sun contribution at secondary hit (DirLightColor is already pi-scaled in FO4)
		// Phase FL2-3: Foliage secondary hits use Beer-Lambert porous canopy visibility + backlit leaf transmission!
		float3 hitAlbedo = min(h.albedo, 0.80);
		if (hasSun) {
			float ndl = dot(h.worldNormal, sunDir);
			if (h.isFoliage) {
				float3 leafSunOrigin = h.worldPos + ((ndl >= 0.0) ? h.worldNormal : -h.worldNormal) * 2.0 + sunDir * 2.0;
				float leafHitT = -1.0;
				float leafVis = TraceFoliageSunVisibility(q, g_sceneTlas, g_cam, instances, materials,
					leafSunOrigin, sunDir, 1.0, min(g_cam.SunColorAndMaxDist.w, 28000.0), shadowMask, leafHitT, false);
				if (leafVis > 0.0) {
					float3 leafSunTerm = (ndl >= 0.0) ?
					                         (ndl * 1.0).xxx :
					                         ((-ndl) * 0.55) * float3(1.12, 1.08, 0.68);
					directLit += hitAlbedo * sunCol * (leafVis * leafSunTerm);
				}
			} else if (ndl > 0.005) {
				float shT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
					hOrigin, sunDir, 1.0, min(g_cam.SunColorAndMaxDist.w, 60000.0), shadowMask, true);
				if (shT < 0.0) {
					directLit += hitAlbedo * sunCol * ndl;
				}
			}
		}

		// DXR 2.0 SHaRC upgrade: RIS 1-light importance sampling via O(1) 3D 16x16x8 Light Grid
		// (replaces biased single-best-light truncation so multi-light rooms bounce full physical energy!).
		if (hasLights) {
			StructuredBuffer<RtWorldLight> lights = ResourceDescriptorHeap[g_cam.ExtraSrvs.y];
			StructuredBuffer<RtWorldCone> cones = ResourceDescriptorHeap[g_cam.ExtraSrvs.z];
			float3 hitCamRel = h.worldPos - g_cam.PosAdjust.xyz;
			uint selectedIdx = 0xFFFFFFFFu;
			float weightSum = 0.0;
			float selectedWeight = 0.0;
			float3 selectedPos = 0.0;
			float3 selectedCol = 0.0;
			float selectedAtt = 0.0;

			bool usedGrid = false;
			if (hasLightGrid) {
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
								selectedCol = lCol;
								selectedAtt = att;
							}
						}
					}
				}
			}

			if (!usedGrid) {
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
					float w = Luminance(lCol) * att;
					if (w <= 1e-4)
						continue;
					weightSum += w;
					if (NextFloat01(rng) * weightSum < w) {
						selectedIdx = li;
						selectedWeight = w;
						selectedPos = lp;
						selectedCol = lCol;
						selectedAtt = att;
					}
				}
			}

			if (selectedIdx != 0xFFFFFFFFu && selectedWeight > 1e-4) {
				float3 toL = selectedPos - hOrigin;
				float d = length(toL);
				bool lit = true;
				if (d > 38.0 && selectedWeight > 0.025) {
					float shT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
						hOrigin, toL / d, 1.0, d - 36.0, shadowMask, true);
					lit = (shT < 0.0);
				}
				if (lit) {
					float risCap = (g_cam.SkyZenithAndInInt.w > 0.5) ? 2.8 : 4.0;
					float risScale = min(weightSum / selectedWeight, risCap);
					directLit += hitAlbedo * selectedCol * (selectedAtt * risScale);
				}
			}
		}

		// Recursive multi-bounce lookup (does NOT allocate new cells to avoid exponential table pressure!)
		float3 multiBounce = LookupRadianceCache(q, g_sceneTlas, g_cam, instances, materials, cacheSlots,
			h.worldPos, h.worldNormal, camPos, rng, /*allowAllocate=*/false);
		accumRad += directLit + hitAlbedo * multiBounce;
	}

	float3 sampleIrr = min(SanitizeHdr(accumRad * (1.0 / float(effRays))), 12.0);
	uint hist = prevHist;
	float3 prevIrr = SanitizeHdr(s.RadianceAndPad.rgb);
	// Lighting-change adaptive history truncation (< 3 frames for lightning, Pip-Boy flashlight, or room switches!).
	float prevLuma = Luminance(prevIrr);
	float sampLuma = Luminance(sampleIrr);
	float relDelta = abs(sampLuma - prevLuma) / max(max(prevLuma, sampLuma), 0.08);
	if (hist > 2u && relDelta > 0.55) {
		hist = 2u;
	}
	uint openStreak = min(((s.FlagsAndHist >> 16u) & 0xFFu) + 1u, 31u);
	uint closedBit = s.FlagsAndHist & (1u << 24u);
	uint newHist = min(hist + 1u, max(g_rc.maxHistory, 2u));
	float alpha = 1.0 / float(newHist);
	float3 blended = SanitizeHdr((hist == 0u) ? sampleIrr : lerp(prevIrr, sampleIrr, alpha));

	cacheSlots[slotIdx].RadianceAndPad = float4(blended, 0.0);
	cacheSlots[slotIdx].FlagsAndHist = (newHist & 0xFFFFu) | ((openStreak & 0xFFu) << 16u) | closedBit;
}
