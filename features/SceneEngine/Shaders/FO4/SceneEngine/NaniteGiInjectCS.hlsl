// SPDX-License-Identifier: GPL-3.0-only
// Phase G3b: Event-Driven 360-Degree Distant .snan -> GlobalIllumination Brickmap & Surface Cache Injector.
// Runs strictly when GlobalIllumination updates dirty/scrolled voxel regions (0.00 ms/frame steady state):
//   1. Stamps coarse .snan root-LOD occupancy into SolidBricks/FoliageBricks for unloaded exterior cells
//      (outer L2/L3 146-205 m ring) and child-world parent skylines (e.g. DiamondCity outside skyscrapers).
//   2. Pre-seeds unseen 6-face SurfaceAlbedo (strictly when prev.a < 0.05) with each .snan material's real
//      baked linear mean albedo so behind-camera & off-screen walls bounce true brick/foliage color on frame 1
//      while never overwriting live screen-space G-Buffer SurfaceInject data.

#include "FO4/GlobalIllumination/GIVoxelCommon.hlsli"

struct SnanMesh
{
	float4 LocalSphere;
	uint FirstGroup;
	uint GroupCount;
	uint Flags;
	uint Pad0;
};

struct SnanClusterGroup
{
	float4 BoundSphere;
	float ClusterError;
	float ParentError;
	uint FirstCluster;
	uint ClusterCount;
};

struct SnanCluster
{
	float4 BoundSphere;
	uint PackedCone;
	uint FirstVertex;
	uint FirstTriByte;
	uint TriCountMatFlags;  // [0..7]=triCount, [8..15]=ClusterFlags, [16..31]=materialId
};

struct SnanVertex
{
	uint PosXY;
	uint PosZAndNormal;
	uint PackedUV;
	uint ColorAndFlags;
};

struct SnanMaterial
{
	float4 BaseColor;  // xyz = baked linear mean albedo, w = alphaTestRef
	float Roughness;
	float Metallic;
	float AO;
	float FoliageSubsurface;
	uint SlicesPacked;
	uint FlagsAndPad;
	float2 UvScale;
};

struct SnanInstance
{
	float4 Row0;
	float4 Row1;
	float4 Row2;
	float4 WorldSphere;
	uint MeshId;
	uint CellPacked;
	float UniformScale;
	uint Flags;
};

static const uint kInstFoliage = 1u << 0;
static const uint kClusterFoliage = 1u << 2;
static const uint kMatFoliage = 1u << 2;

cbuffer GiInjectCB : register(b0)
{
	float4 RegionMinAndVoxelSize;  // xyz = active-world boxMin, w = voxelSizeUnits
	float4 RegionMaxAndInvSize;    // xyz = active-world boxMax, w = 1 / voxelSizeUnits
	int4 RegionMinVoxel;           // xyz = inclusive min world voxel, w = cascadeIndex [0..3]
	int4 RegionMaxVoxel;           // xyz = exclusive max world voxel, w = flags (bit0=childSkyline, bit1=writeOcc, bit2=writeAlbedo, bit3=includeFoliage)
	float4 WorldOffsetAndCount;    // xyz = parentWorldOffset (active = parent - offset), w = asfloat(instanceCount)
};

StructuredBuffer<SnanInstance> Instances : register(t0);
StructuredBuffer<SnanMesh> Meshes : register(t1);
StructuredBuffer<SnanClusterGroup> Groups : register(t2);
StructuredBuffer<SnanCluster> Clusters : register(t3);
Texture2D<uint4> Vertices : register(t4);
Texture2D<uint4> TriIndices : register(t5);
StructuredBuffer<SnanMaterial> Materials : register(t6);
StructuredBuffer<uint> LoadedCellMask : register(t7);

RWTexture3D<uint> SolidBricks : register(u0);
RWTexture3D<uint> FoliageBricks : register(u1);
RWTexture3D<unorm float4> SurfaceAlbedo : register(u2);

bool IsCellLoaded(uint a_cellPacked)
{
	uint cx = a_cellPacked & 0xFFu;
	uint cy = (a_cellPacked >> 16u) & 0xFFu;
	uint bitIdx = (cy << 8u) | cx;
	return (LoadedCellMask[bitIdx >> 5u] & (1u << (bitIdx & 31u))) != 0u;
}

float3 UnpackLocalPos(SnanCluster a_cl, SnanVertex a_v)
{
	float3 q = float3(
				   float(a_v.PosXY & 0xFFFFu),
				   float(a_v.PosXY >> 16u),
				   float(a_v.PosZAndNormal & 0xFFFFu)) *
	           (1.0 / 65535.0);
	return (a_cl.BoundSphere.xyz - a_cl.BoundSphere.w) + q * (2.0 * a_cl.BoundSphere.w);
}

SnanVertex LoadSnanVertex(uint a_idx)
{
	uint4 raw = Vertices.Load(int3(int(a_idx & 4095u), int(a_idx >> 12u), 0));
	SnanVertex v;
	v.PosXY = raw.x;
	v.PosZAndNormal = raw.y;
	v.PackedUV = raw.z;
	v.ColorAndFlags = raw.w;
	return v;
}

uint LoadLocalVertexIndex(uint a_firstTriByte, uint a_vertIdx)
{
	uint byteAddr = a_firstTriByte + a_vertIdx;
	uint wordIdx = byteAddr >> 2u;
	uint texIdx = wordIdx >> 2u;
	uint4 q = TriIndices.Load(int3(int(texIdx & 2047u), int(texIdx >> 11u), 0));
	uint lane = wordIdx & 3u;
	uint word = (lane == 0u) ? q.x : ((lane == 1u) ? q.y : ((lane == 2u) ? q.z : q.w));
	return (word >> ((byteAddr & 3u) * 8u)) & 0xFFu;
}

void StampPoint(float3 a_activeWorldPos, float3 a_normalWS, float3 a_albedoLin, bool a_isFoliage, bool a_writeOcc, bool a_writeAlbedo)
{
	int3 worldVoxel = int3(floor(a_activeWorldPos * RegionMaxAndInvSize.w));
	if (any(worldVoxel < RegionMinVoxel.xyz) || any(worldVoxel >= RegionMaxVoxel.xyz))
		return;

	uint cascade = uint(RegionMinVoxel.w);
	if (a_writeOcc) {
		int3 worldBrick = worldVoxel >> 2;
		uint3 localVoxel = uint3(worldVoxel & 3);
		uint3 physBrick = GiWorldBrickToPhys(worldBrick, cascade);
		uint bit = GiLocalVoxelBit(localVoxel);
		uint3 texCoord = uint3((physBrick.x << 1u) | (bit >> 5u), physBrick.y, physBrick.z);
		uint mask = 1u << (bit & 31u);
		if (a_isFoliage)
			InterlockedOr(FoliageBricks[texCoord], mask);
		else
			InterlockedOr(SolidBricks[texCoord], mask);
	}

	if (a_writeAlbedo) {
		int3 worldSurf = worldVoxel >> 1;
		uint face = (cascade < 2u) ? GiNormalToDominantFace(a_normalWS) : 0u;
		uint3 physSurf = GiWorldSurfToPhys(worldSurf, cascade, face);
		// Strictly seed unseen surfaces (prev.a < 0.05) with low confidence (0.22) so live G-Buffer
		// SurfaceInject immediately takes precedence once a wall enters the camera frustum.
		if (SurfaceAlbedo[physSurf].a < 0.05) {
			SurfaceAlbedo[physSurf] = float4(GiEncodeAlbedo(a_albedoLin), 0.22);
		}
		if (cascade < 2u && a_isFoliage) {
			uint oppFace = face ^ 1u;
			uint3 oppPhys = GiWorldSurfToPhys(worldSurf, cascade, oppFace);
			if (SurfaceAlbedo[oppPhys].a < 0.05) {
				SurfaceAlbedo[oppPhys] = float4(GiEncodeAlbedo(a_albedoLin), 0.22);
			}
		}
	}
}

[numthreads(64, 1, 1)] void CS_NaniteGiInject(uint a_instIdx : SV_DispatchThreadID) {
	uint instCount = asuint(WorldOffsetAndCount.w);
	if (a_instIdx >= instCount)
		return;

	SnanInstance inst = Instances[a_instIdx];
	float r = inst.WorldSphere.w;
	if (r <= 0.0)
		return;

	float3 activeCenter = inst.WorldSphere.xyz - WorldOffsetAndCount.xyz;
	if (any(activeCenter + r < RegionMinAndVoxelSize.xyz) || any(activeCenter - r > RegionMaxAndInvSize.xyz))
		return;

	uint flags = uint(RegionMaxVoxel.w);
	bool isChildSkyline = (flags & 1u) != 0u;
	bool wantOcc = (flags & 2u) != 0u;
	bool wantAlbedo = (flags & 4u) != 0u;
	bool includeFoliage = (flags & 8u) != 0u;

	bool instFoliage = (inst.Flags & kInstFoliage) != 0u;
	if (instFoliage && !includeFoliage)
		return;

	// Only write brick occupancy for cells NOT already voxelized by near-field OccluderScene
	// (fills outer 146-205 m L2/L3 ring and 100% of outside-wall skyscrapers in child worlds like DiamondCity!).
	bool cellLoaded = IsCellLoaded(inst.CellPacked);
	bool writeOcc = wantOcc && (isChildSkyline || !cellLoaded);
	bool writeAlbedo = wantAlbedo;
	if (!writeOcc && !writeAlbedo)
		return;

	SnanMesh mesh = Meshes[inst.MeshId];
	if (mesh.GroupCount == 0u)
		return;

	// Use coarsest root group (1-3 clusters per building) for ultra-fast event-driven GI injection.
	SnanClusterGroup grp = Groups[mesh.FirstGroup + mesh.GroupCount - 1u];
	uint clEnd = grp.FirstCluster + min(grp.ClusterCount, 6u);

	float voxSize = RegionMinAndVoxelSize.w;
	float invVox = RegionMaxAndInvSize.w;

	for (uint ci = grp.FirstCluster; ci < clEnd; ++ci) {
		SnanCluster cl = Clusters[ci];
		uint triCount = min(cl.TriCountMatFlags & 0xFFu, 64u);
		uint clFlags = (cl.TriCountMatFlags >> 8u) & 0xFFu;
		uint matId = (cl.TriCountMatFlags >> 16u) & 0xFFFFu;
		SnanMaterial mat = Materials[matId];
		bool isFoliage = instFoliage || ((clFlags & kClusterFoliage) != 0u) || ((mat.FlagsAndPad & kMatFoliage) != 0u);
		if (isFoliage && !includeFoliage)
			continue;

		// Energy-conserving diffuse albedo (conductors -> 0 diffuse bounce).
		float3 albedoLin = clamp(mat.BaseColor.rgb, 0.02, 0.78) * (1.0 - saturate(mat.Metallic));

		for (uint t = 0u; t < triCount; ++t) {
			uint i0 = LoadLocalVertexIndex(cl.FirstTriByte, t * 3u + 0u);
			uint i1 = LoadLocalVertexIndex(cl.FirstTriByte, t * 3u + 1u);
			uint i2 = LoadLocalVertexIndex(cl.FirstTriByte, t * 3u + 2u);

			float3 lp0 = UnpackLocalPos(cl, LoadSnanVertex(cl.FirstVertex + i0));
			float3 lp1 = UnpackLocalPos(cl, LoadSnanVertex(cl.FirstVertex + i1));
			float3 lp2 = UnpackLocalPos(cl, LoadSnanVertex(cl.FirstVertex + i2));

			float3 wp0 = float3(dot(inst.Row0.xyz, lp0) + inst.Row0.w, dot(inst.Row1.xyz, lp0) + inst.Row1.w, dot(inst.Row2.xyz, lp0) + inst.Row2.w) - WorldOffsetAndCount.xyz;
			float3 wp1 = float3(dot(inst.Row0.xyz, lp1) + inst.Row0.w, dot(inst.Row1.xyz, lp1) + inst.Row1.w, dot(inst.Row2.xyz, lp1) + inst.Row2.w) - WorldOffsetAndCount.xyz;
			float3 wp2 = float3(dot(inst.Row0.xyz, lp2) + inst.Row0.w, dot(inst.Row1.xyz, lp2) + inst.Row1.w, dot(inst.Row2.xyz, lp2) + inst.Row2.w) - WorldOffsetAndCount.xyz;

			float3 tMin = min(wp0, min(wp1, wp2));
			float3 tMax = max(wp0, max(wp1, wp2));
			if (any(tMax < RegionMinAndVoxelSize.xyz) || any(tMin > RegionMaxAndInvSize.xyz))
				continue;

			float3 e1 = wp1 - wp0;
			float3 e2 = wp2 - wp0;
			float3 rawN = cross(e1, e2);
			float nLen = length(rawN);
			float3 nWS = (nLen > 1e-4) ? (rawN / nLen) : float3(0.0, 0.0, 1.0);

			// Subdivide large architectural triangles along barycentric lattice (up to 4x4) to keep walls waterproof.
			float maxEdgeVox = max(length(e1), max(length(e2), length(wp2 - wp1))) * invVox;
			uint steps = (uint)clamp(ceil(maxEdgeVox * 0.75), 1.0, 4.0);
			if (steps == 1u) {
				StampPoint((wp0 + wp1 + wp2) * (1.0 / 3.0), nWS, albedoLin, isFoliage, writeOcc, writeAlbedo);
			} else {
				float invS = 1.0 / float(steps);
				for (uint iu = 0u; iu <= steps; ++iu) {
					float u = float(iu) * invS;
					for (uint iv = 0u; iv + iu <= steps; ++iv) {
						float v = float(iv) * invS;
						float3 p = wp0 + e1 * u + e2 * v;
						StampPoint(p, nWS, albedoLin, isFoliage, writeOcc, writeAlbedo);
					}
				}
			}
		}
	}
}
