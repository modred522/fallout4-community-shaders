// SPDX-License-Identifier: GPL-3.0-only
// Phase 1 & 2 Voxel Brickmap + Surface Cache maintenance compute passes:
//   - CS_ClearVoxelRegion      : Clears 4x4x4 occupancy bricks + corresponding 2x2x2 surface cache cells
//   - CS_InjectTerrainVoxels   : Analytically stamps exact TESObjectLAND heightfield crust into solid bricks
//   - CS_BuildOccupancyMip0    : 32x32x128 brick occupancy mask (bit 0 = solid, bit 1 = foliage)
//   - CS_BuildOccupancyMip1    : 16x16x64 2x2x2 OR reduction
//   - CS_BuildOccupancyMip2    : 8x8x32   2x2x2 OR reduction

#include "FO4/GlobalIllumination/GIVoxelCommon.hlsli"

cbuffer MaintenanceCB : register(b0)
{
	int4 MinBrickAndCascade;     // xyz = inclusive min world brick, w = cascadeIndex
	uint4 BrickDimsAndFlags;     // xyz = brick box dims (<= 32), w = bit0 terrainValid, bit1 clearSurfaceCache
	float4 TerrainOriginAndInv;  // xy = SW world origin (FO4 units), z = invWorldSize, w = voxelSizeUnits
};

#ifdef CS_CLEAR_REGION
RWTexture3D<uint> SolidBricks : register(u0);
RWTexture3D<uint> FoliageBricks : register(u1);
RWTexture3D<unorm float4> SurfaceAlbedo : register(u2);
RWTexture3D<float3> SurfaceRadiance : register(u3);
RWTexture3D<float3> SurfaceEmissive : register(u4);

[numthreads(4, 4, 4)] void CS_ClearVoxelRegion(uint3 id : SV_DispatchThreadID) {
	if (any(id >= BrickDimsAndFlags.xyz))
		return;
	int3 worldBrick = MinBrickAndCascade.xyz + int3(id);
	uint cascade = uint(MinBrickAndCascade.w);
	uint3 phys = GiWorldBrickToPhys(worldBrick, cascade);
	uint x2 = phys.x << 1u;
	SolidBricks[uint3(x2, phys.y, phys.z)] = 0u;
	SolidBricks[uint3(x2 + 1u, phys.y, phys.z)] = 0u;
	FoliageBricks[uint3(x2, phys.y, phys.z)] = 0u;
	FoliageBricks[uint3(x2 + 1u, phys.y, phys.z)] = 0u;

	// Clear matching 2x2x2 surface cache cells so scrolled-in toroidal bricks never inherit stale history.
	if ((BrickDimsAndFlags.w & 2u) != 0u) {
		int3 baseSurf = worldBrick << 1;
		uint faceCount = GiSurfFaceCount(cascade);
		[unroll] for (int dz = 0; dz < 2; ++dz)
		{
			[unroll] for (int dy = 0; dy < 2; ++dy)
			{
				[unroll] for (int dx = 0; dx < 2; ++dx)
				{
					int3 ws = baseSurf + int3(dx, dy, dz);
					for (uint f = 0u; f < faceCount; ++f) {
						uint3 ps = GiWorldSurfToPhys(ws, cascade, f);
						SurfaceAlbedo[ps] = float4(0.0, 0.0, 0.0, 0.0);
						SurfaceRadiance[ps] = float3(0.0, 0.0, 0.0);
					}
					if (cascade < 2u) {
						SurfaceEmissive[GiWorldSurfToEmissivePhys(ws, cascade)] = float3(0.0, 0.0, 0.0);
					}
				}
			}
		}
	}
}
#endif

#ifdef CS_INJECT_TERRAIN
Texture2D<float> TerrainHeightMap : register(t0);
SamplerState LinearClamp : register(s0);
RWTexture3D<uint> SolidBricks : register(u0);

[numthreads(4, 4, 4)] void CS_InjectTerrainVoxels(uint3 id : SV_DispatchThreadID) {
	if ((BrickDimsAndFlags.w & 1u) == 0u || any(id >= BrickDimsAndFlags.xyz))
		return;

	int3 worldBrick = MinBrickAndCascade.xyz + int3(id);
	float voxelSize = TerrainOriginAndInv.w;
	// Waterproof 3-voxel solid crust below terrain surface seals steep hillsides & grazing rays.
	float crustThickness = 3.0 * voxelSize;
	int3 baseVoxel = worldBrick << 2;

	uint maskLo = 0u;
	uint maskHi = 0u;

	[unroll] for (uint ly = 0u; ly < 4u; ++ly)
	{
		float wy = (float(baseVoxel.y + int(ly)) + 0.5) * voxelSize;
		float v = (wy - TerrainOriginAndInv.y) * TerrainOriginAndInv.z;
		if (v < 0.0 || v > 1.0)
			continue;

		[unroll] for (uint lx = 0u; lx < 4u; ++lx)
		{
			float wx = (float(baseVoxel.x + int(lx)) + 0.5) * voxelSize;
			float u = (wx - TerrainOriginAndInv.x) * TerrainOriginAndInv.z;
			if (u < 0.0 || u > 1.0)
				continue;

			float landZ = TerrainHeightMap.SampleLevel(LinearClamp, float2(u, v), 0);
			if (landZ < -1.0e7)
				continue;

			[unroll] for (uint lz = 0u; lz < 4u; ++lz)
			{
				float wz = (float(baseVoxel.z + int(lz)) + 0.5) * voxelSize;
				if (wz <= landZ + 0.25 * voxelSize && wz >= landZ - crustThickness) {
					uint bit = GiLocalVoxelBit(uint3(lx, ly, lz));
					if (bit < 32u)
						maskLo |= (1u << bit);
					else
						maskHi |= (1u << (bit - 32u));
				}
			}
		}
	}

	if ((maskLo | maskHi) == 0u)
		return;

	uint3 phys = GiWorldBrickToPhys(worldBrick, uint(MinBrickAndCascade.w));
	uint x2 = phys.x << 1u;
	if (maskLo != 0u)
		InterlockedOr(SolidBricks[uint3(x2, phys.y, phys.z)], maskLo);
	if (maskHi != 0u)
		InterlockedOr(SolidBricks[uint3(x2 + 1u, phys.y, phys.z)], maskHi);
}
#endif

#ifdef CS_BUILD_MIP0
Texture3D<uint> SolidBricks : register(t0);
Texture3D<uint> FoliageBricks : register(t1);
RWTexture3D<uint> OutMip0 : register(u0);

[numthreads(4, 4, 4)] void CS_BuildOccupancyMip0(uint3 id : SV_DispatchThreadID) {
	if (id.x >= 32u || id.y >= 32u || id.z >= 128u)
		return;
	uint x2 = id.x << 1u;
	uint sLo = SolidBricks.Load(int4(x2, id.y, id.z, 0));
	uint sHi = SolidBricks.Load(int4(x2 + 1u, id.y, id.z, 0));
	uint fLo = FoliageBricks.Load(int4(x2, id.y, id.z, 0));
	uint fHi = FoliageBricks.Load(int4(x2 + 1u, id.y, id.z, 0));
	uint flags = ((sLo | sHi) != 0u ? kGiOccSolidBit : 0u) | ((fLo | fHi) != 0u ? kGiOccFoliageBit : 0u);
	OutMip0[id] = flags;
}
#endif

#ifdef CS_BUILD_MIP1
Texture3D<uint> InMip0 : register(t0);
RWTexture3D<uint> OutMip1 : register(u0);

[numthreads(4, 4, 4)] void CS_BuildOccupancyMip1(uint3 id : SV_DispatchThreadID) {
	if (id.x >= 16u || id.y >= 16u || id.z >= 64u)
		return;
	uint cascade = id.z >> 4u;
	uint localZ = id.z & 15u;
	uint3 base = uint3(id.x << 1u, id.y << 1u, cascade * 32u + (localZ << 1u));
	uint acc = 0u;
	[unroll] for (uint dz = 0u; dz < 2u; ++dz)
	{
		[unroll] for (uint dy = 0u; dy < 2u; ++dy)
		{
			[unroll] for (uint dx = 0u; dx < 2u; ++dx)
			{
				acc |= InMip0.Load(int4(base + uint3(dx, dy, dz), 0));
			}
		}
	}
	OutMip1[id] = acc;
}
#endif

#ifdef CS_BUILD_MIP2
Texture3D<uint> InMip1 : register(t0);
RWTexture3D<uint> OutMip2 : register(u0);

[numthreads(4, 4, 4)] void CS_BuildOccupancyMip2(uint3 id : SV_DispatchThreadID) {
	if (id.x >= 8u || id.y >= 8u || id.z >= 32u)
		return;
	uint cascade = id.z >> 3u;
	uint localZ = id.z & 7u;
	uint3 base = uint3(id.x << 1u, id.y << 1u, cascade * 16u + (localZ << 1u));
	uint acc = 0u;
	[unroll] for (uint dz = 0u; dz < 2u; ++dz)
	{
		[unroll] for (uint dy = 0u; dy < 2u; ++dy)
		{
			[unroll] for (uint dx = 0u; dx < 2u; ++dx)
			{
				acc |= InMip1.Load(int4(base + uint3(dx, dy, dz), 0));
			}
		}
	}
	OutMip2[id] = acc;
}
#endif

#ifdef CS_BUILD_DENSITY_MIPS
Texture3D<uint> SolidBricks : register(t0);
RWTexture3D<unorm float> OutDensityMip0 : register(u0);
RWTexture3D<unorm float> OutDensityMip1 : register(u1);
RWTexture3D<unorm float> OutDensityMip2 : register(u2);

groupshared uint2 gs_brickWords;
groupshared float gs_d0[64];
groupshared float gs_d1[8];

// Builds Mip0 (128^3), Mip1 (64^3), and Mip2 (32^3) of one cascade's toroidal R8_UNORM solid density
// texture in a single 4x4x4-brick workgroup dispatch (zero SRV/UAV resource hazard, zero scratch VRAM).
[numthreads(4, 4, 4)] void CS_BuildDensityMips(
	uint3 a_groupId : SV_GroupID,
	uint3 a_gtid : SV_GroupThreadID,
	uint a_gidx : SV_GroupIndex) {
	const uint cascade = uint(MinBrickAndCascade.w);
	if (a_gidx == 0u) {
		const uint3 physBrick = uint3(a_groupId.x, a_groupId.y, cascade * kGiBrickGridDim + a_groupId.z);
		gs_brickWords = GiLoadBrick64(SolidBricks, physBrick);
	}
	GroupMemoryBarrierWithGroupSync();

	const bool solid = GiTestBrick64(gs_brickWords, a_gtid);
	const float d0 = solid ? 1.0 : 0.0;
	const uint3 p0 = (a_groupId << 2u) + a_gtid;
	OutDensityMip0[p0] = d0;
	gs_d0[a_gtid.x | (a_gtid.y << 2u) | (a_gtid.z << 4u)] = d0;
	GroupMemoryBarrierWithGroupSync();

	if (a_gtid.x < 2u && a_gtid.y < 2u && a_gtid.z < 2u) {
		const uint3 b = a_gtid << 1u;
		float sum = 0.0;
		[unroll] for (uint dz = 0u; dz < 2u; ++dz)
		{
			[unroll] for (uint dy = 0u; dy < 2u; ++dy)
			{
				[unroll] for (uint dx = 0u; dx < 2u; ++dx)
				{
					sum += gs_d0[(b.x + dx) | ((b.y + dy) << 2u) | ((b.z + dz) << 4u)];
				}
			}
		}
		// Crassin 2011 directional wall-opacity preservation: 1-voxel flat walls (4/8 = 0.50) boost to 0.675
		// so thin interior walls remain opaque at Mip1/Mip2 while corners and props keep soft penumbras.
		const float d1 = saturate((sum * 0.125) * 1.35);
		OutDensityMip1[(a_groupId << 1u) + a_gtid] = d1;
		gs_d1[a_gtid.x | (a_gtid.y << 1u) | (a_gtid.z << 2u)] = d1;
	}
	GroupMemoryBarrierWithGroupSync();

	if (a_gidx == 0u) {
		float sum2 = 0.0;
		[unroll] for (uint i = 0u; i < 8u; ++i)
			sum2 += gs_d1[i];
		OutDensityMip2[a_groupId] = saturate((sum2 * 0.125) * 1.35);
	}
}
#endif
