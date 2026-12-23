// SPDX-License-Identifier: GPL-3.0-only
// Phase 3 Real-Time GI: DDGI Probe Clearing & Hierarchical 3D DDA Ray Tracing Compute Shaders.
// Pluggable ray-trace backend writing 16 B GIRayHit { radiance, hitDist } per ray into RayTraceBuffer.
// Uses Phase 1 4-cascade 64-bit Occupancy Brickmap + Phase 2 6-face Anisotropic Surface Cache
// with translucent canopy pass-through (0.55 optical opacity per foliage voxel).

#include "FO4/GlobalIllumination/GIDDGICommon.hlsli"
#include "FO4/GlobalIllumination/GIVoxelTrace.hlsli"

#ifdef CS_CLEAR_PROBES

cbuffer ClearProbesCB : register(b0)
{
	int4 MinProbeAndCascade;  // xyz = min world probe coord, w = cascade [0..2]
	uint4 ProbeDimsAndFlags;  // xyz = dim of box to clear, w = unused
};

RWTexture2D<float3> GIBounceAtlasUAV : register(u0);
RWTexture2D<float2> GIVisibilityAtlasUAV : register(u1);
RWTexture2D<float4> GIProbeStateUAV : register(u2);

[numthreads(4, 4, 2)] void CS_ClearScrolledProbes(uint3 a_dtid : SV_DispatchThreadID) {
	if (any(a_dtid >= ProbeDimsAndFlags.xyz))
		return;

	int3 worldProbe = MinProbeAndCascade.xyz + int3(a_dtid);
	uint cascade = uint(MinProbeAndCascade.w);
	uint3 phys = GiWorldProbeToPhys(worldProbe);
	uint2 atlas = GiProbeAtlasCoord(phys, cascade);

	GIProbeStateUAV[atlas] = float4(0.0, 0.0, 0.0, kGiProbeStateUninit);

	uint2 bBase = atlas * kGiBounceTile;
	[unroll] for (uint y = 0u; y < kGiBounceTile; ++y)
	{
		[unroll] for (uint x = 0u; x < kGiBounceTile; ++x)
			GIBounceAtlasUAV[bBase + uint2(x, y)] = float3(0.0, 0.0, 0.0);
	}

	uint2 vBase = atlas * kGiVisTile;
	for (uint vy = 0u; vy < kGiVisTile; ++vy) {
		for (uint vx = 0u; vx < kGiVisTile; ++vx)
			GIVisibilityAtlasUAV[vBase + uint2(vx, vy)] = float2(kGiVisMaxNormDist, kGiVisMaxNormDist * kGiVisMaxNormDist);
	}
}

#endif

#ifdef CS_TRACE_PROBES

cbuffer TraceProbesCB : register(b0)
{
	int4 CascadeBrickOrigin[4];
	float4 CascadeVoxelSize;
	int4 ProbeOrigin[3];
	float4 ProbeSpacings;  // xyz = spacing in FO4 units, w = maxRayDistCapUnits
	float4 RayRotRow0;     // xyz = random 3x3 orthonormal ray rotation matrix row 0
	float4 RayRotRow1;
	float4 RayRotRow2;
	uint4 TraceParams;  // x = raysPerProbe, y = sliceIndex [0..3], z = frameIndex, w = flags (bit0=includeFoliage, bit1=forceWake)
};

Texture3D<uint> SolidBricks : register(t0);
Texture3D<uint> FoliageBricks : register(t1);
Texture3D<uint> OccupancyMip0 : register(t2);
Texture3D<uint> OccupancyMip1 : register(t3);
Texture3D<uint> OccupancyMip2 : register(t4);
Texture3D<float3> SurfaceRadiance : register(t5);
Texture2D<float4> GIProbeState : register(t6);

RWStructuredBuffer<GIRayHit> OutRayHits : register(u0);

bool GiIsWorldPosSolid(float3 a_worldPos)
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

// Traces a single DDGI probe ray through the 4-cascade hierarchical brickmap with translucent foliage pass-through.
GIRayHit TraceProbeRay(float3 a_origin, float3 a_dir, float a_maxDist, float a_spacing, bool a_includeFoliage)
{
	GIRayHit outHit;
	outHit.radiance = float3(0.0, 0.0, 0.0);
	outHit.hitDist = a_maxDist;

	// If probe currently lies inside a solid voxel, march outward to estimate backface exit distance for relocation.
	if (GiIsWorldPosSolid(a_origin)) {
		float stepDist = max(CascadeVoxelSize.x * 0.5, a_spacing * 0.08);
		float maxProbe = a_spacing * 0.75;
		for (float d = stepDist; d <= maxProbe; d += stepDist) {
			if (!GiIsWorldPosSolid(a_origin + a_dir * d)) {
				outHit.hitDist = -d;
				return outHit;
			}
		}
		outHit.hitDist = -maxProbe;
		return outHit;
	}

	float3 safeDir = float3(
		abs(a_dir.x) < 1e-6 ? (a_dir.x >= 0.0 ? 1e-6 : -1e-6) : a_dir.x,
		abs(a_dir.y) < 1e-6 ? (a_dir.y >= 0.0 ? 1e-6 : -1e-6) : a_dir.y,
		abs(a_dir.z) < 1e-6 ? (a_dir.z >= 0.0 ? 1e-6 : -1e-6) : a_dir.z);
	float3 invDir = 1.0 / safeDir;
	int3 stepSign = int3(safeDir.x >= 0.0 ? 1 : -1, safeDir.y >= 0.0 ? 1 : -1, safeDir.z >= 0.0 ? 1 : -1);
	uint wantMask = a_includeFoliage ? (kGiOccSolidBit | kGiOccFoliageBit) : kGiOccSolidBit;

	float voxSizes[4] = { CascadeVoxelSize.x, CascadeVoxelSize.y, CascadeVoxelSize.z, CascadeVoxelSize.w };
	float tWorld = 0.0;
	uint totalSteps = 0u;
	uint lastAxis = 2u;

	float3 accumRad = float3(0.0, 0.0, 0.0);
	float transmittance = 1.0;
	float firstFoliageDist = a_maxDist;

	[loop] for (uint c = 0u; c < kGiCascadeCount; ++c)
	{
		if (tWorld >= a_maxDist || totalSteps >= 64u)
			break;

		float voxSize = voxSizes[c];
		float invVoxSize = 1.0 / voxSize;
		int3 minVox = CascadeBrickOrigin[c].xyz << 2;
		int3 maxVox = minVox + int3(128, 128, 128);

		float3 posWorld = a_origin + safeDir * tWorld;
		float3 originVox = a_origin * invVoxSize;
		int3 voxel = int3(floor(posWorld * invVoxSize));
		if (any(voxel < minVox) || any(voxel >= maxVox))
			continue;

		float tVox = tWorld * invVoxSize;
		float tMaxVox = a_maxDist * invVoxSize;

		[loop] for (uint iter = 0u; iter < 48u && totalSteps < 64u; ++iter)
		{
			if (any(voxel < minVox) || any(voxel >= maxVox) || tVox >= tMaxVox)
				break;

			++totalSteps;
			int3 worldBrick = voxel >> 2;
			uint3 physBrick = GiWorldBrickToPhys(worldBrick, c);

			uint3 m2Coord = uint3(physBrick.x >> 2u, physBrick.y >> 2u, c * 8u + ((physBrick.z - c * 32u) >> 2u));
			if ((OccupancyMip2.Load(int4(m2Coord, 0)) & wantMask) == 0u) {
				GiAdvanceCell(originVox, safeDir, invDir, stepSign, 16, voxel, tVox, lastAxis);
				continue;
			}

			uint3 m1Coord = uint3(physBrick.x >> 1u, physBrick.y >> 1u, c * 16u + ((physBrick.z - c * 32u) >> 1u));
			if ((OccupancyMip1.Load(int4(m1Coord, 0)) & wantMask) == 0u) {
				GiAdvanceCell(originVox, safeDir, invDir, stepSign, 8, voxel, tVox, lastAxis);
				continue;
			}

			uint m0 = OccupancyMip0.Load(int4(physBrick, 0));
			if ((m0 & wantMask) == 0u) {
				GiAdvanceCell(originVox, safeDir, invDir, stepSign, 4, voxel, tVox, lastAxis);
				continue;
			}

			uint2 solid64 = ((m0 & kGiOccSolidBit) != 0u) ? GiLoadBrick64(SolidBricks, physBrick) : uint2(0u, 0u);
			uint2 foliage64 = (a_includeFoliage && (m0 & kGiOccFoliageBit) != 0u) ? GiLoadBrick64(FoliageBricks, physBrick) : uint2(0u, 0u);
			int3 brickMinVox = worldBrick << 2;
			int3 brickMaxVox = brickMinVox + int3(4, 4, 4);

			[loop] for (uint bStep = 0u; bStep < 12u; ++bStep)
			{
				uint3 local = uint3(voxel - brickMinVox);
				bool hitSolid = GiTestBrick64(solid64, local);
				bool hitFoliage = a_includeFoliage && GiTestBrick64(foliage64, local);
				if (hitSolid || hitFoliage) {
					float hitDistUnits = tVox * voxSize;
					float3 hitN = GiFaceNormal(lastAxis, stepSign);
					float3 hitPos = a_origin + safeDir * hitDistUnits;
					float surfSize = voxSize * 2.0;
					int3 hitSurf = int3(floor((hitPos - hitN * (0.25 * voxSize)) / surfSize));
					float3 hitRad = GiSampleSurfaceRadiance(SurfaceRadiance, hitSurf, c, hitN);

					if (hitSolid) {
						outHit.radiance = accumRad + transmittance * hitRad;
						outHit.hitDist = min(hitDistUnits, firstFoliageDist);
						return outHit;
					}

					// Translucent foliage canopy pass-through (0.30 optical density -> 0.70 transmission per leaf voxel,
					// matching porous vines & tree crowns so sunlit street/sky bounce penetrates hanging foliage naturally).
					const float kFoliageAlpha = 0.30;
					accumRad += transmittance * kFoliageAlpha * hitRad;
					firstFoliageDist = min(firstFoliageDist, hitDistUnits);
					transmittance *= (1.0 - kFoliageAlpha);
					if (transmittance < 0.12) {
						outHit.radiance = accumRad;
						outHit.hitDist = firstFoliageDist;
						return outHit;
					}
				}
				GiAdvanceCell(originVox, safeDir, invDir, stepSign, 1, voxel, tVox, lastAxis);
				if (any(voxel < brickMinVox) || any(voxel >= brickMaxVox) || tVox >= tMaxVox)
					break;
			}
		}

		tWorld = tVox * voxSize;
	}

	// Open sky miss (or partially occluded through translucent canopy): sky radiance is excluded from E_bounce
	// so 0-bounce sky remains strictly orthogonal with Skylighting x IBL.
	outHit.radiance = accumRad;
	outHit.hitDist = (transmittance < 0.99) ? lerp(firstFoliageDist, a_maxDist, transmittance) : a_maxDist;
	return outHit;
}

[numthreads(64, 1, 1)] void CS_TraceDDGIProbes(
	uint3 a_groupId : SV_GroupID,
	uint3 a_gtid : SV_GroupThreadID) {
	uint batchSlot = a_groupId.x;
	uint rayIdx = a_groupId.y * 64u + a_gtid.x;
	uint raysPerProbe = TraceParams.x;
	if (batchSlot >= kGiProbeBatchCount || rayIdx >= raysPerProbe)
		return;

	uint probeLinear = batchSlot * kGiProbeBatchStride + TraceParams.y;
	uint cascade = probeLinear / kGiProbesPerCascade;
	uint rem = probeLinear - cascade * kGiProbesPerCascade;
	uint localZ = rem / (kGiProbeDimX * kGiProbeDimY);
	uint remXY = rem - localZ * (kGiProbeDimX * kGiProbeDimY);
	uint localY = remXY / kGiProbeDimX;
	uint localX = remXY - localY * kGiProbeDimX;

	int3 worldProbe = ProbeOrigin[cascade].xyz + int3(localX, localY, localZ);
	uint3 physProbe = GiWorldProbeToPhys(worldProbe);
	uint2 atlasCoord = GiProbeAtlasCoord(physProbe, cascade);

	float4 state = GIProbeState.Load(int3(atlasCoord, 0));
	bool isInactive = (state.w > 1.5);
	bool forceWake = (TraceParams.w & 2u) != 0u;
	// Sleeping probes only wake periodically (every 32 frames) to detect newly placed/scrolled geometry.
	bool periodicWake = (((TraceParams.z >> 2u) & 7u) == (batchSlot & 7u));
	if (isInactive && !forceWake && !periodicWake)
		return;

	float spacing = GiCascadeSpacing(cascade, ProbeSpacings.xyz);
	float3 probePos = (float3(worldProbe) + 0.5) * spacing + state.xyz;

	float3 localDir = GiSphericalFibonacci(rayIdx, raysPerProbe);
	float3 rayDir = normalize(float3(
		dot(RayRotRow0.xyz, localDir),
		dot(RayRotRow1.xyz, localDir),
		dot(RayRotRow2.xyz, localDir)));

	float maxDist = min(max(spacing * 12.0, 40.0 * kGiUnitsPerMeter), ProbeSpacings.w);
	bool includeFoliage = (TraceParams.w & 1u) != 0u;

	GIRayHit hit = TraceProbeRay(probePos, rayDir, maxDist, spacing, includeFoliage);
	OutRayHits[batchSlot * kGiMaxRaysPerProbe + rayIdx] = hit;
}

#endif
