// SPDX-License-Identifier: GPL-3.0-only
// Phase 1 & 2: Hierarchical 4-cascade 128^3 64-bit Occupancy Brickmap + 6-face Anisotropic Surface Cache helpers.
// All world distances are parameterized in physical meters (1 m = 70 FO4 units).

#ifndef FO4_GI_VOXEL_COMMON_HLSLI
#define FO4_GI_VOXEL_COMMON_HLSLI

static const uint kGiCascadeCount = 4u;
static const uint kGiGridDim = 128u;
static const uint kGiBrickSize = 4u;
static const uint kGiBrickGridDim = 32u;  // 128 / 4
static const uint kGiBrickMask = 31u;     // kGiBrickGridDim - 1
static const float kGiUnitsPerMeter = 70.0;
static const float kGiMetersPerUnit = 1.0 / 70.0;

// Phase 2 Surface Cache: 64^3 surface cells per cascade (1 surface cell = 2x2x2 occupancy voxels).
// L0 (0.8 m) and L1 (1.6 m) store 6 directional faces (+X,-X,+Y,-Y,+Z,-Z) to prevent thin-wall light leaks;
// L2 (3.2 m) and L3 (6.4 m) store 1 isotropic slice each -> 6 + 6 + 1 + 1 = 14 slices stacked in 64x64x896 Texture3D.
static const uint kGiSurfGridDim = 64u;
static const uint kGiSurfMask = 63u;
static const uint kGiSurfTotalSlices = 14u;

// Occupancy mip flags packed in R8_UINT:
static const uint kGiOccSolidBit = 1u << 0;
static const uint kGiOccFoliageBit = 1u << 1;

// Maps an arbitrary signed world brick coordinate to toroidal physical 3D texture coords
// in [0..31]^3, stacked vertically by cascadeIndex * 32.
uint3 GiWorldBrickToPhys(int3 a_worldBrick, uint a_cascade)
{
	uint3 wrapped = uint3(asuint(a_worldBrick) & kGiBrickMask);
	return uint3(wrapped.x, wrapped.y, a_cascade * kGiBrickGridDim + wrapped.z);
}

// Local voxel [0..3]^3 bit index inside a 4x4x4 = 64-bit brick (two 32-bit words).
uint GiLocalVoxelBit(uint3 a_localVoxel)
{
	return a_localVoxel.x | (a_localVoxel.y << 2u) | (a_localVoxel.z << 4u);
}

// Loads the 64-bit occupancy word pair (lo = lz 0..1, hi = lz 2..3) for one physical brick.
uint2 GiLoadBrick64(Texture3D<uint> a_bricks, uint3 a_physBrick)
{
	uint x2 = a_physBrick.x << 1u;
	uint lo = a_bricks.Load(int4(x2, a_physBrick.y, a_physBrick.z, 0));
	uint hi = a_bricks.Load(int4(x2 + 1u, a_physBrick.y, a_physBrick.z, 0));
	return uint2(lo, hi);
}

bool GiTestBrick64(uint2 a_words, uint3 a_localVoxel)
{
	uint bit = GiLocalVoxelBit(a_localVoxel);
	uint word = (bit >= 32u) ? a_words.y : a_words.x;
	return (word & (1u << (bit & 31u))) != 0u;
}

// Tests whether any voxel inside the 2x2x2 sub-cell (a_subCell in [0..1]^3) of a 4x4x4 brick is occupied.
uint GiExtractSubVoxelMask(uint2 a_words, uint3 a_subCell)
{
	uint word = (a_subCell.z != 0u) ? a_words.y : a_words.x;
	uint xMask = (a_subCell.x != 0u) ? 0x0Cu : 0x03u;
	uint sliceMask = xMask | (xMask << 4u);
	if (a_subCell.y != 0u)
		sliceMask <<= 8u;
	uint fullMask = sliceMask | (sliceMask << 16u);
	return word & fullMask;
}

uint GiSurfFaceCount(uint a_cascade)
{
	return (a_cascade < 2u) ? 6u : 1u;
}

uint GiSurfSliceIndex(uint a_cascade, uint a_face)
{
	if (a_cascade == 0u)
		return a_face;
	if (a_cascade == 1u)
		return 6u + a_face;
	return 10u + a_cascade;  // cascade 2 -> 12, cascade 3 -> 13
}

uint3 GiWorldSurfToPhys(int3 a_worldSurf, uint a_cascade, uint a_face)
{
	uint3 wrapped = uint3(asuint(a_worldSurf) & kGiSurfMask);
	return uint3(wrapped.x, wrapped.y, GiSurfSliceIndex(a_cascade, a_face) * kGiSurfGridDim + wrapped.z);
}

// L0 & L1 isotropic emissive texture (64x64x128 R11G11B10_FLOAT).
uint3 GiWorldSurfToEmissivePhys(int3 a_worldSurf, uint a_cascade)
{
	uint3 wrapped = uint3(asuint(a_worldSurf) & kGiSurfMask);
	return uint3(wrapped.x, wrapped.y, a_cascade * kGiSurfGridDim + wrapped.z);
}

float3 GiFaceNormal(uint a_face)
{
	if (a_face == 0u)
		return float3(1.0, 0.0, 0.0);
	if (a_face == 1u)
		return float3(-1.0, 0.0, 0.0);
	if (a_face == 2u)
		return float3(0.0, 1.0, 0.0);
	if (a_face == 3u)
		return float3(0.0, -1.0, 0.0);
	if (a_face == 4u)
		return float3(0.0, 0.0, 1.0);
	return float3(0.0, 0.0, -1.0);
}

uint GiNormalToDominantFace(float3 a_n)
{
	float3 a = abs(a_n);
	if (a.x >= a.y && a.x >= a.z)
		return (a_n.x >= 0.0) ? 0u : 1u;
	if (a.y >= a.z)
		return (a_n.y >= 0.0) ? 2u : 3u;
	return (a_n.z >= 0.0) ? 4u : 5u;
}

// UE 5.6 Lumen SurfaceCache sqrt-packing (LumenSurfaceCache.ush:38): 16x better precision in dark linear albedos.
float3 GiEncodeAlbedo(float3 a_linearAlbedo)
{
	return sqrt(saturate(a_linearAlbedo));
}

float3 GiDecodeAlbedo(float3 a_encodedAlbedo)
{
	return a_encodedAlbedo * a_encodedAlbedo;
}

// Directional N^2-weighted radiance lookup from 6-face L0/L1 (or isotropic L2/L3) surface cache.
// For axis-aligned DDA hit normals, executes strictly 1 texture load with zero opposite-face light leak.
float3 GiSampleSurfaceRadiance(Texture3D<float3> a_radianceTex, int3 a_worldSurf, uint a_cascade, float3 a_normal)
{
	if (a_cascade >= 2u) {
		return a_radianceTex.Load(int4(GiWorldSurfToPhys(a_worldSurf, a_cascade, 0u), 0));
	}
	float3 w = a_normal * a_normal;
	float wSum = max(w.x + w.y + w.z, 1e-5);
	w /= wSum;
	float3 acc = 0.0;
	if (w.x > 1e-4) {
		uint fx = (a_normal.x >= 0.0) ? 0u : 1u;
		acc += w.x * a_radianceTex.Load(int4(GiWorldSurfToPhys(a_worldSurf, a_cascade, fx), 0));
	}
	if (w.y > 1e-4) {
		uint fy = (a_normal.y >= 0.0) ? 2u : 3u;
		acc += w.y * a_radianceTex.Load(int4(GiWorldSurfToPhys(a_worldSurf, a_cascade, fy), 0));
	}
	if (w.z > 1e-4) {
		uint fz = (a_normal.z >= 0.0) ? 4u : 5u;
		acc += w.z * a_radianceTex.Load(int4(GiWorldSurfToPhys(a_worldSurf, a_cascade, fz), 0));
	}
	return acc;
}

// Directional N^2-weighted linear albedo + confidence lookup (xyz = linear albedo, w = confidence).
float4 GiSampleSurfaceAlbedo(Texture3D<float4> a_albedoTex, int3 a_worldSurf, uint a_cascade, float3 a_normal)
{
	if (a_cascade >= 2u) {
		float4 s = a_albedoTex.Load(int4(GiWorldSurfToPhys(a_worldSurf, a_cascade, 0u), 0));
		return float4(GiDecodeAlbedo(s.rgb), s.a);
	}
	float3 w = a_normal * a_normal;
	float wSum = max(w.x + w.y + w.z, 1e-5);
	w /= wSum;
	float4 acc = 0.0;
	if (w.x > 1e-4) {
		uint fx = (a_normal.x >= 0.0) ? 0u : 1u;
		float4 s = a_albedoTex.Load(int4(GiWorldSurfToPhys(a_worldSurf, a_cascade, fx), 0));
		acc += w.x * float4(GiDecodeAlbedo(s.rgb), s.a);
	}
	if (w.y > 1e-4) {
		uint fy = (a_normal.y >= 0.0) ? 2u : 3u;
		float4 s = a_albedoTex.Load(int4(GiWorldSurfToPhys(a_worldSurf, a_cascade, fy), 0));
		acc += w.y * float4(GiDecodeAlbedo(s.rgb), s.a);
	}
	if (w.z > 1e-4) {
		uint fz = (a_normal.z >= 0.0) ? 4u : 5u;
		float4 s = a_albedoTex.Load(int4(GiWorldSurfToPhys(a_worldSurf, a_cascade, fz), 0));
		acc += w.z * float4(GiDecodeAlbedo(s.rgb), s.a);
	}
	return acc;
}

#endif
