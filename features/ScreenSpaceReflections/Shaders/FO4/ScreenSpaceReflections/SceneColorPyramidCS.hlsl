// Pass 0 (PreImagespace): Snapshots the completed linear HDR scene color (kMain, including opaque + sky +
// volumetric clouds + 3D lightning + water + alpha) into a 6-mip Karis luma-weighted pyramid (Jimenez 2014 /
// Stachowiak 2015) alongside full-resolution PrevLinearDepth (meters, R16F) for Frame N+1 deferred SSR.
// Translucency builds the picture behind rough glass with the same passes and PYRAMID_KEEP_ENERGY.

#include "FO4/ScreenSpaceReflections/SSRCommon.hlsli"

Texture2D<float4> SrcMainColor : register(t0);
Texture2D<float> SrcCanonicalDepth : register(t1);

RWTexture2D<float3> OutColorMip0 : register(u0);
RWTexture2D<float3> OutColorMip1 : register(u1);
RWTexture2D<float3> OutColorMip2 : register(u2);
RWTexture2D<float3> OutColorMip3 : register(u3);
RWTexture2D<float3> OutColorMip3Staging : register(u4);
RWTexture2D<float> OutPrevLinearDepth : register(u5);

groupshared float3 gsColor[8][8];

float3 KarisAverage2x2(float3 c00, float3 c10, float3 c01, float3 c11)
{
	float w00 = rcp(1.0 + SSR::Luminance(c00));
	float w10 = rcp(1.0 + SSR::Luminance(c10));
	float w01 = rcp(1.0 + SSR::Luminance(c01));
	float w11 = rcp(1.0 + SSR::Luminance(c11));
	float invSum = rcp(max(w00 + w10 + w01 + w11, 1e-6));
	return (c00 * w00 + c10 * w10 + c01 * w01 + c11 * w11) * invSum;
}

// Jimenez 2014 weights only the first level, against flicker. Weights at every level tame reflections further, but would put
// out the lamps behind a frosted pane.
float3 CoarseAverage2x2(float3 c00, float3 c10, float3 c01, float3 c11)
{
#if defined(PYRAMID_KEEP_ENERGY)
	return 0.25 * (c00 + c10 + c01 + c11);
#else
	return KarisAverage2x2(c00, c10, c01, c11);
#endif
}

[numthreads(8, 8, 1)]
void CS_ColorMip03(uint2 dtid : SV_DispatchThreadID, uint2 gtid : SV_GroupThreadID, uint2 gid : SV_GroupID)
{
	uint2 allocDim = PassDims.xy;
	uint2 activeDim = max(uint2(RenderDim.xy), uint2(1u, 1u));
	uint2 clampedPx = min(dtid, activeDim - 1u);

	float3 c0 = SSR::SanitizeHDR(SrcMainColor.Load(int3(clampedPx, 0)).rgb);
	if (all(dtid < allocDim)) {
		OutColorMip0[dtid] = c0;
		float rawZ = SrcCanonicalDepth.Load(int3(clampedPx, 0));
		rawZ = (isnan(rawZ) || isinf(rawZ)) ? 1.0 : saturate(rawZ);
		OutPrevLinearDepth[dtid] = clamp(SSR::LinearDepthMeters(rawZ), 0.01, 65000.0);
	}

	gsColor[gtid.y][gtid.x] = c0;
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 1u) == 0u)) {
		float3 c1 = KarisAverage2x2(
			c0,
			gsColor[gtid.y][gtid.x + 1u],
			gsColor[gtid.y + 1u][gtid.x],
			gsColor[gtid.y + 1u][gtid.x + 1u]);
		if (all((dtid >> 1u) < (allocDim >> 1u)))
			OutColorMip1[dtid >> 1u] = c1;
		gsColor[gtid.y][gtid.x] = c1;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 3u) == 0u)) {
		float3 c2 = CoarseAverage2x2(
			gsColor[gtid.y][gtid.x],
			gsColor[gtid.y][gtid.x + 2u],
			gsColor[gtid.y + 2u][gtid.x],
			gsColor[gtid.y + 2u][gtid.x + 2u]);
		if (all((dtid >> 2u) < (allocDim >> 2u)))
			OutColorMip2[dtid >> 2u] = c2;
		gsColor[gtid.y][gtid.x] = c2;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all(gtid == 0u)) {
		float3 c3 = CoarseAverage2x2(
			gsColor[0][0],
			gsColor[0][4],
			gsColor[4][0],
			gsColor[4][4]);
		if (all(gid < (allocDim >> 3u))) {
			OutColorMip3[gid] = c3;
			OutColorMip3Staging[gid] = c3;
		}
	}
}

[numthreads(8, 8, 1)]
void CS_ColorMip45(uint2 dtid : SV_DispatchThreadID, uint2 gtid : SV_GroupThreadID)
{
	// SrcMainColor binds OutColorMip3Staging (separate resource -> zero D3D11 SRV/UAV hazard).
	// PassDims.xy holds mip 3 dimensions (ColorAllocDim >> 3).
	uint2 mip3Dim = max(PassDims.xy, uint2(1u, 1u));
	uint2 clampedPx = min(dtid, mip3Dim - 1u);
	float3 c3 = SSR::SanitizeHDR(SrcMainColor.Load(int3(clampedPx, 0)).rgb);

	gsColor[gtid.y][gtid.x] = c3;
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 1u) == 0u)) {
		float3 c4 = CoarseAverage2x2(
			c3,
			gsColor[gtid.y][gtid.x + 1u],
			gsColor[gtid.y + 1u][gtid.x],
			gsColor[gtid.y + 1u][gtid.x + 1u]);
		if (all((dtid >> 1u) < (mip3Dim >> 1u)))
			OutColorMip0[dtid >> 1u] = c4;
		gsColor[gtid.y][gtid.x] = c4;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 3u) == 0u)) {
		float3 c5 = CoarseAverage2x2(
			gsColor[gtid.y][gtid.x],
			gsColor[gtid.y][gtid.x + 2u],
			gsColor[gtid.y + 2u][gtid.x],
			gsColor[gtid.y + 2u][gtid.x + 2u]);
		if (all((dtid >> 2u) < (mip3Dim >> 2u)))
			OutColorMip1[dtid >> 2u] = c5;
	}
}
