// SPDX-License-Identifier: GPL-3.0-only
// Phase 1 & 2 Fullscreen Debug Overlay PS for GlobalIllumination (drawn only when DebugView != 0).
// Modes:
//   1 = Hierarchical 3D DDA Voxel World (solid = limestone/cascade-shaded, foliage = emerald green)
//   2 = G-Buffer Coverage Audit vs Voxel Brickmap (green = solid covered, cyan = foliage covered, red = hole)
//   3 = DDA Step Count & Cascade Heatmap (blue = few steps -> yellow -> red = 80+ steps)
//   4 = Phase 2: 6-Face Surface Cache Albedo World (linear directional albedo + unseen indicator)
//   5 = Phase 2: GI Sun Ortho Shadow & Direct Visibility World (V_GI_sun * NdotL)
//   6 = Phase 2: 6-Face Lit Surface Cache World (UE 5.6 Lumen Surface Cache Radiance View)
//   7 = Phase 3: Pure DDGI Indirect Bounce Irradiance (E_bounce / PI on live G-Buffer)
//   8 = Phase 3: 3D Depth-Occluded DDGI Probe Spheres overlaid on live scene (discard outside spheres)
//   9 = Phase 3: DDGI Cascade Ownership & Probe Weight Audit (L0 green, L1 blue, L2 violet)
//  10 = Phase 4A: Near-Field Screen Trace Only (premultiplied near-field RGB; bottom-right shows hit confidence)

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "FO4/GBuffer.hlsli"
#include "FO4/GlobalIllumination/GIDDGICommon.hlsli"
#include "FO4/GlobalIllumination/GIVoxelTrace.hlsli"

cbuffer DebugCB : register(b0)
{
	int4 CascadeBrickOrigin[4];
	float4 CascadeVoxelSize;
	uint4 RenderDimsAndMode;  // xy = renderDims, z = debugMode (1..9), w = includeFoliage (0/1)
	float4 SunOrigin;
	float4 SunRight;  // w = invHalfExtent
	float4 SunUp;     // w = invDepthSpan
	float4 SunDepth;  // w = invShadowRes
	int4 ProbeOrigin[3];
	float4 ProbeSpacingsAndIntensity;
	float4 ProbeParams;  // x = normalBiasFrac, y = viewBiasFrac, z = irradianceGamma, w = unused
};

Texture3D<uint> SolidBricks : register(t0);
Texture3D<uint> FoliageBricks : register(t1);
Texture3D<uint> OccupancyMip0 : register(t2);
Texture3D<uint> OccupancyMip1 : register(t3);
Texture3D<uint> OccupancyMip2 : register(t4);
Texture2D<float> CanonicalDepth : register(t5);
Texture3D<float4> SurfaceAlbedo : register(t6);
Texture3D<float3> SurfaceRadiance : register(t7);
Texture2D<float> GISunShadowMap : register(t8);
Texture2D<float4> GBufferNormal : register(t9);
Texture2D<float3> GIBounceAtlas : register(t10);
Texture2D<float2> GIVisibilityAtlas : register(t11);
Texture2D<float4> GIProbeState : register(t12);
Texture2D<float4> GINearField : register(t13);

SamplerComparisonState ShadowCmpSampler : register(s0);
SamplerState LinearClamp : register(s1);

float3 ReconstructViewPos(int2 pixel, float depth)
{
	float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition((float2(pixel) + 0.5) * SharedData::BufferDim.zw);
	float2 ndc = uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
	float4 viewH = mul(FrameBuffer::CameraProjInverse, float4(ndc, depth, 1.0));
	return viewH.xyz / viewH.w;
}

float3 Heatmap(float t)
{
	t = saturate(t);
	float3 c0 = float3(0.06, 0.12, 0.42);
	float3 c1 = float3(0.08, 0.72, 0.42);
	float3 c2 = float3(0.96, 0.84, 0.16);
	float3 c3 = float3(0.95, 0.16, 0.10);
	if (t < 0.333)
		return lerp(c0, c1, t * 3.0);
	if (t < 0.666)
		return lerp(c1, c2, (t - 0.333) * 3.0);
	return lerp(c2, c3, (t - 0.666) * 3.0);
}

float SampleDebugSunShadow(float3 worldPos)
{
	float3 rel = worldPos - SunOrigin.xyz;
	float ndcX = dot(rel, SunRight.xyz) * SunRight.w;
	float ndcY = dot(rel, SunUp.xyz) * SunRight.w;
	float depth01 = dot(rel, SunDepth.xyz) * SunUp.w + 0.5;
	if (abs(ndcX) >= 0.995 || abs(ndcY) >= 0.995 || depth01 <= 0.0 || depth01 >= 1.0)
		return 1.0;
	float2 uv = float2(ndcX * 0.5 + 0.5, -ndcY * 0.5 + 0.5);
	float s = SunDepth.w;
	float vis = 0.0;
	vis += GISunShadowMap.SampleCmpLevelZero(ShadowCmpSampler, uv + float2(-0.5, -0.5) * s, depth01);
	vis += GISunShadowMap.SampleCmpLevelZero(ShadowCmpSampler, uv + float2(0.5, -0.5) * s, depth01);
	vis += GISunShadowMap.SampleCmpLevelZero(ShadowCmpSampler, uv + float2(-0.5, 0.5) * s, depth01);
	vis += GISunShadowMap.SampleCmpLevelZero(ShadowCmpSampler, uv + float2(0.5, 0.5) * s, depth01);
	return vis * 0.25;
}

uint SampleCoverageAtWorldPos(float3 worldAbs)
{
	float voxSizes[4] = { CascadeVoxelSize.x, CascadeVoxelSize.y, CascadeVoxelSize.z, CascadeVoxelSize.w };
	[unroll] for (uint c = 0u; c < 4u; ++c)
	{
		int3 minVox = CascadeBrickOrigin[c].xyz << 2;
		int3 maxVox = minVox + int3(128, 128, 128);
		int3 v = int3(floor(worldAbs / voxSizes[c]));
		if (any(v < minVox + 1) || any(v >= maxVox - 1))
			continue;

		uint found = 0u;
		[unroll] for (int dz = -1; dz <= 1; ++dz)
		{
			[unroll] for (int dy = -1; dy <= 1; ++dy)
			{
				[unroll] for (int dx = -1; dx <= 1; ++dx)
				{
					int3 tv = v + int3(dx, dy, dz);
					uint3 phys = GiWorldBrickToPhys(tv >> 2, c);
					uint m0 = OccupancyMip0.Load(int4(phys, 0));
					if (m0 == 0u)
						continue;
					uint3 local = uint3(tv & 3);
					if ((m0 & kGiOccSolidBit) != 0u && GiTestBrick64(GiLoadBrick64(SolidBricks, phys), local))
						found |= kGiOccSolidBit;
					if ((m0 & kGiOccFoliageBit) != 0u && GiTestBrick64(GiLoadBrick64(FoliageBricks, phys), local))
						found |= kGiOccFoliageBit;
				}
			}
		}
		return found | (c << 4u);
	}
	return 0xFFu;
}

float4 main(float4 position : SV_POSITION) : SV_TARGET
{
	int2 pixel = clamp(int2(position.xy), int2(0, 0), int2(RenderDimsAndMode.xy) - 1);
	uint mode = RenderDimsAndMode.z;
	bool includeFoliage = (RenderDimsAndMode.w != 0u);

	float3 camOriginRel = mul(FrameBuffer::CameraViewInverse, float4(0.0, 0.0, 0.0, 1.0)).xyz;
	float3 camOriginAbs = camOriginRel + FrameBuffer::CameraPosAdjust.xyz;

	// Phase 4A Mode 10: Near-Field Screen-Space First-Hit Diffuse Trace Only.
	if (mode == 10u) {
		float depth = CanonicalDepth.Load(int3(pixel, 0));
		if (depth >= 0.999999)
			return float4(0.02, 0.03, 0.05, 1.0);
		float2 nfUV = saturate(FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition((float2(pixel) + 0.5) * SharedData::BufferDim.zw));
		float4 nf = GINearField.SampleLevel(LinearClamp, nfUV, 0);
		return float4(max(0.0, nf.rgb) * ProbeSpacingsAndIntensity.w, 1.0);
	}

	// Phase 3 Mode 7 (Pure DDGI Indirect Bounce Only) & Mode 9 (DDGI Cascade & Weight Audit).
	if (mode == 7u || mode == 9u) {
		float depth = CanonicalDepth.Load(int3(pixel, 0));
		if (depth >= 0.999999)
			return float4(0.02, 0.03, 0.05, 1.0);
		float3 viewPos = ReconstructViewPos(pixel, depth);
		float3 worldRel = mul(FrameBuffer::CameraViewInverse, float4(viewPos, 1.0)).xyz;
		float3 worldAbs = worldRel + FrameBuffer::CameraPosAdjust.xyz;
		float3 viewDirWS = normalize(FrameBuffer::ViewToWorld(viewPos, false));
		// Decode FO4 native sphere-map view-space normal (FO4GBuffer::DecodeViewNormal).
		float3 normalVS = FO4GBuffer::DecodeViewNormal(GBufferNormal.Load(int3(pixel, 0)).xy);
		float3 normalWS = normalize(FrameBuffer::ViewToWorld(normalVS, false));
		uint selCascade;
		float3 bounce = GiSampleDDGIBounceFromTextures(
			worldAbs, normalWS, viewDirWS,
			ProbeOrigin, ProbeSpacingsAndIntensity.xyz,
			ProbeParams.x, ProbeParams.y, ProbeParams.z,
			GIBounceAtlas, GIVisibilityAtlas, GIProbeState, LinearClamp,
			selCascade);
		bounce *= ProbeSpacingsAndIntensity.w;
		if (mode == 7u) {
			return float4(max(0.0, bounce), 1.0);
		}
		float3 cColors[4] = {
			float3(0.16, 0.82, 0.34),  // L0 (2.0 m)
			float3(0.20, 0.56, 0.96),  // L1 (5.0 m)
			float3(0.76, 0.34, 0.92),  // L2 (12.0 m)
			float3(0.85, 0.14, 0.14)   // Uncovered
		};
		float luma = dot(bounce, float3(0.2126, 0.7152, 0.0722));
		float shade = 0.30 + 0.70 * saturate(luma * 2.5);
		return float4(cColors[min(selCascade, 3u)] * shade, 1.0);
	}

	// Phase 3 Mode 8: 3D Depth-Occluded DDGI Probe Spheres overlaid directly on live scene via discard.
	if (mode == 8u) {
		float depth = CanonicalDepth.Load(int3(pixel, 0));
		float sceneDist = 1e9;
		if (depth < 0.999999) {
			float3 sceneViewPos = ReconstructViewPos(pixel, depth);
			sceneDist = length(sceneViewPos);
		}
		float3 pRel = mul(FrameBuffer::CameraViewInverse, float4(ReconstructViewPos(pixel, 0.5), 1.0)).xyz;
		float3 rayDir = normalize(pRel - camOriginRel);

		// DDA march through Cascade 0 probe cells (2.0 m outdoor / 0.85 m interior) up to 30 m to intersect probe spheres.
		float spacing = ProbeSpacingsAndIntensity.x;
		float invSpacing = 1.0 / max(spacing, 1.0);
		float maxSphereDist = min(sceneDist, 30.0 * kGiUnitsPerMeter);
		float sphereRadius = min(0.22 * kGiUnitsPerMeter, 0.14 * spacing);
		int3 minP = ProbeOrigin[0].xyz;
		int3 maxP = minP + int3(kGiProbeDimX, kGiProbeDimY, kGiProbeDimZ);

		float3 safeDir = float3(
			abs(rayDir.x) < 1e-6 ? (rayDir.x >= 0.0 ? 1e-6 : -1e-6) : rayDir.x,
			abs(rayDir.y) < 1e-6 ? (rayDir.y >= 0.0 ? 1e-6 : -1e-6) : rayDir.y,
			abs(rayDir.z) < 1e-6 ? (rayDir.z >= 0.0 ? 1e-6 : -1e-6) : rayDir.z);
		float3 invDir = 1.0 / safeDir;
		int3 stepSign = int3(safeDir.x >= 0.0 ? 1 : -1, safeDir.y >= 0.0 ? 1 : -1, safeDir.z >= 0.0 ? 1 : -1);

		float3 originCell = camOriginAbs * invSpacing;
		int3 cell = int3(floor(originCell));
		float tCell = 0.0;
		float tMaxCell = maxSphereDist * invSpacing;
		uint dummyAxis = 0u;

		float bestT = maxSphereDist;
		bool hitSphere = false;
		float3 sphereColor = 0.0;

		[loop] for (uint step = 0u; step < 36u && tCell < tMaxCell; ++step)
		{
			if (all(cell >= minP) && all(cell < maxP)) {
				uint3 phys = GiWorldProbeToPhys(cell);
				uint2 atlas = GiProbeAtlasCoord(phys, 0u);
				float4 st = GIProbeState.Load(int3(atlas, 0));
				float3 center = (float3(cell) + 0.5) * spacing + st.xyz;
				float r = (st.w > 1.5) ? (sphereRadius * 0.35) : sphereRadius;
				float3 oc = camOriginAbs - center;
				float b = dot(oc, rayDir);
				float c = dot(oc, oc) - r * r;
				float disc = b * b - c;
				if (disc > 0.0) {
					float tHit = -b - sqrt(disc);
					if (tHit > 0.25 * kGiUnitsPerMeter && tHit < bestT) {
						bestT = tHit;
						hitSphere = true;
						float3 hitP = camOriginAbs + rayDir * tHit;
						float3 sphN = normalize(hitP - center);
						if (st.w > 1.5) {
							// Inactive/sleeping probe marker (small dark red sphere).
							sphereColor = float3(0.45, 0.05, 0.05) * (0.4 + 0.6 * saturate(sphN.z * 0.5 + 0.5));
						} else if (st.w < 0.5) {
							sphereColor = float3(0.5, 0.5, 0.0);
						} else {
							const float2 kInvBounceDims = float2(1.0 / float(kGiAtlasCols * kGiBounceTile), 1.0 / float(kGiAtlasRows * kGiBounceTile));
							float2 uv = GiProbeOctUV(atlas, sphN, kGiBounceInner, kGiBounceTile, kInvBounceDims);
							float3 enc = max(0.0, GIBounceAtlas.SampleLevel(LinearClamp, uv, 0.0));
							float3 rad = pow(enc, ProbeParams.z) * ProbeSpacingsAndIntensity.w;
							// Thin cyan equator ring marks probes relocated away from walls/solid geometry.
							bool relocated = length(st.xyz) > 0.05 * spacing;
							if (relocated && abs(sphN.z) < 0.09)
								sphereColor = float3(0.08, 0.85, 0.95);
							else
								sphereColor = rad;
						}
						break;
					}
				}
			}
			GiAdvanceCell(originCell, safeDir, invDir, stepSign, 1, cell, tCell, dummyAxis);
		}
		if (!hitSphere)
			discard;
		return float4(max(0.0, sphereColor), 1.0);
	}

	if (mode == 2u) {
		float depth = CanonicalDepth.Load(int3(pixel, 0));
		if (depth >= 0.999999)
			return float4(0.04, 0.05, 0.08, 1.0);
		float3 viewPos = ReconstructViewPos(pixel, depth);
		float3 worldRel = mul(FrameBuffer::CameraViewInverse, float4(viewPos, 1.0)).xyz;
		float3 worldAbs = worldRel + FrameBuffer::CameraPosAdjust.xyz;
		uint cov = SampleCoverageAtWorldPos(worldAbs);
		if (cov == 0xFFu)
			return float4(0.18, 0.18, 0.22, 1.0);
		uint flags = cov & 0xFu;
		float distShade = saturate(1.0 - length(worldRel) / (200.0 * kGiUnitsPerMeter));
		float s = 0.45 + 0.55 * distShade;
		if ((flags & kGiOccSolidBit) != 0u)
			return float4(float3(0.14, 0.78, 0.28) * s, 1.0);
		if ((flags & kGiOccFoliageBit) != 0u)
			return float4(float3(0.10, 0.80, 0.85) * s, 1.0);
		return float4(float3(0.95, 0.12, 0.12) * s, 1.0);
	}

	float3 pRel = mul(FrameBuffer::CameraViewInverse, float4(ReconstructViewPos(pixel, 0.5), 1.0)).xyz;
	float3 rayDir = normalize(pRel - camOriginRel);
	float3 rayStart = camOriginAbs + rayDir * min(0.6 * kGiUnitsPerMeter, 1.5 * CascadeVoxelSize.x);
	GIVoxelHit hit = TraceVoxelWorld(
		rayStart, rayDir, 220.0 * kGiUnitsPerMeter, includeFoliage,
		CascadeBrickOrigin, CascadeVoxelSize,
		SolidBricks, FoliageBricks, OccupancyMip0, OccupancyMip1, OccupancyMip2);

	if (mode == 3u) {
		float3 heat = Heatmap(float(hit.steps) / 80.0);
		if (!hit.hit)
			heat *= 0.35;
		return float4(heat, 1.0);
	}

	if (!hit.hit) {
		float skyGrad = saturate(rayDir.z * 0.5 + 0.5);
		return float4(lerp(float3(0.16, 0.24, 0.38), float3(0.05, 0.12, 0.28), skyGrad), 1.0);
	}

	float voxSizes[4] = { CascadeVoxelSize.x, CascadeVoxelSize.y, CascadeVoxelSize.z, CascadeVoxelSize.w };
	float voxSize = voxSizes[hit.cascade];
	float surfSize = voxSize * 2.0;
	float3 hitPos = rayStart + rayDir * hit.distUnits;
	// Step 0.25 voxel inside the hit voxel to find its exact owning 64^3 surface cell.
	int3 hitWorldSurf = int3(floor((hitPos - hit.hitNormal * (0.25 * voxSize)) / surfSize));

	// Mode 4: 6-Face Surface Cache Albedo World
	if (mode == 4u) {
		float4 alb = GiSampleSurfaceAlbedo(SurfaceAlbedo, hitWorldSurf, hit.cascade, hit.hitNormal);
		float3 defAlb = hit.isFoliage ? float3(0.08, 0.14, 0.05) : float3(0.18, 0.18, 0.18);
		float3 shown = (alb.a > 0.005) ? lerp(defAlb, alb.rgb, saturate(alb.a * 4.0)) : (defAlb * float3(0.85, 0.85, 1.15));
		// Gentle normal shading so 3D faces stay legible while preserving true albedo hue.
		float shade = 0.72 + 0.28 * saturate(hit.hitNormal.z * 0.5 + 0.5);
		return float4(shown * shade, 1.0);
	}

	// Mode 5: GI Sun Ortho Shadow & Direct Light Visibility World
	if (mode == 5u) {
		float3 sunDir = normalize(SharedData::DirLightDirection.xyz);
		float ndlRaw = dot(hit.hitNormal, sunDir);
		float ndl = hit.isFoliage ? (saturate(ndlRaw) + 0.35 * saturate(-ndlRaw)) : saturate(ndlRaw);
		float vis = 0.0;
		if (ndl > 1e-4) {
			float3 cellCenter = (float3(hitWorldSurf) + 0.5) * surfSize;
			float3 shadowPos = hit.isFoliage ? (cellCenter + sunDir * (0.60 * surfSize)) : (cellCenter + hit.hitNormal * (0.55 * surfSize) + sunDir * ((0.35 + 0.65 * saturate(1.0 - saturate(ndlRaw))) * surfSize));
			vis = SampleDebugSunShadow(shadowPos);
		}
		float3 litCol = hit.isFoliage ? float3(0.35, 0.92, 0.32) : float3(1.0, 0.90, 0.68);
		float3 shdCol = float3(0.08, 0.11, 0.18);
		return float4(lerp(shdCol, litCol, saturate(vis * ndl)), 1.0);
	}

	// Mode 6: 6-Face Lit Surface Cache World (UE 5.6 Lumen Surface Cache Overview)
	if (mode == 6u) {
		float3 rad = GiSampleSurfaceRadiance(SurfaceRadiance, hitWorldSurf, hit.cascade, hit.hitNormal);
		return float4(max(0.0, rad), 1.0);
	}

	// Mode 1: Voxel DDA World Shading
	float3 sunDir = normalize(SharedData::DirLightDirection.xyz);
	float ndl = saturate(dot(hit.hitNormal, sunDir));
	float hemi = 0.28 + 0.22 * (hit.hitNormal.z * 0.5 + 0.5);
	float light = hemi + 0.72 * ndl;

	float3 cascadeTint[4] = {
		float3(0.86, 0.82, 0.74),  // L0 (0.4 m): warm limestone
		float3(0.76, 0.84, 0.90),  // L1 (0.8 m): cool slate
		float3(0.72, 0.76, 0.90),  // L2 (1.6 m): muted indigo
		float3(0.80, 0.72, 0.86)   // L3 (3.2 m): soft violet
	};
	float3 baseColor = hit.isFoliage ? float3(0.22, 0.74, 0.28) : cascadeTint[hit.cascade];
	float distFog = saturate(hit.distUnits / (210.0 * kGiUnitsPerMeter));
	float3 shaded = baseColor * light;
	shaded = lerp(shaded, float3(0.14, 0.20, 0.28), distFog * 0.45);
	return float4(shaded, 1.0);
}
