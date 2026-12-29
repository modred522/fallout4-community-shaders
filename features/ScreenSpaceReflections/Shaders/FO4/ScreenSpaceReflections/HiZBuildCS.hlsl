// Conservative Min-Depth Hi-Z Pyramid Builder (Uludag 2014 / FidelityFX SPD).
// Hi-Z mip 0 is padded to a multiple of 64 (2^6) with far depth 1.0 outside RenderDim so every mip 0..6
// has exact power-of-two block coverage with zero odd-dimension drift.

#include "FO4/ScreenSpaceReflections/SSRCommon.hlsli"

Texture2D<float> SrcDepth : register(t0);

RWTexture2D<float> OutMip0 : register(u0);
RWTexture2D<float> OutMip1 : register(u1);
RWTexture2D<float> OutMip2 : register(u2);
RWTexture2D<float> OutMip3 : register(u3);
RWTexture2D<float> OutMip3Staging : register(u4);

groupshared float gsDepth[8][8];

[numthreads(8, 8, 1)]
void CS_HiZBuild03(uint2 dtid : SV_DispatchThreadID, uint2 gtid : SV_GroupThreadID, uint2 gid : SV_GroupID)
{
	uint2 allocDim = PassDims.xy;
	uint2 activeDim = uint2(RenderDim.xy);
	float d0 = 1.0;
	if (all(dtid < activeDim)) {
		d0 = SrcDepth.Load(int3(dtid, 0));
		// Guard against NaN/Inf depth values.
		d0 = (isnan(d0) || isinf(d0)) ? 1.0 : saturate(d0);
	}
	if (all(dtid < allocDim))
		OutMip0[dtid] = d0;

	gsDepth[gtid.y][gtid.x] = d0;
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 1u) == 0u)) {
		float d1 = min(
			min(d0, gsDepth[gtid.y][gtid.x + 1u]),
			min(gsDepth[gtid.y + 1u][gtid.x], gsDepth[gtid.y + 1u][gtid.x + 1u]));
		if (all((dtid >> 1u) < (allocDim >> 1u)))
			OutMip1[dtid >> 1u] = d1;
		gsDepth[gtid.y][gtid.x] = d1;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 3u) == 0u)) {
		float d2 = min(
			min(gsDepth[gtid.y][gtid.x], gsDepth[gtid.y][gtid.x + 2u]),
			min(gsDepth[gtid.y + 2u][gtid.x], gsDepth[gtid.y + 2u][gtid.x + 2u]));
		if (all((dtid >> 2u) < (allocDim >> 2u)))
			OutMip2[dtid >> 2u] = d2;
		gsDepth[gtid.y][gtid.x] = d2;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all(gtid == 0u)) {
		float d3 = min(
			min(gsDepth[0][0], gsDepth[0][4]),
			min(gsDepth[4][0], gsDepth[4][4]));
		if (all(gid < (allocDim >> 3u))) {
			OutMip3[gid] = d3;
			OutMip3Staging[gid] = d3;
		}
	}
}

[numthreads(8, 8, 1)]
void CS_HiZBuild46(uint2 dtid : SV_DispatchThreadID, uint2 gtid : SV_GroupThreadID, uint2 gid : SV_GroupID)
{
	// SrcDepth is OutMip3Staging (separate resource -> zero D3D11 SRV/UAV hazard).
	// PassDims.xy holds mip 3 dimensions (HiZAllocDim >> 3).
	uint2 mip3Dim = PassDims.xy;
	float d3 = all(dtid < mip3Dim) ? SrcDepth.Load(int3(dtid, 0)) : 1.0;

	gsDepth[gtid.y][gtid.x] = d3;
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 1u) == 0u)) {
		float d4 = min(
			min(d3, gsDepth[gtid.y][gtid.x + 1u]),
			min(gsDepth[gtid.y + 1u][gtid.x], gsDepth[gtid.y + 1u][gtid.x + 1u]));
		if (all((dtid >> 1u) < (mip3Dim >> 1u)))
			OutMip0[dtid >> 1u] = d4;
		gsDepth[gtid.y][gtid.x] = d4;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 3u) == 0u)) {
		float d5 = min(
			min(gsDepth[gtid.y][gtid.x], gsDepth[gtid.y][gtid.x + 2u]),
			min(gsDepth[gtid.y + 2u][gtid.x], gsDepth[gtid.y + 2u][gtid.x + 2u]));
		if (all((dtid >> 2u) < (mip3Dim >> 2u)))
			OutMip1[dtid >> 2u] = d5;
		gsDepth[gtid.y][gtid.x] = d5;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all(gtid == 0u)) {
		float d6 = min(
			min(gsDepth[0][0], gsDepth[0][4]),
			min(gsDepth[4][0], gsDepth[4][4]));
		if (all(gid < (mip3Dim >> 3u)))
			OutMip2[gid] = d6;
	}
}
