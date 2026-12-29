// SPDX-License-Identifier: GPL-3.0-only
// Reusable Hierarchical 3D DDA traversal across 4 toroidal 128^3 64-bit voxel brickmaps.
// Used directly by Phase 1 debug visualization and Phase 3 DDGI probe ray tracing.

#ifndef FO4_GI_VOXEL_TRACE_HLSLI
#define FO4_GI_VOXEL_TRACE_HLSLI

#include "FO4/GlobalIllumination/GIVoxelCommon.hlsli"

struct GIVoxelHit
{
	bool hit;
	bool isFoliage;
	float distUnits;
	float3 hitPosWorld;
	float3 hitNormal;
	uint cascade;
	uint steps;
};

// Advances an integer voxel coordinate cleanly across a cubic cell of side S (1, 4, 8, or 16 voxels).
void GiAdvanceCell(
	float3 a_originVox,
	float3 a_dir,
	float3 a_invDir,
	int3 a_stepSign,
	int a_cellSize,
	inout int3 io_voxel,
	inout float io_tVox,
	inout uint io_lastAxis)
{
	int3 cellMin = io_voxel & ~(a_cellSize - 1);
	int3 nextFace = cellMin + int3(
								  a_stepSign.x > 0 ? a_cellSize : 0,
								  a_stepSign.y > 0 ? a_cellSize : 0,
								  a_stepSign.z > 0 ? a_cellSize : 0);
	float3 tFace = (float3(nextFace) - a_originVox) * a_invDir;

	if (tFace.x <= tFace.y && tFace.x <= tFace.z) {
		io_tVox = max(tFace.x, io_tVox);
		float3 p = a_originVox + a_dir * io_tVox;
		io_voxel.x = (a_stepSign.x > 0) ? nextFace.x : (nextFace.x - 1);
		io_voxel.y = clamp(int(floor(p.y)), cellMin.y, cellMin.y + a_cellSize - 1);
		io_voxel.z = clamp(int(floor(p.z)), cellMin.z, cellMin.z + a_cellSize - 1);
		io_lastAxis = 0u;
	} else if (tFace.y <= tFace.z) {
		io_tVox = max(tFace.y, io_tVox);
		float3 p = a_originVox + a_dir * io_tVox;
		io_voxel.x = clamp(int(floor(p.x)), cellMin.x, cellMin.x + a_cellSize - 1);
		io_voxel.y = (a_stepSign.y > 0) ? nextFace.y : (nextFace.y - 1);
		io_voxel.z = clamp(int(floor(p.z)), cellMin.z, cellMin.z + a_cellSize - 1);
		io_lastAxis = 1u;
	} else {
		io_tVox = max(tFace.z, io_tVox);
		float3 p = a_originVox + a_dir * io_tVox;
		io_voxel.x = clamp(int(floor(p.x)), cellMin.x, cellMin.x + a_cellSize - 1);
		io_voxel.y = clamp(int(floor(p.y)), cellMin.y, cellMin.y + a_cellSize - 1);
		io_voxel.z = (a_stepSign.z > 0) ? nextFace.z : (nextFace.z - 1);
		io_lastAxis = 2u;
	}
}

float3 GiFaceNormal(uint a_axis, int3 a_stepSign)
{
	if (a_axis == 0u)
		return float3(-float(a_stepSign.x), 0.0, 0.0);
	if (a_axis == 1u)
		return float3(0.0, -float(a_stepSign.y), 0.0);
	return float3(0.0, 0.0, -float(a_stepSign.z));
}

// Traces a world-space ray (FO4 units) through the 4-cascade hierarchical brickmap.
GIVoxelHit TraceVoxelWorld(
	float3 a_rayOriginWorld,
	float3 a_rayDir,
	float a_maxDistUnits,
	bool a_includeFoliage,
	int4 a_cascadeBrickOrigin[4],
	float4 a_cascadeVoxelSize,  // voxelSizeUnits per cascade
	Texture3D<uint> a_solidBricks,
	Texture3D<uint> a_foliageBricks,
	Texture3D<uint> a_mip0,
	Texture3D<uint> a_mip1,
	Texture3D<uint> a_mip2)
{
	GIVoxelHit res = (GIVoxelHit)0;
	res.hit = false;
	res.distUnits = a_maxDistUnits;

	float3 safeDir = float3(
		abs(a_rayDir.x) < 1e-6 ? (a_rayDir.x >= 0.0 ? 1e-6 : -1e-6) : a_rayDir.x,
		abs(a_rayDir.y) < 1e-6 ? (a_rayDir.y >= 0.0 ? 1e-6 : -1e-6) : a_rayDir.y,
		abs(a_rayDir.z) < 1e-6 ? (a_rayDir.z >= 0.0 ? 1e-6 : -1e-6) : a_rayDir.z);
	float3 invDir = 1.0 / safeDir;
	int3 stepSign = int3(safeDir.x >= 0.0 ? 1 : -1, safeDir.y >= 0.0 ? 1 : -1, safeDir.z >= 0.0 ? 1 : -1);
	uint wantMask = a_includeFoliage ? (kGiOccSolidBit | kGiOccFoliageBit) : kGiOccSolidBit;

	float voxSizes[4] = { a_cascadeVoxelSize.x, a_cascadeVoxelSize.y, a_cascadeVoxelSize.z, a_cascadeVoxelSize.w };
	float tWorld = 0.0;
	uint totalSteps = 0u;
	uint lastAxis = 2u;

	[loop] for (uint c = 0u; c < kGiCascadeCount; ++c)
	{
		if (tWorld >= a_maxDistUnits || totalSteps >= 128u)
			break;

		float voxSize = voxSizes[c];
		float invVoxSize = 1.0 / voxSize;
		int3 minVox = a_cascadeBrickOrigin[c].xyz << 2;
		int3 maxVox = minVox + int3(128, 128, 128);

		float3 posWorld = a_rayOriginWorld + safeDir * tWorld;
		float3 originVox = a_rayOriginWorld * invVoxSize;
		int3 voxel = int3(floor(posWorld * invVoxSize));

		// Skip cascade if current point is already outside its [minVox, maxVox) domain.
		if (any(voxel < minVox) || any(voxel >= maxVox))
			continue;

		float tVox = tWorld * invVoxSize;
		float tMaxVox = a_maxDistUnits * invVoxSize;

		[loop] for (uint iter = 0u; iter < 96u && totalSteps < 128u; ++iter)
		{
			if (any(voxel < minVox) || any(voxel >= maxVox) || tVox >= tMaxVox)
				break;

			++totalSteps;
			int3 worldBrick = voxel >> 2;
			uint3 physBrick = GiWorldBrickToPhys(worldBrick, c);

			// Level 2 empty-space skip (16x16x16 voxels).
			uint3 m2Coord = uint3(physBrick.x >> 2u, physBrick.y >> 2u, c * 8u + ((physBrick.z - c * 32u) >> 2u));
			if ((a_mip2.Load(int4(m2Coord, 0)) & wantMask) == 0u) {
				GiAdvanceCell(originVox, safeDir, invDir, stepSign, 16, voxel, tVox, lastAxis);
				continue;
			}

			// Level 1 empty-space skip (8x8x8 voxels).
			uint3 m1Coord = uint3(physBrick.x >> 1u, physBrick.y >> 1u, c * 16u + ((physBrick.z - c * 32u) >> 1u));
			if ((a_mip1.Load(int4(m1Coord, 0)) & wantMask) == 0u) {
				GiAdvanceCell(originVox, safeDir, invDir, stepSign, 8, voxel, tVox, lastAxis);
				continue;
			}

			// Level 0 brick check (4x4x4 voxels).
			uint m0 = a_mip0.Load(int4(physBrick, 0));
			if ((m0 & wantMask) == 0u) {
				GiAdvanceCell(originVox, safeDir, invDir, stepSign, 4, voxel, tVox, lastAxis);
				continue;
			}

			// Occupied 4x4x4 brick: fetch 64-bit bitmask once into registers and step inside brick.
			uint2 solid64 = ((m0 & kGiOccSolidBit) != 0u) ? GiLoadBrick64(a_solidBricks, physBrick) : uint2(0u, 0u);
			uint2 foliage64 = (a_includeFoliage && (m0 & kGiOccFoliageBit) != 0u) ? GiLoadBrick64(a_foliageBricks, physBrick) : uint2(0u, 0u);
			int3 brickMinVox = worldBrick << 2;
			int3 brickMaxVox = brickMinVox + int3(4, 4, 4);

			[loop] for (uint bStep = 0u; bStep < 12u; ++bStep)
			{
				uint3 local = uint3(voxel - brickMinVox);
				bool hitSolid = GiTestBrick64(solid64, local);
				bool hitFoliage = a_includeFoliage && GiTestBrick64(foliage64, local);
				if (hitSolid || hitFoliage) {
					res.hit = true;
					res.isFoliage = !hitSolid && hitFoliage;
					res.distUnits = tVox * voxSize;
					res.hitPosWorld = a_rayOriginWorld + safeDir * res.distUnits;
					res.hitNormal = GiFaceNormal(lastAxis, stepSign);
					res.cascade = c;
					res.steps = totalSteps;
					return res;
				}
				GiAdvanceCell(originVox, safeDir, invDir, stepSign, 1, voxel, tVox, lastAxis);
				if (any(voxel < brickMinVox) || any(voxel >= brickMaxVox) || tVox >= tMaxVox)
					break;
			}
		}

		tWorld = tVox * voxSize;
	}

	res.steps = totalSteps;
	return res;
}

#endif
