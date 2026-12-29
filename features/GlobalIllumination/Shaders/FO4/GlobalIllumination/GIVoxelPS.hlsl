// SPDX-License-Identifier: GPL-3.0-only
// Atomic 64-bit occupancy brickmap writer PS (64x32x128 R32_UINT, universal D3D11 SM 5.0).

#include "FO4/GlobalIllumination/GIVoxelCommon.hlsli"

cbuffer VoxelParams : register(b1)
{
	float4 RegionMinAndVoxelSize;  // xyz = boxMinWorld, w = voxelSizeUnits
	float4 RegionMaxAndInvSize;    // xyz = boxMaxWorld, w = 1 / voxelSizeUnits
	int4 RegionMinVoxel;           // xyz = inclusive min world voxel, w = cascadeIndex
	int4 RegionMaxVoxel;           // xyz = exclusive max world voxel, w = flags (bit 0 = write foliage)
	uint4 ViewportDims;            // xyz = region voxel extent, w = maxDim (<= 128)
};

#ifdef ALPHA_TEST
Texture2D<float4> BaseTex : register(t0);
SamplerState BaseSampler : register(s0);
#endif

RWTexture3D<uint> SolidBricks : register(u1);
RWTexture3D<uint> FoliageBricks : register(u2);

struct GS_OUTPUT
{
	float4 Position: SV_Position;
	float3 WorldPos: TEXCOORD0;
	nointerpolation float3 TriMinWorld: TEXCOORD1;
	nointerpolation float3 TriMaxWorld: TEXCOORD2;
#ifdef ALPHA_TEST
	float2 TexCoord: TEXCOORD3;
	float VertexAlpha: TEXCOORD4;
	nointerpolation float AlphaRef: TEXCOORD5;
	nointerpolation uint Flags: TEXCOORD6;
#endif
};

void main(GS_OUTPUT input)
{
#ifdef ALPHA_TEST
	// Sample with negative mip bias (-2.0) to counteract coarse 64x64 voxel viewport mip-averaging
	// that otherwise wipes out sparse outer tree-canopy branches; keep >= 25% fractional leaf coverage.
	float alphaValue = BaseTex.SampleBias(BaseSampler, input.TexCoord, -2.0).w;
	if (input.Flags & 1u)
		alphaValue *= input.VertexAlpha;
	float cutoff = min(input.AlphaRef, 0.25);
	clip(alphaValue - cutoff);
#endif

	float3 pos = clamp(input.WorldPos, input.TriMinWorld, input.TriMaxWorld);
	int3 worldVoxel = int3(floor(pos * RegionMaxAndInvSize.w));
	if (any(worldVoxel < RegionMinVoxel.xyz) || any(worldVoxel >= RegionMaxVoxel.xyz))
		return;

	int3 worldBrick = worldVoxel >> 2;
	uint3 localVoxel = uint3(worldVoxel & 3);
	uint cascade = uint(RegionMinVoxel.w);
	uint3 physBrick = GiWorldBrickToPhys(worldBrick, cascade);
	uint bit = GiLocalVoxelBit(localVoxel);
	uint3 texCoord = uint3((physBrick.x << 1u) | (bit >> 5u), physBrick.y, physBrick.z);
	uint mask = 1u << (bit & 31u);

	if ((RegionMaxVoxel.w & 1) != 0)
		InterlockedOr(FoliageBricks[texCoord], mask);
	else
		InterlockedOr(SolidBricks[texCoord], mask);
}
