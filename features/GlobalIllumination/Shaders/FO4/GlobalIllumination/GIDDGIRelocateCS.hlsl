// SPDX-License-Identifier: GPL-3.0-only
// Phase 3 Real-Time GI: Majercik et al. (JCGT 2021) DDGI Probe Relocation & Classification.
// Pushes probes out of solid voxels and away from nearby walls (< 0.25 * spacing, clamped to +-0.45 * spacing),
// and puts open-sky / permanently buried probes to sleep (kGiProbeStateInactive) to cut trace cost by ~45%.

#include "FO4/GlobalIllumination/GIDDGICommon.hlsli"
#include "FO4/GlobalIllumination/GIVoxelCommon.hlsli"

cbuffer RelocateProbesCB : register(b0)
{
	int4 CascadeBrickOrigin[4];
	float4 CascadeVoxelSize;
	int4 ProbeOrigin[3];
	float4 ProbeSpacings;  // xyz = spacing in FO4 units, w = maxRayDistCapUnits
	float4 RayRotRow0;
	float4 RayRotRow1;
	float4 RayRotRow2;
	uint4 RelocateParams;  // x = raysPerProbe, y = sliceIndex [0..3], z = frameIndex, w = flags (bit1=forceWake)
};

StructuredBuffer<GIRayHit> InRayHits : register(t0);
Texture3D<uint> SolidBricks : register(t1);
Texture3D<uint> OccupancyMip0 : register(t2);

RWTexture2D<float4> GIProbeStateUAV : register(u0);

bool GiRelocatePosIsSolid(float3 a_worldPos)
{
	float voxSizes[4] = { CascadeVoxelSize.x, CascadeVoxelSize.y, CascadeVoxelSize.z, CascadeVoxelSize.w };
	[unroll] for (uint c = 0u; c < kGiCascadeCount; ++c)
	{
		int3 minVox = CascadeBrickOrigin[c].xyz << 2;
		int3 maxVox = minVox + int3(128, 128, 128);
		int3 v = int3(floor(a_worldPos / voxSizes[c]));
		if (any(v < minVox) || any(v >= maxVox))
			continue;
		uint3 phys = GiWorldBrickToPhys(v >> 2, c);
		uint m0 = OccupancyMip0.Load(int4(phys, 0));
		if ((m0 & kGiOccSolidBit) == 0u)
			return false;
		return GiTestBrick64(GiLoadBrick64(SolidBricks, phys), uint3(v & 3));
	}
	return false;
}

[numthreads(64, 1, 1)] void CS_RelocateAndClassifyProbes(uint3 a_dtid : SV_DispatchThreadID) {
	uint batchSlot = a_dtid.x;
	if (batchSlot >= kGiProbeBatchCount)
		return;

	uint probeLinear = batchSlot * kGiProbeBatchStride + RelocateParams.y;
	uint cascade = probeLinear / kGiProbesPerCascade;
	uint rem = probeLinear - cascade * kGiProbesPerCascade;
	uint localZ = rem / (kGiProbeDimX * kGiProbeDimY);
	uint remXY = rem - localZ * (kGiProbeDimX * kGiProbeDimY);
	uint localY = remXY / kGiProbeDimX;
	uint localX = remXY - localY * kGiProbeDimX;

	int3 worldProbe = ProbeOrigin[cascade].xyz + int3(localX, localY, localZ);
	uint3 physProbe = GiWorldProbeToPhys(worldProbe);
	uint2 atlasCoord = GiProbeAtlasCoord(physProbe, cascade);

	float4 state = GIProbeStateUAV[atlasCoord];
	bool isInactive = (state.w > 1.5);
	bool forceWake = (RelocateParams.w & 2u) != 0u;
	bool periodicWake = (((RelocateParams.z >> 2u) & 7u) == (batchSlot & 7u));
	if (isInactive && !forceWake && !periodicWake)
		return;

	float spacing = GiCascadeSpacing(cascade, ProbeSpacings.xyz);
	float maxRayDist = min(max(spacing * 12.0, 40.0 * kGiUnitsPerMeter), ProbeSpacings.w);
	float3 basePos = (float3(worldProbe) + 0.5) * spacing;
	float3 offset = state.xyz;

	uint raysPerProbe = min(RelocateParams.x, kGiMaxRaysPerProbe);
	uint rayBase = batchSlot * kGiMaxRaysPerProbe;

	uint backfaceCount = 0u;
	float closestFrontDist = 1e9;
	float3 closestFrontDir = float3(0.0, 0.0, 1.0);
	float shortestExitDist = 1e9;
	float3 shortestExitDir = float3(0.0, 0.0, 1.0);

	for (uint i = 0u; i < raysPerProbe; ++i) {
		float d = InRayHits[rayBase + i].hitDist;
		float3 localDir = GiSphericalFibonacci(i, raysPerProbe);
		float3 rayDir = normalize(float3(
			dot(RayRotRow0.xyz, localDir),
			dot(RayRotRow1.xyz, localDir),
			dot(RayRotRow2.xyz, localDir)));

		if (d < 0.0) {
			++backfaceCount;
			float exitD = -d;
			if (exitD < shortestExitDist) {
				shortestExitDist = exitD;
				shortestExitDir = rayDir;
			}
		} else if (d < maxRayDist * 0.99) {
			if (d < closestFrontDist) {
				closestFrontDist = d;
				closestFrontDir = rayDir;
			}
		}
	}

	float backfaceRatio = float(backfaceCount) / max(float(raysPerProbe), 1.0);
	float minFrontDist = 0.25 * spacing;
	float maxOffset = 0.45 * spacing;
	float3 fullOffset = offset;

	// Majercik 2021 §3.2 relocation: escape solid voxels first, otherwise keep safe wall clearance.
	if (backfaceRatio > 0.25 && shortestExitDist < spacing * 0.72) {
		fullOffset = offset + shortestExitDir * (shortestExitDist + 0.15 * spacing);
	} else if (closestFrontDist < minFrontDist) {
		float3 candidate = offset - closestFrontDir * ((minFrontDist - closestFrontDist) * 0.5);
		float candLen = length(candidate);
		if (candLen > maxOffset)
			candidate *= (maxOffset / candLen);
		// Only accept wall-clearance push if it does not push into an opposite solid wall in narrow corridors.
		if (!GiRelocatePosIsSolid(basePos + candidate))
			fullOffset = candidate;
	}

	float offLen = length(fullOffset);
	if (offLen > maxOffset)
		fullOffset *= (maxOffset / offLen);

	// Smoothly damp steady-state relocation offsets so 64-ray rotation never jitters probe coordinates,
	// while keeping immediate single-frame escape on cold start or solid-wall penetration.
	const bool initialized = (state.w >= 0.5);
	float3 nextOffset = (!initialized || backfaceRatio > 0.25) ? fullOffset : lerp(offset, fullOffset, 0.25);

	// Majercik 2021 §3.3 classification with Schmitt-trigger hysteresis so boundary probes on distant
	// buildings never flip Active <-> Inactive across frames under 64-ray rotation.
	const bool wasActive = (state.w >= 0.5 && state.w <= 1.5);
	bool stillBuried = (backfaceRatio >= 0.85) && GiRelocatePosIsSolid(basePos + nextOffset);
	bool nearGeometry = wasActive ? (closestFrontDist < spacing * 3.5) : (closestFrontDist < spacing * 2.5);
	bool hasBackface = wasActive ? (backfaceRatio > 0.02) : (backfaceRatio > 0.05);
	float nextState = (!stillBuried && (nearGeometry || hasBackface)) ? kGiProbeStateActive : kGiProbeStateInactive;

	GIProbeStateUAV[atlasCoord] = float4(nextOffset, nextState);
}
