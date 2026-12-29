// SPDX-License-Identifier: GPL-3.0-only
// Phase 2: Sparse OccupancyMip1-culled World-Space 6-Face Surface Cache Relighting.
// Evaluates FO4 physical radiance units (no extra 1/PI, SharedData.cpp:175 & DFLight.hlsl:762):
//   L_out(v, f) = rho_clamped(v, f) * (DirLight * NdotL * V_GI_sun * V_cloud + E_sky(Skylighting * SkyIBL)) + Emissive
// Solid voxels strictly use one-sided Lambert + outward face shadow bias (zero thin-wall light leaks);
// Foliage-only voxels (kTreeAnim) use UE 5.6 two-sided transmission (0.35 backface wrap).

#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#include "Common/TransferFunctions.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/GlobalIllumination/GIDDGICommon.hlsli"
#include "FO4/GlobalIllumination/GIVoxelTrace.hlsli"
#include "LightLimitFix/LightLimitFix.hlsli"

cbuffer SurfaceRelightCB : register(b0)
{
	int4 CascadeBrickOrigin[4];
	float4 CascadeVoxelSize;
	float4 SunOrigin;       // xyz = texel-snapped ortho anchor, w = shadowTexelUnits
	float4 SunRight;        // xyz = ortho right axis, w = invHalfExtent
	float4 SunUp;           // xyz = ortho up axis, w = invDepthSpan
	float4 SunDepth;        // xyz = -sunDir (forward into scene), w = invShadowRes
	uint4 CascadeAndFlags;  // x = cascadeIndex, y = flags (bit0 sunShadow, bit1 cloudShadow, bit2 skylighting, bit3 skyIBL, bit4 prevDDGI, bit5 pureSky, bit6 localLights, bit7 inInterior, bit8 interiorHasSun, bit9 localShadowMaps, bit10 excludeFakeFill), z = localLightCount, w = unused
	int4 PrevProbeOrigin[3];
	float4 PrevProbeSpacingsAndMultiBounce;  // xyz = spacings (FO4 units), w = multiBounceStrength
	float4 PrevProbeParams;                  // x = normalBiasFrac, y = viewBiasFrac, z = irradianceGamma, w = localLightScale
};

struct GILocalLightCone
{
	float3 direction;
	float cosHalfAngle;
	float exponent;
	uint3 pad;
};

Texture3D<uint> SolidBricks : register(t0);
Texture3D<uint> FoliageBricks : register(t1);
Texture3D<uint> OccupancyMip0 : register(t2);
Texture3D<uint> OccupancyMip1 : register(t3);
Texture3D<float4> SurfaceAlbedo : register(t4);
Texture3D<float3> SurfaceEmissive : register(t5);
Texture2D<float> GISunShadowMap : register(t6);
TextureCube<float> CloudShadowsCube : register(t7);
Texture3D<float4> SkylightingProbes : register(t8);
Texture2D<float4> SkyIBLSH : register(t9);
Texture2D<float3> PrevBounceAtlas : register(t10);
Texture2D<float2> PrevVisibilityAtlas : register(t11);
Texture2D<float4> PrevProbeState : register(t12);
StructuredBuffer<GILocalLightCone> LocalCones : register(t13);
StructuredBuffer<LightLimitFix::Light> LocalLights : register(t14);

SamplerComparisonState ShadowCmpSampler : register(s0);
SamplerState LinearClamp : register(s1);

RWTexture3D<float3> OutSurfaceRadiance : register(u0);

static const uint kGiMaxGroupLocalLights = 32u;
static const uint kGiLightFlagFakeFill = (1u << 12);
groupshared uint gs_groupLightCount;
groupshared uint gs_groupLights[kGiMaxGroupLocalLights];

// Exact hierarchical OccupancyMip0 + SolidBricks 3D DDA shadow ray between a surface cell and a local light.
// Clears both the emitting surface (+0.80*surfSize along faceN + 0.65*voxSize along lightDir) and the lamp fixture
// housing itself (~0.52 m indoors at 0.15 m voxels, ~1.08 m outdoors at 0.40 m voxels) so ceiling/wall housings never
// self-occlude while 0.15-0.25 m thin interior walls block cross-room leaks without fixed-step tunneling.
float TraceLocalLightVisibility(float3 a_startWS, float3 a_toLightDir, float a_distUnits, uint a_cascade, float a_voxSize)
{
	const float bulbClearance = max(1.35 * a_voxSize * 2.0, 0.52 * kGiUnitsPerMeter);
	const float maxDist = a_distUnits - bulbClearance;
	if (maxDist <= a_voxSize)
		return 1.0;

	const float invVox = 1.0 / a_voxSize;
	const int3 minVox = CascadeBrickOrigin[a_cascade].xyz << 2;
	const int3 maxVox = minVox + int3(128, 128, 128);

	float3 safeDir = float3(
		abs(a_toLightDir.x) < 1e-6 ? (a_toLightDir.x >= 0.0 ? 1e-6 : -1e-6) : a_toLightDir.x,
		abs(a_toLightDir.y) < 1e-6 ? (a_toLightDir.y >= 0.0 ? 1e-6 : -1e-6) : a_toLightDir.y,
		abs(a_toLightDir.z) < 1e-6 ? (a_toLightDir.z >= 0.0 ? 1e-6 : -1e-6) : a_toLightDir.z);
	float3 invDir = 1.0 / safeDir;
	int3 stepSign = int3(safeDir.x >= 0.0 ? 1 : -1, safeDir.y >= 0.0 ? 1 : -1, safeDir.z >= 0.0 ? 1 : -1);

	float3 originVox = a_startWS * invVox;
	int3 voxel = int3(floor(originVox));
	float tVox = 0.0;
	float tMaxVox = maxDist * invVox;
	uint dummyAxis = 0u;

	[loop] for (uint iter = 0u; iter < 24u; ++iter)
	{
		if (any(voxel < minVox) || any(voxel >= maxVox) || tVox >= tMaxVox)
			break;
		int3 worldBrick = voxel >> 2;
		uint3 physBrick = GiWorldBrickToPhys(worldBrick, a_cascade);
		if ((OccupancyMip0.Load(int4(physBrick, 0)) & kGiOccSolidBit) == 0u) {
			GiAdvanceCell(originVox, safeDir, invDir, stepSign, 4, voxel, tVox, dummyAxis);
			continue;
		}
		uint2 mask64 = GiLoadBrick64(SolidBricks, physBrick);
		int3 brickMinVox = worldBrick << 2;
		int3 brickMaxVox = brickMinVox + int3(4, 4, 4);
		[loop] for (uint b = 0u; b < 8u; ++b)
		{
			if (GiTestBrick64(mask64, uint3(voxel - brickMinVox)))
				return 0.0;
			GiAdvanceCell(originVox, safeDir, invDir, stepSign, 1, voxel, tVox, dummyAxis);
			if (any(voxel < brickMinVox) || any(voxel >= brickMaxVox) || tVox >= tMaxVox)
				break;
		}
	}
	return 1.0;
}

// Exact CloudShadows.hlsli spherical shell lookup (2 km altitude shell above planet radius).
float SampleCloudShadow(float3 a_relPos, float3 a_sunDir)
{
	if ((CascadeAndFlags.y & 2u) == 0u || SharedData::cloudShadowsSettings.Opacity <= 1e-4)
		return 1.0;
	const float cloudHeight = 2000.0 * kGiUnitsPerMeter;
	const float planetRadius = 6371000.0 * kGiUnitsPerMeter;
	const float rcpHPlusR = 1.0 / (cloudHeight + planetRadius);
	float3 p = (a_relPos + float3(0.0, 0.0, planetRadius)) * rcpHPlusR;
	float b = dot(p, a_sunDir);
	float disc = max(b * b - dot(p, p) + 1.0, 0.0);
	float t = -b + sqrt(disc);
	float3 dir = (p + a_sunDir * t) * (planetRadius + cloudHeight) - float3(0.0, 0.0, planetRadius);
	float occ = CloudShadowsCube.SampleLevel(LinearClamp, dir, 0).x;
	return saturate(1.0 - occ * SharedData::cloudShadowsSettings.Opacity);
}

// Direct 4-tap PCF lookup into our 2048^2 GI Sun Ortho Shadow Map using UE 5.6 Lumen card bias
// (LumenSceneLighting.ush:26-35): surface normal offset + slope-scaled light offset in physical world units.
float SampleGiSunShadow(float3 a_worldPos, float3 a_sunDir)
{
	if ((CascadeAndFlags.y & 1u) == 0u)
		return 1.0;
	float3 rel = a_worldPos - SunOrigin.xyz;
	float ndcX = dot(rel, SunRight.xyz) * SunRight.w;
	float ndcY = dot(rel, SunUp.xyz) * SunRight.w;
	float depth01 = dot(rel, SunDepth.xyz) * SunUp.w + 0.5;
	if (abs(ndcX) >= 0.995 || abs(ndcY) >= 0.995 || depth01 <= 0.0 || depth01 >= 1.0)
		return 1.0;
	float2 uv = float2(ndcX * 0.5 + 0.5, -ndcY * 0.5 + 0.5);
	float stepUV = SunDepth.w;  // 1.0 / 2048 = 0.20 m
	float vis = 0.0;
	vis += GISunShadowMap.SampleCmpLevelZero(ShadowCmpSampler, uv + float2(-0.5, -0.5) * stepUV, depth01);
	vis += GISunShadowMap.SampleCmpLevelZero(ShadowCmpSampler, uv + float2(0.5, -0.5) * stepUV, depth01);
	vis += GISunShadowMap.SampleCmpLevelZero(ShadowCmpSampler, uv + float2(-0.5, 0.5) * stepUV, depth01);
	vis += GISunShadowMap.SampleCmpLevelZero(ShadowCmpSampler, uv + float2(0.5, 0.5) * stepUV, depth01);
	return vis * 0.25;
}

// Zero-dual-model Skylighting probe volume lookup (mirrors Skylighting.hlsli SampleNoBias + EvaluateDiffuse).
void SampleSkylightingVolume(float3 a_posMS, out float4 a_sh, out float a_fade)
{
	a_sh = float4(sqrt(4.0 * Math::PI), 0.0, 0.0, 0.0);
	a_fade = 0.0;
	if ((CascadeAndFlags.y & 4u) == 0u || SharedData::InInterior)
		return;
	const float3 arraySize = float3(10000.0, 10000.0, 5000.0);
	const uint3 arrayDim = uint3(256u, 256u, 128u);
	float3 uvw = (a_posMS - SharedData::skylightingSettings.PosOffset.xyz) / arraySize + 0.5;
	if (any(uvw <= 0.0) || any(uvw >= 1.0))
		return;
	float3 dists = min(uvw, 1.0 - uvw);
	a_fade = saturate(min(dists.x, min(dists.y, dists.z)) / 0.05);

	// Hardware trilinear fast path (>96% of voxels): when the 2x2x2 footprint stays inside [0, arrayDim - 2]
	// in both logical and toroidal physical coords, one SampleLevel(LinearClamp) matches the 8-tap loop exactly.
	float3 cellCoord = uvw * float3(arrayDim);
	int3 c000 = int3(floor(cellCoord - 0.5));
	float3 f = cellCoord - 0.5 - float3(c000);
	if (all(c000 >= 0) && all(uint3(c000) < (arrayDim - 1u))) {
		uint3 t0 = (uint3(c000) + SharedData::skylightingSettings.ArrayOrigin.xyz) % arrayDim;
		if (all(t0 < (arrayDim - 1u))) {
			a_sh = SkylightingProbes.SampleLevel(LinearClamp, (float3(t0) + f + 0.5) / float3(arrayDim), 0);
			return;
		}
	}

	// Seam/border fallback: point-trilinear sample using 2x2x2 toroidal probe fetch.
	float4 sum = 0.0;
	float wSum = 0.0;
	[unroll] for (int k = 0; k < 2; ++k)
	{
		[unroll] for (int j = 0; j < 2; ++j)
		{
			[unroll] for (int i = 0; i < 2; ++i)
			{
				int3 cid = c000 + int3(i, j, k);
				if (any(cid < 0) || any(uint3(cid) >= arrayDim))
					continue;
				float3 tw = 1.0 - abs(float3(i, j, k) - f);
				float w = tw.x * tw.y * tw.z;
				uint3 tid = (uint3(cid) + SharedData::skylightingSettings.ArrayOrigin.xyz) % arrayDim;
				sum += SkylightingProbes.Load(int4(tid, 0)) * w;
				wSum += w;
			}
		}
	}
	if (wSum > 1e-5)
		a_sh = sum / wSum;
}

float EvaluateSkyVis(float4 a_sh, float a_fade, float3 a_normalWS)
{
	const bool pureSky = (CascadeAndFlags.y & 32u) != 0u;
	float hemiFallback = pureSky ? saturate(0.5 + 0.5 * a_normalWS.z) : lerp(0.25, 1.0, 0.5 + 0.5 * a_normalWS.z);
	if (a_fade <= 1e-4)
		return hemiFallback;
	float3 cand = float3(a_normalWS.xy, max(0.0, a_normalWS.z));
	float candLenSq = dot(cand, cand);
	if (pureSky && candLenSq <= 1e-6)
		return 0.0;
	float3 biasedN = (candLenSq > 1e-6) ? (cand * rsqrt(candLenSq)) : float3(0.0, 0.0, 1.0);
	float vis = saturate(SphericalHarmonics::FuncProductIntegral(a_sh, SphericalHarmonics::EvaluateCosineLobe(biasedN)) / Math::PI);
	if (pureSky) {
		float porousFloor = 0.08 * saturate(a_normalWS.z * 2.0 + 0.6);
		vis = lerp(porousFloor, 1.0, vis);
	} else {
		vis = lerp(SharedData::skylightingSettings.MinDiffuseVisibility, 1.0, vis);
	}
	return lerp(hemiFallback, vis, a_fade);
}

// Evaluates physical Sky IBL SH using preloaded SH bands (6x fewer SkyIBLSH loads across 6 faces).
float3 EvaluateSkyColorCached(float3 a_normalWS, bool a_useSkyIbl, float4 a_shR, float4 a_shG, float4 a_shB)
{
	const bool pureSky = (CascadeAndFlags.y & 32u) != 0u;
	if (a_useSkyIbl) {
		float3 dir = -a_normalWS;
		float3 sky;
		if (pureSky) {
			sh2 lobe = SphericalHarmonics::EvaluateCosineLobe(dir);
			sky = float3(
					  SphericalHarmonics::FuncProductIntegral(a_shR, lobe),
					  SphericalHarmonics::FuncProductIntegral(a_shG, lobe),
					  SphericalHarmonics::FuncProductIntegral(a_shB, lobe)) /
			      Math::PI;
		} else {
			sky = float3(
					  SphericalHarmonics::SHHallucinateZH3Irradiance(a_shR, dir),
					  SphericalHarmonics::SHHallucinateZH3Irradiance(a_shG, dir),
					  SphericalHarmonics::SHHallucinateZH3Irradiance(a_shB, dir)) /
			      Math::PI;
		}
		sky = max(0.0, sky);
		float dalcCalib = (pureSky && SharedData::iblSettings.DALCMode >= 2u) ? (1.0 + SharedData::iblSettings.DALCAmount) : 1.0;
		return Color::Saturation(sky, SharedData::iblSettings.SkyIBLSaturation) * (SharedData::iblSettings.SkyIBLScale * dalcCalib);
	}
	float3 amb = max(0.0, FO4SharedData::GetAmbientLinear(a_normalWS));
	return pureSky ? (amb * saturate(0.5 + 0.5 * a_normalWS.z)) : amb;
}

// Exact zero-loss buried-face test for a 2x2x2 solid surface cell:
// returns true iff EVERY solid voxel v in the 2x2x2 sub-cell has a solid neighbor at v + dir(a_face),
// making it mathematically impossible for any axis-aligned DDA ray traveling along -dir to hit face a_face.
bool IsSolidFaceBuried(
	uint2 a_brickSolid64,
	int3 a_worldBrick,
	uint3 a_subCell,
	uint a_cascade,
	int3 a_minBrick,
	uint a_face)
{
	const uint axis = a_face >> 1u;
	const int signStep = ((a_face & 1u) == 0u) ? 1 : -1;
	const uint3 baseLoc = a_subCell << 1u;
	const uint backCoord = (signStep > 0) ? 0u : 1u;
	const uint frontCoord = 1u - backCoord;

	// Step 1 (zero texture fetches): check all 4 back-plane voxels against their in-cell front-plane neighbors.
	uint frontNeedMask = 0u;
	[unroll] for (uint v = 0u; v < 2u; ++v)
	{
		[unroll] for (uint u = 0u; u < 2u; ++u)
		{
			uint3 backLoc = baseLoc;
			uint3 frontLoc = baseLoc;
			if (axis == 0u) {
				backLoc += uint3(backCoord, u, v);
				frontLoc += uint3(frontCoord, u, v);
			} else if (axis == 1u) {
				backLoc += uint3(u, backCoord, v);
				frontLoc += uint3(u, frontCoord, v);
			} else {
				backLoc += uint3(u, v, backCoord);
				frontLoc += uint3(u, v, frontCoord);
			}
			const bool backSolid = GiTestBrick64(a_brickSolid64, backLoc);
			const bool frontSolid = GiTestBrick64(a_brickSolid64, frontLoc);
			if (backSolid && !frontSolid)
				return false;
			if (frontSolid)
				frontNeedMask |= (1u << (u + (v << 1u)));
		}
	}
	if (frontNeedMask == 0u)
		return true;

	// Step 2: check front-plane solid voxels against their neighbor in the adjacent sub-cell (same brick for half of all faces!).
	const int nextAxisLoc = int((axis == 0u ? baseLoc.x : (axis == 1u ? baseLoc.y : baseLoc.z)) + frontCoord) + signStep;
	uint2 neighborBrick64 = a_brickSolid64;
	uint neighborAxisLoc = uint(nextAxisLoc);
	if (nextAxisLoc < 0 || nextAxisLoc >= 4) {
		int3 nWorldBrick = a_worldBrick + int3(axis == 0u ? signStep : 0, axis == 1u ? signStep : 0, axis == 2u ? signStep : 0);
		if (any(nWorldBrick < a_minBrick) || any(nWorldBrick >= (a_minBrick + 32)))
			return false;
		uint3 nPhysBrick = GiWorldBrickToPhys(nWorldBrick, a_cascade);
		if ((OccupancyMip0.Load(int4(nPhysBrick, 0)) & kGiOccSolidBit) == 0u)
			return false;
		neighborBrick64 = GiLoadBrick64(SolidBricks, nPhysBrick);
		neighborAxisLoc = (signStep > 0) ? 0u : 3u;
	}

	[unroll] for (uint v = 0u; v < 2u; ++v)
	{
		[unroll] for (uint u = 0u; u < 2u; ++u)
		{
			if ((frontNeedMask & (1u << (u + (v << 1u)))) == 0u)
				continue;
			uint3 nLoc = baseLoc;
			if (axis == 0u)
				nLoc = uint3(neighborAxisLoc, baseLoc.y + u, baseLoc.z + v);
			else if (axis == 1u)
				nLoc = uint3(baseLoc.x + u, neighborAxisLoc, baseLoc.z + v);
			else
				nLoc = uint3(baseLoc.x + u, baseLoc.y + v, neighborAxisLoc);
			if (!GiTestBrick64(neighborBrick64, nLoc))
				return false;
		}
	}
	return true;
}

static const uint kGiMaxCellLocalLights = 16u;
struct GICellLocalLight
{
	float3 lightDir;
	float dist;
	float3 baseColor;
	uint shadowInfo;  // bit 31 = useLocalShadow, bits 0..30 = localShadowIndex
};

[numthreads(4, 4, 4)] void CS_RelightSurfaceCache(
	uint3 a_groupId : SV_GroupID,
	uint3 a_dtid : SV_DispatchThreadID,
	uint a_gidx : SV_GroupIndex) {
	uint cascade = CascadeAndFlags.x;
	int3 minBrick = CascadeBrickOrigin[cascade].xyz;
	int3 worldSurf = (minBrick << 1) + int3(a_dtid);
	int3 worldBrick = worldSurf >> 1;

	// Warp-uniform OccupancyMip1 early-out: 1 threadgroup (4x4x4 surface cells) == 2x2x2 bricks == 1 Mip1 texel!
	uint3 physBrick = GiWorldBrickToPhys(worldBrick, cascade);
	uint3 physMip1 = uint3(physBrick.x >> 1u, physBrick.y >> 1u, cascade * 16u + ((physBrick.z & 31u) >> 1u));
	bool groupActive = (OccupancyMip1.Load(int4(physMip1, 0)) != 0u);

	float voxSizes[4] = { CascadeVoxelSize.x, CascadeVoxelSize.y, CascadeVoxelSize.z, CascadeVoxelSize.w };
	float voxSize = voxSizes[cascade];
	float surfSize = voxSize * 2.0;

	// Phase 4B / Interior Phase 2: Warp-uniform cooperative local-light culling (barriers sit in uniform flow control for FXC).
	uint totalLocalLights = (groupActive && (CascadeAndFlags.y & 64u) != 0u && cascade < 2u) ? min(CascadeAndFlags.z, 512u) : 0u;
	if (a_gidx == 0u)
		gs_groupLightCount = 0u;
	GroupMemoryBarrierWithGroupSync();

	if (totalLocalLights > 0u) {
		const bool excludeFakeFill = (CascadeAndFlags.y & 1024u) != 0u;
		int3 groupMinSurf = (minBrick << 1) + int3(a_groupId * 4u);
		float3 groupMinMS = float3(groupMinSurf) * surfSize - FrameBuffer::CameraPosAdjust.xyz;
		float3 groupMaxMS = float3(groupMinSurf + 4) * surfSize - FrameBuffer::CameraPosAdjust.xyz;
		for (uint li = a_gidx; li < totalLocalLights; li += 64u) {
			LightLimitFix::Light l = LocalLights[li];
			if ((l.lightFlags & LightLimitFix::LightFlags::Disabled) != 0u || l.radius <= 1e-2 || l.fade <= 1e-4)
				continue;
			// Phase A Interior Light Overhaul: keep vanilla NonSpec fake-bounce fill bulbs out of the GI surface cache
			// so DDGI multi-bounce is driven purely by real physical fixtures & XEMI window apertures.
			if (excludeFakeFill && (l.lightFlags & kGiLightFlagFakeFill) != 0u)
				continue;
			float3 closest = clamp(l.positionWS.xyz, groupMinMS, groupMaxMS);
			float3 d = l.positionWS.xyz - closest;
			if (dot(d, d) < l.radius * l.radius) {
				uint slot;
				InterlockedAdd(gs_groupLightCount, 1u, slot);
				if (slot < kGiMaxGroupLocalLights)
					gs_groupLights[slot] = li;
			}
		}
	}
	GroupMemoryBarrierWithGroupSync();
	if (!groupActive)
		return;
	uint groupLights = min(gs_groupLightCount, kGiMaxGroupLocalLights);

	uint m0 = OccupancyMip0.Load(int4(physBrick, 0));
	uint faceCount = GiSurfFaceCount(cascade);
	if (m0 == 0u) {
		for (uint f = 0u; f < faceCount; ++f)
			OutSurfaceRadiance[GiWorldSurfToPhys(worldSurf, cascade, f)] = float3(0.0, 0.0, 0.0);
		return;
	}

	uint3 subCell = uint3(worldSurf & 1);
	uint2 brickSolid64 = ((m0 & kGiOccSolidBit) != 0u) ? GiLoadBrick64(SolidBricks, physBrick) : uint2(0u, 0u);
	uint solidMask = ((m0 & kGiOccSolidBit) != 0u) ? GiExtractSubVoxelMask(brickSolid64, subCell) : 0u;
	uint foliageMask = ((m0 & kGiOccFoliageBit) != 0u) ? GiExtractSubVoxelMask(GiLoadBrick64(FoliageBricks, physBrick), subCell) : 0u;
	if ((solidMask | foliageMask) == 0u) {
		for (uint f = 0u; f < faceCount; ++f)
			OutSurfaceRadiance[GiWorldSurfToPhys(worldSurf, cascade, f)] = float3(0.0, 0.0, 0.0);
		return;
	}

	bool isFoliageOnly = (solidMask == 0u && foliageMask != 0u);
	float3 cellCenterWS = (float3(worldSurf) + 0.5) * surfSize;
	float3 cellPosMS = cellCenterWS - FrameBuffer::CameraPosAdjust.xyz;

	const bool inInterior = (CascadeAndFlags.y & 128u) != 0u;
	const bool interiorHasSun = (CascadeAndFlags.y & 256u) != 0u;
	const bool hasLocalShadowMaps = (CascadeAndFlags.y & 512u) != 0u;
	const bool evalSun = !inInterior || interiorHasSun;
	const bool evalSky = !inInterior;

	float3 sunDir = normalize(SharedData::DirLightDirection.xyz);
	float3 sunColor = evalSun ? max(0.0, SharedData::DirLightColor.rgb) : float3(0.0, 0.0, 0.0);
	float cloudShadow = !inInterior ? SampleCloudShadow(cellPosMS, sunDir) : 1.0;

	float4 skySH = float4(sqrt(4.0 * Math::PI), 0.0, 0.0, 0.0);
	float skyFade = 0.0;
	const bool useSkyIbl = evalSky && ((CascadeAndFlags.y & 8u) != 0u);
	float4 shR = 0.0;
	float4 shG = 0.0;
	float4 shB = 0.0;
	if (evalSky) {
		SampleSkylightingVolume(cellPosMS, skySH, skyFade);
		if (useSkyIbl) {
			shR = SkyIBLSH.Load(int3(0, 0, 0));
			shG = SkyIBLSH.Load(int3(1, 0, 0));
			shB = SkyIBLSH.Load(int3(2, 0, 0));
		}
	}

	// Hoist per-cell local-light setup (distance, sqrt, cone falloff, attenuation, gamma decode) ONCE per cell
	// instead of repeating it 6x across all 6 directional faces.
	GICellLocalLight cellLights[kGiMaxCellLocalLights];
	uint cellLightCount = 0u;
	if (groupLights > 0u) {
		[loop] for (uint gi = 0u; gi < groupLights; ++gi)
		{
			uint li = gs_groupLights[gi];
			LightLimitFix::Light l = LocalLights[li];
			float3 toLight = l.positionWS.xyz - cellPosMS;
			float distSq = dot(toLight, toLight);
			if (distSq >= l.radius * l.radius)
				continue;
			float dist = sqrt(max(distSq, 1.0));
			float3 lightDir = toLight / dist;
			const bool useLocalShadow = hasLocalShadowMaps && ((l.lightFlags & LightLimitFix::LightFlags::LocalShadow) != 0u);
			float coneAtten = 1.0;
			if (!useLocalShadow) {
				GILocalLightCone cone = LocalCones[li];
				if (cone.exponent > 0.0) {
					float cosAng = saturate(dot(-lightDir, cone.direction));
					float t = saturate(1.0 - (1.0 - cosAng) / max(1.0 - cone.cosHalfAngle, 1e-4));
					coneAtten = min(pow(t, cone.exponent), 1.0);
					if (coneAtten <= 1e-4)
						continue;
				}
			}
			float x = saturate(dist * l.invRadius);
			float nativeAtten = pow(max(0.0, 1.0 - x * x), 2.2);
			float atten = ((l.lightFlags & LightLimitFix::LightFlags::InverseSquare) != 0u) ?
			                  LightLimitFix::GetAttenuation(dist, l) :
			                  nativeAtten;
			float3 linColor = ((l.lightFlags & LightLimitFix::LightFlags::Linear) != 0u) ?
			                      l.color :
			                      TransferFunctions::SignedGamma22ToLinear(l.color);
			float3 baseColor = max(0.0, linColor) * (l.fade * atten * coneAtten);
			if (dot(baseColor, float3(0.2126, 0.7152, 0.0722)) <= 1e-4)
				continue;
			if (cellLightCount < kGiMaxCellLocalLights) {
				cellLights[cellLightCount].lightDir = lightDir;
				cellLights[cellLightCount].dist = dist;
				cellLights[cellLightCount].baseColor = baseColor;
				cellLights[cellLightCount].shadowInfo = useLocalShadow ? (0x80000000u | (l.localShadowIndex & 0x7FFFFFFFu)) : 0u;
				++cellLightCount;
			}
		}
	}

	float3 emissive = (cascade < 2u) ? SurfaceEmissive.Load(int4(GiWorldSurfToEmissivePhys(worldSurf, cascade), 0)) : float3(0.0, 0.0, 0.0);
	// Default albedo for unseen faces: Kodak 18% neutral gray for solid architecture, natural olive green for unseen kTreeAnim foliage.
	float3 defaultAlbedo = isFoliageOnly ? float3(0.08, 0.14, 0.05) : float3(0.18, 0.18, 0.18);

	for (uint f = 0u; f < faceCount; ++f) {
		uint3 physFace = GiWorldSurfToPhys(worldSurf, cascade, f);
		if (cascade < 2u && !isFoliageOnly && foliageMask == 0u && IsSolidFaceBuried(brickSolid64, worldBrick, subCell, cascade, minBrick, f)) {
			OutSurfaceRadiance[physFace] = float3(0.0, 0.0, 0.0);
			continue;
		}
		float4 albTex = SurfaceAlbedo.Load(int4(physFace, 0));
		float3 albedo = (albTex.a > 0.005) ? lerp(defaultAlbedo, GiDecodeAlbedo(albTex.rgb), saturate(albTex.a * 4.0)) : defaultAlbedo;
		// Physical energy-conservation ceiling (spectral radius <= 0.80^2 = 0.64 guarantees stable infinite multi-bounce).
		albedo = min(albedo, isFoliageOnly ? 0.70 : 0.80);

		float3 faceN = (cascade < 2u) ? GiFaceNormal(f) : float3(0.0, 0.0, 1.0);
		float3 direct = float3(0.0, 0.0, 0.0);
		if (evalSun) {
			float ndlRaw = dot(faceN, sunDir);
			float ndl;
			if (cascade >= 2u) {
				// Far-field isotropic cell represents blended horizontal roofs + vertical walls facing sun.
				ndl = isFoliageOnly ? (0.55 * saturate(ndlRaw) + 0.25) : (0.65 * saturate(ndlRaw) + 0.20 * saturate(sunDir.z + 0.15));
			} else if (isFoliageOnly) {
				// Two-sided translucent canopy transmission (UE 5.6 SHADINGMODELID_TWOSIDED_FOLIAGE).
				ndl = saturate(ndlRaw) + 0.35 * saturate(-ndlRaw);
			} else {
				// Strict one-sided Lambert on solid walls/roofs blocks front-to-back thin-wall light leaks.
				ndl = saturate(ndlRaw);
			}

			float sunVis = 0.0;
			if (ndl > 1e-4) {
				// UE 5.6 GetCardWorldPositionForShadowing (LumenSceneLighting.ush:26-35):
				// outward face normal offset + slope-scaled light offset scaled to physical cell size.
				float3 shadowPos;
				if (isFoliageOnly || cascade >= 2u) {
					shadowPos = cellCenterWS + sunDir * (0.60 * surfSize);
				} else {
					float slopeBias = (0.35 + 0.65 * saturate(1.0 - saturate(ndlRaw))) * surfSize;
					shadowPos = cellCenterWS + faceN * (0.55 * surfSize) + sunDir * slopeBias;
				}
				sunVis = SampleGiSunShadow(shadowPos, sunDir);
			}
			direct = sunColor * (ndl * sunVis * cloudShadow);
		}

		// Phase 4B & Interior Phase 2: Active LightLimitFix local point & spot lights (consuming hoisted per-cell setup).
		if (cellLightCount > 0u) {
			float3 localDirect = float3(0.0, 0.0, 0.0);
			float3 shadowBaseWS = cellCenterWS + faceN * (0.80 * surfSize);
			float3 shadowBaseMS = shadowBaseWS - FrameBuffer::CameraPosAdjust.xyz;
			const float shadowLumThresh = inInterior ? 0.006 : 0.015;
			[loop] for (uint ci = 0u; ci < cellLightCount; ++ci)
			{
				const GICellLocalLight cl = cellLights[ci];
				float lNdlRaw = dot(faceN, cl.lightDir);
				float lNdl = isFoliageOnly ? (saturate(lNdlRaw) + 0.35 * saturate(-lNdlRaw)) : saturate(lNdlRaw);
				if (lNdl <= 1e-4)
					continue;

				float3 contrib = cl.baseColor * lNdl;
				float contribLum = dot(contrib, float3(0.2126, 0.7152, 0.0722));
				if (contribLum <= 1e-4)
					continue;

				float vis = 1.0;
				const bool useLocalShadow = (cl.shadowInfo & 0x80000000u) != 0u;
				if (useLocalShadow) {
					const uint shadowIdx = cl.shadowInfo & 0x7FFFFFFFu;
					vis = LightLimitFix::GetLocalShadow(
						LightLimitFix::LocalShadowMaps,
						LinearClamp,
						LightLimitFix::LocalShadows[shadowIdx],
						shadowIdx,
						shadowBaseMS,
						FrameBuffer::CameraPosAdjust.xyz,
						cl.lightDir,
						false,
						0.5,
						SharedData::lightLimitFixSettings.LocalShadowTexelSize,
						1u,
						0.0,
						0.0);
				} else if (contribLum > shadowLumThresh) {
					float3 shadowStartWS = shadowBaseWS + cl.lightDir * (0.65 * voxSize);
					vis = TraceLocalLightVisibility(shadowStartWS, cl.lightDir, cl.dist, cascade, voxSize);
				}
				localDirect += contrib * vis;
			}
			direct += min(localDirect * PrevProbeParams.w, 16.0);
		}

		// Outdoors: physical Skylighting x SkyIBL. Indoors: zero flat-DALC double-stacking into Surface Cache.
		float3 skyIncident = float3(0.0, 0.0, 0.0);
		if (evalSky) {
			float skyVis = EvaluateSkyVis(skySH, skyFade, faceN);
			skyIncident = EvaluateSkyColorCached(faceN, useSkyIbl, shR, shG, shB) * skyVis;
		}

		// Phase 3 infinite multi-bounce loop: feed previous frame's converged DDGI probe bounce back into Surface Cache.
		float3 multiBounce = float3(0.0, 0.0, 0.0);
		if ((CascadeAndFlags.y & 16u) != 0u && PrevProbeSpacingsAndMultiBounce.w > 1e-4) {
			uint mbCascade;
			// View-independent surface bias along outward face normal only (viewDir = -faceN -> bias = normalBias).
			float3 prevIrr = GiSampleDDGIBounceFromTextures(
				cellCenterWS + faceN * (0.45 * surfSize),
				faceN,
				-faceN,
				PrevProbeOrigin,
				PrevProbeSpacingsAndMultiBounce.xyz,
				PrevProbeParams.x,
				0.0,
				PrevProbeParams.z,
				PrevBounceAtlas,
				PrevVisibilityAtlas,
				PrevProbeState,
				LinearClamp,
				mbCascade);
			multiBounce = min(prevIrr * PrevProbeSpacingsAndMultiBounce.w, 16.0);
		}

		float3 radiance = albedo * (direct + skyIncident + multiBounce) + emissive;
		radiance = (any(isnan(radiance)) || any(isinf(radiance))) ? float3(0.0, 0.0, 0.0) : clamp(radiance, 0.0, 64.0);
		OutSurfaceRadiance[physFace] = radiance;
	}
}
