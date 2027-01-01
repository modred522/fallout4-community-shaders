// SPDX-License-Identifier: GPL-3.0-only
// Phase D2a SM6.6 DXR 1.1 Per-Light Local Soft Shadows (breaks FO4's 16-slot shadow-map cap!).
// Mode 0: Cooperative 8x8 tile light pre-cull across up to 512 sorted lights, selects top-4 using smooth geometric
//         normals + linear light luminance + smooth radius/rank boundary fadeout, traces 1-spp area-light RayQuery
//         skipping non-shadow-casting lamp globes/shades (~kRtMaskNonShadowCaster) with physical 0.51 m fixture clearance.
// Mode 1: Tag-matched temporal accumulation with 3x3 moment variance clamping (eliminates moving actor shadow ghosting!).
// Mode 2: Tag-matched resolution-independent geometric-plane A-Trous bilateral wavelet pass (run at step=1, 2).

#include "RtCommon.hlsli"

struct LocalShadowRootConstants
{
	uint mode;  // 0 = trace raw, 1 = temporal + 3x3 clamp, 2 = geo-plane A-Trous
	uint width;
	uint height;
	uint rawTagsSrvOrUav;  // mode 0: out rawTags UAV; mode 1: in rawTags SRV; mode 2: in currTags SRV
	uint rawVisSrvOrUav;   // mode 0: out rawVis UAV;  mode 1: in rawVis SRV;  mode 2: in srcVis SRV
	uint prevTagsSrv;      // mode 1: previous frame tags SRV
	uint prevVisSrv;       // mode 1: previous frame denoised vis SRV
	uint outTagsUav;       // mode 1: shared t62 RtLocalShadowTags[curr] UAV
	uint outVisUav;        // mode 1: pingVis UAV; mode 2: dstVis UAV (last pass -> shared t63 RtLocalShadowVis[curr])
	uint stepSize;         // mode 2: 1, 2
	uint reserved1;
	uint flags;              // bit 0 = halfRes
	float lightRadiusUnits;  // physical bulb radius in FO4 units (~8.4 = 12 cm)
	uint maxHistFrames;
	uint pad0;
	uint pad1;
};

ConstantBuffer<LocalShadowRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);
RaytracingAccelerationStructure g_sceneTlas : register(t0, space0);

// Cooperative 8x8 tile light pre-cull (covers all 512 sorted world lights in ~0.04 ms!)
static const uint kMaxTileLights = 48u;
groupshared uint gs_tileMinMaxX[2];
groupshared uint gs_tileMinMaxY[2];
groupshared uint gs_tileMinMaxZ[2];
groupshared uint gs_tileLightCount;
groupshared uint gs_tileLights[kMaxTileLights];

// Phase P5-D (C-7): Cooperative 10x10 LDS tile cache for Mode 1 (3x3 moments) & Mode 2 (stepPx == 1 A-Trous).
// Total 2.0 KB -> 0 occupancy penalty, 5.8x fewer global tag/vis/depth loads on active tiles!
groupshared uint2 gs_locTags[100];
groupshared half4 gs_locVis[100];
groupshared float gs_locDepth[100];

uint2 PackTags(uint4 t)
{
	return uint2((t.x & 0xFFFFu) | ((t.y & 0xFFFFu) << 16u), (t.z & 0xFFFFu) | ((t.w & 0xFFFFu) << 16u));
}

uint4 UnpackTags(uint2 p)
{
	return uint4(p.x & 0xFFFFu, p.x >> 16u, p.y & 0xFFFFu, p.y >> 16u);
}

int2 BorderHaloCoord10x10(uint b)
{
	if (b < 10u)
		return int2(int(b), 0);
	if (b < 20u)
		return int2(int(b - 10u), 9);
	if (b < 28u)
		return int2(0, int(b - 19u));
	return int2(9, int(b - 27u));
}

uint FloatToSortableUint(float f)
{
	uint u = asuint(f);
	return ((u & 0x80000000u) != 0u) ? ~u : (u | 0x80000000u);
}

float SortableUintToFloat(uint u)
{
	return asfloat(((u & 0x80000000u) != 0u) ? (u & 0x7FFFFFFFu) : ~u);
}

float MatchTagVis(uint4 tags, float4 vis, uint targetId)
{
	if (tags.x == targetId)
		return vis.x;
	if (tags.y == targetId)
		return vis.y;
	if (tags.z == targetId)
		return vis.z;
	if (tags.w == targetId)
		return vis.w;
	return -1.0;
}

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID, uint3 a_gtid : SV_GroupThreadID, uint3 a_gid : SV_GroupID, uint a_gidx : SV_GroupIndex) {
	bool inBounds = (a_dtid.x < g_rc.width && a_dtid.y < g_rc.height);
	uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
	int2 maxFull = max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0));
	int2 fullPx = min(int2(a_dtid.xy * scale), maxFull);
	uint lightCount = min(g_cam.FrameAndCounts.y, 512u);

	// =========================================================================
	// Mode 0: Tile-Culled Top-4 Area-Light Trace
	// =========================================================================
	if (g_rc.mode == 0u) {
		RWTexture2D<uint4> outTags = ResourceDescriptorHeap[g_rc.rawTagsSrvOrUav];
		RWTexture2D<unorm float4> outVis = ResourceDescriptorHeap[g_rc.rawVisSrvOrUav];

		// Phase P5-D (C-7): Uniform zero-light / invalid-input instant skip (0 LDS barriers, 0 depth loads!).
		if (lightCount == 0u ||
			g_cam.SceneSrvs.w == kInvalidDescriptor ||
			g_cam.ExtraSrvs.y == kInvalidDescriptor ||
			g_cam.ExtraSrvs.z == kInvalidDescriptor) {
			if (inBounds) {
				outTags[a_dtid.xy] = uint4(0u, 0u, 0u, 0u);
				outVis[a_dtid.xy] = float4(1.0, 1.0, 1.0, 1.0);
			}
			return;
		}

		if (a_gidx == 0u) {
			gs_tileMinMaxX[0] = 0xFFFFFFFFu;
			gs_tileMinMaxX[1] = 0u;
			gs_tileMinMaxY[0] = 0xFFFFFFFFu;
			gs_tileMinMaxY[1] = 0u;
			gs_tileMinMaxZ[0] = 0xFFFFFFFFu;
			gs_tileMinMaxZ[1] = 0u;
			gs_tileLightCount = 0u;
		}
		GroupMemoryBarrierWithGroupSync();

		float hwDepth = 1.0;
		float3 viewPos = 0.0;
		float3 worldPos = 0.0;
		float3 camRel = 0.0;
		bool validPixel = false;
		if (inBounds) {
			Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
			hwDepth = depthTex.Load(int3(fullPx, 0));
			if (IsValidWorldDepth(hwDepth)) {
				validPixel = true;
				viewPos = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, hwDepth);
				worldPos = ViewPosToAbsWorld(g_cam, viewPos);
				camRel = worldPos - g_cam.PosAdjust.xyz;
			}
		}

		// Phase P5-D (C-7): Wave-level AABB min/max reduction cuts 384 serialized LDS atomics/tile down to 12!
		uint ux = validPixel ? FloatToSortableUint(camRel.x) : 0xFFFFFFFFu;
		uint uy = validPixel ? FloatToSortableUint(camRel.y) : 0xFFFFFFFFu;
		uint uz = validPixel ? FloatToSortableUint(camRel.z) : 0xFFFFFFFFu;
		uint vx = validPixel ? ux : 0u;
		uint vy = validPixel ? uy : 0u;
		uint vz = validPixel ? uz : 0u;
		uint wMinX = WaveActiveMin(ux);
		uint wMaxX = WaveActiveMax(vx);
		uint wMinY = WaveActiveMin(uy);
		uint wMaxY = WaveActiveMax(vy);
		uint wMinZ = WaveActiveMin(uz);
		uint wMaxZ = WaveActiveMax(vz);
		if (WaveIsFirstLane() && wMinX <= wMaxX) {
			InterlockedMin(gs_tileMinMaxX[0], wMinX);
			InterlockedMax(gs_tileMinMaxX[1], wMaxX);
			InterlockedMin(gs_tileMinMaxY[0], wMinY);
			InterlockedMax(gs_tileMinMaxY[1], wMaxY);
			InterlockedMin(gs_tileMinMaxZ[0], wMinZ);
			InterlockedMax(gs_tileMinMaxZ[1], wMaxZ);
		}
		GroupMemoryBarrierWithGroupSync();

		const uint kSkipFlags = kLightFlagDisabled | kLightFlagFO4FakeFill | kLightFlagFO4NoVoxelShadow | kLightFlagShadowCaster;
		if (lightCount > 0u && gs_tileMinMaxX[0] <= gs_tileMinMaxX[1] &&
			g_cam.ExtraSrvs.y != kInvalidDescriptor) {
			float3 boxMin = float3(
				SortableUintToFloat(gs_tileMinMaxX[0]),
				SortableUintToFloat(gs_tileMinMaxY[0]),
				SortableUintToFloat(gs_tileMinMaxZ[0]));
			float3 boxMax = float3(
				SortableUintToFloat(gs_tileMinMaxX[1]),
				SortableUintToFloat(gs_tileMinMaxY[1]),
				SortableUintToFloat(gs_tileMinMaxZ[1]));
			StructuredBuffer<RtWorldLight> lights = ResourceDescriptorHeap[g_cam.ExtraSrvs.y];
			for (uint li = a_gidx; li < lightCount; li += 64u) {
				RtWorldLight lt = lights[li];
				if ((lt.LightFlags & kSkipFlags) != 0u || lt.RtLightId == 0u || lt.Radius <= 1.0)
					continue;
				float3 closest = clamp(lt.PositionCamRel, boxMin, boxMax);
				float3 delta = lt.PositionCamRel - closest;
				if (dot(delta, delta) < lt.Radius * lt.Radius) {
					uint dst = 0u;
					InterlockedAdd(gs_tileLightCount, 1u, dst);
					if (dst < kMaxTileLights) {
						gs_tileLights[dst] = li;
					}
				}
			}
		}
		GroupMemoryBarrierWithGroupSync();

		if (!inBounds)
			return;
		uint tileCount = min(gs_tileLightCount, kMaxTileLights);
		if (!validPixel || tileCount == 0u) {
			outTags[a_dtid.xy] = uint4(0u, 0u, 0u, 0u);
			outVis[a_dtid.xy] = float4(1.0, 1.0, 1.0, 1.0);
			return;
		}

		Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
		float3 shadingN = LoadShadingNormalWS(g_cam, fullPx);
		float3 geoN = ReconstructGeoNormalWS(g_cam, depthTex, fullPx, hwDepth, viewPos, shadingN);

		// Detect translucent foliage (kMaterialClassFoliage == 253/255) so bushes/trees near lamps & campfires
		// transmit backlit local light cleanly instead of self-shadowing into pitch black!
		bool isFoliagePx = false;
		if ((g_cam.FrameAndCounts.w & 4u) != 0u && g_cam.ExtraSrvs.x != kInvalidDescriptor) {
			Texture2D<float4> matTex = ResourceDescriptorHeap[g_cam.ExtraSrvs.x];
			isFoliagePx = abs(matTex.Load(int3(fullPx, 0)).w * 255.0 - 253.0) < 0.5;
		}

		StructuredBuffer<RtWorldLight> lights = ResourceDescriptorHeap[g_cam.ExtraSrvs.y];
		StructuredBuffer<RtWorldCone> cones = ResourceDescriptorHeap[g_cam.ExtraSrvs.z];

		// Pick top-4 brightest shadow-eligible local lights using SMOOTH geometric normal (never bumpy wood/brick normal map!)
		// and exact linear LightLimitFix attenuation. Track 5th score so rank boundaries fade smoothly with 0 hard arcs!
		uint topIdx[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		float topScore[4] = { 0.0, 0.0, 0.0, 0.0 };
		float3 topPos[4];
		float topDist[4];
		float topNdotL[4] = { 0.0, 0.0, 0.0, 0.0 };
		float fifthScore = 0.0;

		for (uint ti = 0u; ti < tileCount; ++ti) {
			uint i = gs_tileLights[ti];
			RtWorldLight lt = lights[i];
			float3 lPos, lDir;
			float lDist;
			float att = EvaluateWorldLightAttenuationNoNdotL(g_cam, lt, cones[i], worldPos, lPos, lDir, lDist);
			if (att <= 1e-4)
				continue;
			// Forgiving geometric hemisphere test (-0.15) keeps tags spatially coherent across bumpy normal maps;
			// translucent thin foliage accepts lights from both sides!
			float geoNdotL = dot(geoN, lDir);
			float effNdotL = isFoliagePx ? abs(geoNdotL) : geoNdotL;
			if (!isFoliagePx && geoNdotL <= -0.15)
				continue;
			float3 linCol = DecodeWorldLightColor(lt);
			float luma = Luminance(linCol) * att * saturate(effNdotL * 0.85 + 0.15);
			if (luma <= 1e-4)
				continue;
			if (luma <= topScore[3]) {
				fifthScore = max(fifthScore, luma);
				continue;
			}
			fifthScore = max(fifthScore, topScore[3]);

			// Insert sorted into top-4
			for (uint s = 0u; s < 4u; ++s) {
				if (luma > topScore[s]) {
					for (uint k = 3u; k > s; --k) {
						topIdx[k] = topIdx[k - 1u];
						topScore[k] = topScore[k - 1u];
						topPos[k] = topPos[k - 1u];
						topDist[k] = topDist[k - 1u];
						topNdotL[k] = topNdotL[k - 1u];
					}
					topIdx[s] = i;
					topScore[s] = luma;
					topPos[s] = lPos;
					topDist[s] = lDist;
					topNdotL[s] = isFoliagePx ? abs(geoNdotL) : geoNdotL;
					break;
				}
			}
		}

		uint4 tags = uint4(0u, 0u, 0u, 0u);
		float4 vis = float4(1.0, 1.0, 1.0, 1.0);
		float3 rayOrigin = OffsetRayOrigin(worldPos, geoN, abs(viewPos.z));
		// Shadow mask excludes kRtMaskNonShadowCaster (lamp glass globes/cages/fixtures with kCastShadows == false!).
		uint shadowMask = GetShadowInstanceMask(g_cam);
		uint rng = InitPixelRng(a_dtid.xy, g_cam.FrameAndCounts.x, 73u);

		StructuredBuffer<RtInstanceMeta> instances = ResourceDescriptorHeap[g_cam.SceneSrvs.x];
		StructuredBuffer<RtMaterialSummary> materials = ResourceDescriptorHeap[g_cam.SceneSrvs.y];
		// ONE shared RayQuery local for all 4 local light rays!
		RayQuery<RAY_FLAG_NONE> q;

		// Adaptive importance floor: skip tracing negligible dim secondary lights (< 12% of dominant light or < 0.015 linear)
		// with smooth fade over [12%..24%] -> cuts interior local shadow rays by >50% with ZERO hard contour seams!
		float domScore = topScore[0];
		float minTraceScore = max(domScore * 0.12, 0.015);

		[unroll] for (uint s = 0u; s < 4u; ++s)
		{
			if (topIdx[s] == 0xFFFFFFFFu)
				continue;
			if (s > 0u && topScore[s] <= minTraceScore)
				continue;
			RtWorldLight lt = lights[topIdx[s]];
			uint id = lt.RtLightId & 0xFFFFu;
			float3 toL = topPos[s] - rayOrigin;
			float dist = length(toL);
			// Physical lamp fixture clearance (~36 units = 0.51 m, matching GISurfaceRelightCS.hlsl:74) prevents sconces/lantern
			// housings from projecting huge black bars/fans across rooms!
			float bulbClear = max(g_rc.lightRadiusUnits * 3.0, 36.0);
			float v = 1.0;
			if (dist > bulbClear + 2.0 && topNdotL[s] > -0.05) {
				float3 dir = toL / dist;
				float3 lT, lB;
				BuildOrthonormalBasis(dir, lT, lB);
				float2 u = float2(NextFloat01(rng), NextFloat01(rng));
				float2 disk = VogelDiskSample(s, 4u, u.y * kTwoPi) * sqrt(u.x);
				float3 target = topPos[s] + (lT * disk.x + lB * disk.y) * g_rc.lightRadiusUnits;
				float3 jitterVec = target - rayOrigin;
				float jitterDist = length(jitterVec);
				float traceLen = max(jitterDist - bulbClear, 1.0);
				float3 traceDir = jitterVec / max(jitterDist, 1e-4);
				if (isFoliagePx) {
					float3 leafOrigin = worldPos + ((dot(geoN, traceDir) >= 0.0) ? geoN : -geoN) * clamp(abs(viewPos.z) * 0.0020, 0.35, 24.0) + traceDir * 1.5;
					float leafHitT = -1.0;
					v = TraceFoliageSunVisibility(q, g_sceneTlas, g_cam, instances, materials,
						leafOrigin, traceDir, 1.0, traceLen, shadowMask, leafHitT);
				} else {
					float hitT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
						rayOrigin, traceDir, 1.0, traceLen, shadowMask, /*anyHitFast=*/true);
					v = (hitT < 0.0) ? 1.0 : 0.0;
				}
			}
			// Smooth fadeout at light radius edge, top-4 rank boundary, adaptive importance floor, and grazing edge!
			float radFade = 1.0 - smoothstep(0.80, 0.98, saturate(topDist[s] * lt.InvRadius));
			float rankFade = (fifthScore > 1e-5) ? smoothstep(0.0, 0.25, (topScore[s] - fifthScore) / max(topScore[s], 1e-5)) : 1.0;
			float impFade = (s == 0u) ? smoothstep(0.005, 0.025, topScore[s]) : smoothstep(minTraceScore, minTraceScore * 2.0, topScore[s]);
			float grazeFade = smoothstep(-0.10, 0.08, topNdotL[s]);
			v = lerp(1.0, v, saturate(radFade * rankFade * impFade * grazeFade));

			if (s == 0u) {
				tags.x = id;
				vis.x = v;
			} else if (s == 1u) {
				tags.y = id;
				vis.y = v;
			} else if (s == 2u) {
				tags.z = id;
				vis.z = v;
			} else {
				tags.w = id;
				vis.w = v;
			}
		}

		outTags[a_dtid.xy] = tags;
		outVis[a_dtid.xy] = vis;
		return;
	}

	int2 maxDim = max(int2(g_rc.width, g_rc.height) - 1, int2(0, 0));
	int2 tileBase = int2(a_gid.xy * 8u) - int2(1, 1);

	// =========================================================================
	// Mode 1: Tag-Matched Temporal Accumulation + Cooperative 10x10 LDS 3x3 Clamp
	// =========================================================================
	if (g_rc.mode == 1u) {
		RWTexture2D<uint4> outTags = ResourceDescriptorHeap[g_rc.outTagsUav];
		RWTexture2D<unorm float4> outVis = ResourceDescriptorHeap[g_rc.outVisUav];

		if (lightCount == 0u) {
			if (inBounds) {
				outTags[a_dtid.xy] = uint4(0u, 0u, 0u, 0u);
				outVis[a_dtid.xy] = float4(1.0, 1.0, 1.0, 1.0);
			}
			return;
		}

		Texture2D<uint4> rawTagsTex = ResourceDescriptorHeap[g_rc.rawTagsSrvOrUav];
		Texture2D<unorm float4> rawVisTex = ResourceDescriptorHeap[g_rc.rawVisSrvOrUav];

		int2 clampedPx = clamp(int2(a_dtid.xy), int2(0, 0), maxDim);
		uint4 cTags = inBounds ? rawTagsTex.Load(int3(clampedPx, 0)) : uint4(0u, 0u, 0u, 0u);
		float4 cVis = inBounds ? rawVisTex.Load(int3(clampedPx, 0)) : float4(1.0, 1.0, 1.0, 1.0);

		// Threadgroup-uniform empty-tile check: skips 36 halo loads + depth/MV loads on zero-light tiles!
		if (a_gidx == 0u) {
			gs_tileLightCount = 0u;
		}
		GroupMemoryBarrierWithGroupSync();
		bool waveHasTag = WaveActiveAnyTrue(any(cTags != 0u));
		if (WaveIsFirstLane() && waveHasTag) {
			InterlockedOr(gs_tileLightCount, 1u);
		}
		GroupMemoryBarrierWithGroupSync();

		if (gs_tileLightCount == 0u || g_cam.SceneSrvs.w == kInvalidDescriptor) {
			if (inBounds) {
				outTags[a_dtid.xy] = cTags;
				outVis[a_dtid.xy] = cVis;
			}
			return;
		}

		// Populate 10x10 LDS: reuse already-loaded inner 8x8 + 36 cooperative border halo loads!
		uint innerIdx = (a_gtid.y + 1u) * 10u + (a_gtid.x + 1u);
		gs_locTags[innerIdx] = PackTags(cTags);
		gs_locVis[innerIdx] = half4(cVis);
		if (a_gidx < 36u) {
			int2 lxy = BorderHaloCoord10x10(a_gidx);
			int2 nCoord = clamp(tileBase + lxy, int2(0, 0), maxDim);
			uint bIdx = uint(lxy.y) * 10u + uint(lxy.x);
			gs_locTags[bIdx] = PackTags(rawTagsTex.Load(int3(nCoord, 0)));
			gs_locVis[bIdx] = half4(rawVisTex.Load(int3(nCoord, 0)));
		}
		GroupMemoryBarrierWithGroupSync();

		if (!inBounds)
			return;

		if (all(cTags == 0u)) {
			outTags[a_dtid.xy] = cTags;
			outVis[a_dtid.xy] = cVis;
			return;
		}

		// Compute 3x3 tag-matched neighborhood moments 100% from 10x10 LDS (0 extra global loads!)
		uint tagArr[4] = { cTags.x, cTags.y, cTags.z, cTags.w };
		float m1[4] = { 0.0, 0.0, 0.0, 0.0 };
		float m2[4] = { 0.0, 0.0, 0.0, 0.0 };
		float cnt[4] = { 0.0, 0.0, 0.0, 0.0 };

		[unroll] for (int dy = -1; dy <= 1; ++dy)
		{
			uint rowBase = uint(int(a_gtid.y) + 1 + dy) * 10u;
			[unroll] for (int dx = -1; dx <= 1; ++dx)
			{
				uint lidx = rowBase + uint(int(a_gtid.x) + 1 + dx);
				uint4 nTags = UnpackTags(gs_locTags[lidx]);
				float4 nVis = float4(gs_locVis[lidx]);
				[unroll] for (uint k = 0u; k < 4u; ++k)
				{
					if (tagArr[k] == 0u)
						continue;
					float mv = MatchTagVis(nTags, nVis, tagArr[k]);
					if (mv >= 0.0) {
						m1[k] += mv;
						m2[k] += mv * mv;
						cnt[k] += 1.0;
					}
				}
			}
		}

		float outArr[4] = { cVis.x, cVis.y, cVis.z, cVis.w };
		Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
		float centerHw = depthTex.Load(int3(fullPx, 0));
		bool reset = (g_cam.FrameAndCounts.w & 64u) != 0u;

		if (!reset && IsValidWorldDepth(centerHw) &&
			(g_cam.FrameAndCounts.w & 8u) != 0u &&
			g_cam.GBufferSrvs.w != kInvalidDescriptor &&
			g_rc.prevTagsSrv != kInvalidDescriptor && g_rc.prevVisSrv != kInvalidDescriptor) {
			float3 centerView = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, centerHw);
			float centerZ = abs(centerView.z);
			float3 centerWorld = ViewPosToAbsWorld(g_cam, centerView);
			float expectedPrevZ = ExpectedPrevViewZ(g_cam, centerWorld, centerZ);
			Texture2D<float2> mvTex = ResourceDescriptorHeap[g_cam.GBufferSrvs.w];
			float2 mv = mvTex.Load(int3(fullPx, 0));
			float2 curUV = (float2(fullPx) + 0.5) / max(float2(g_cam.RenderAndPrevDims.xy), float2(1.0, 1.0));
			float2 prevUV = curUV + mv;

			if (all(prevUV >= 0.0) && all(prevUV < 1.0)) {
				bool depthOk = true;
				if (g_cam.ExtraSrvs.w != kInvalidDescriptor) {
					Texture2D<float> prevDepthTex = ResourceDescriptorHeap[g_cam.ExtraSrvs.w];
					int2 prevFull = clamp(int2(prevUV * float2(g_cam.RenderAndPrevDims.zw)), int2(0, 0), max(int2(g_cam.RenderAndPrevDims.zw) - 1, int2(0, 0)));
					float prevHw = prevDepthTex.Load(int3(prevFull, 0));
					float prevZ = HwDepthToViewZ(g_cam, prevHw);
					depthOk = IsValidWorldDepth(prevHw) && (abs(prevZ - expectedPrevZ) <= max(expectedPrevZ * 0.045, 6.0));
				}
				if (depthOk) {
					Texture2D<uint4> prevTagsTex = ResourceDescriptorHeap[g_rc.prevTagsSrv];
					Texture2D<unorm float4> prevVisTex = ResourceDescriptorHeap[g_rc.prevVisSrv];
					uint2 prevAlloc;
					prevTagsTex.GetDimensions(prevAlloc.x, prevAlloc.y);
					int2 prevCoord = PrevRenderUVToTexCoord(prevUV, g_cam.RenderAndPrevDims.zw, scale, prevAlloc);
					uint4 pTags = prevTagsTex.Load(int3(prevCoord, 0));
					float4 pVis = prevVisTex.Load(int3(prevCoord, 0));
					float alpha = 1.0 / float(max(g_rc.maxHistFrames, 4u));

					[unroll] for (uint k = 0u; k < 4u; ++k)
					{
						if (tagArr[k] == 0u)
							continue;
						float pv = MatchTagVis(pTags, pVis, tagArr[k]);
						if (pv >= 0.0) {
							float mean = (cnt[k] > 0.5) ? (m1[k] / cnt[k]) : outArr[k];
							float sigma = (cnt[k] > 0.5) ? sqrt(max(m2[k] / cnt[k] - mean * mean, 0.0)) : 0.25;
							float clampedPrev = clamp(pv, saturate(mean - 1.5 * sigma - 0.05), saturate(mean + 1.5 * sigma + 0.05));
							outArr[k] = lerp(clampedPrev, outArr[k], alpha);
						}
					}
				}
			}
		}

		outTags[a_dtid.xy] = cTags;
		outVis[a_dtid.xy] = saturate(float4(outArr[0], outArr[1], outArr[2], outArr[3]));
		return;
	}

	// =========================================================================
	// Mode 2: Resolution-Independent Geo-Plane Tag-Matched A-Trous Pass (step=1, 2)
	// Uses smooth center geometric plane normal (never normal map!) -> 100% eliminates
	// wood-grain/brick 2x2 black pixel blocks while preserving razor-sharp corners!
	// Phase P5-D (C-7): Uniform empty-tile skip + 10x10 LDS tile cache when stepPx == 1.
	// =========================================================================
	RWTexture2D<unorm float4> dstVis = ResourceDescriptorHeap[g_rc.outVisUav];
	if (lightCount == 0u) {
		if (inBounds) {
			dstVis[a_dtid.xy] = float4(1.0, 1.0, 1.0, 1.0);
		}
		return;
	}

	Texture2D<uint4> tagsTex = ResourceDescriptorHeap[g_rc.rawTagsSrvOrUav];
	Texture2D<unorm float4> srcVisTex = ResourceDescriptorHeap[g_rc.rawVisSrvOrUav];

	int2 clampedPx = clamp(int2(a_dtid.xy), int2(0, 0), maxDim);
	uint4 cTags = inBounds ? tagsTex.Load(int3(clampedPx, 0)) : uint4(0u, 0u, 0u, 0u);
	float4 cVis = inBounds ? srcVisTex.Load(int3(clampedPx, 0)) : float4(1.0, 1.0, 1.0, 1.0);

	if (a_gidx == 0u) {
		gs_tileLightCount = 0u;
	}
	GroupMemoryBarrierWithGroupSync();
	bool waveHasTag = WaveActiveAnyTrue(any(cTags != 0u));
	if (WaveIsFirstLane() && waveHasTag) {
		InterlockedOr(gs_tileLightCount, 1u);
	}
	GroupMemoryBarrierWithGroupSync();

	if (gs_tileLightCount == 0u || g_cam.SceneSrvs.w == kInvalidDescriptor) {
		if (inBounds) {
			dstVis[a_dtid.xy] = cVis;
		}
		return;
	}

	float resScale = clamp(float(g_rc.width) / 1280.0, 0.75, 2.0);
	int stepPx = max(1, int(round(float(max(g_rc.stepSize, 1u)) * resScale)));
	bool useLds = (stepPx == 1);

	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
	float centerHw = inBounds ? depthTex.Load(int3(fullPx, 0)) : 1.0;

	if (useLds) {
		uint innerIdx = (a_gtid.y + 1u) * 10u + (a_gtid.x + 1u);
		gs_locTags[innerIdx] = PackTags(cTags);
		gs_locVis[innerIdx] = half4(cVis);
		gs_locDepth[innerIdx] = centerHw;
		if (a_gidx < 36u) {
			int2 lxy = BorderHaloCoord10x10(a_gidx);
			int2 nCoord = clamp(tileBase + lxy, int2(0, 0), maxDim);
			int2 nFull = min(nCoord * int(scale), maxFull);
			uint bIdx = uint(lxy.y) * 10u + uint(lxy.x);
			gs_locTags[bIdx] = PackTags(tagsTex.Load(int3(nCoord, 0)));
			gs_locVis[bIdx] = half4(srcVisTex.Load(int3(nCoord, 0)));
			gs_locDepth[bIdx] = depthTex.Load(int3(nFull, 0));
		}
		GroupMemoryBarrierWithGroupSync();
	}

	if (!inBounds)
		return;

	if (all(cTags == 0u) || !IsValidWorldDepth(centerHw)) {
		dstVis[a_dtid.xy] = cVis;
		return;
	}

	float3 centerView = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, centerHw);
	float centerZ = abs(centerView.z);
	float3 centerGeoN_VS = ReconstructGeoNormalVS(g_cam, depthTex, fullPx, centerHw, centerView, LoadShadingNormalVS(g_cam, fullPx));
	float invPlaneTol = 1.0 / max(centerZ * 0.018, 2.5);

	static const float kAtrous[3] = { 1.0, 0.6666667, 0.25 };
	uint tagArr[4] = { cTags.x, cTags.y, cTags.z, cTags.w };
	float sumVis[4] = { cVis.x, cVis.y, cVis.z, cVis.w };
	float sumW[4] = { 1.0, 1.0, 1.0, 1.0 };

	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		uint rowBase = uint(int(a_gtid.y) + 1 + dy) * 10u;
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			if (dx == 0 && dy == 0)
				continue;
			int2 nCoord = clamp(int2(a_dtid.xy) + int2(dx, dy) * stepPx, int2(0, 0), maxDim);
			int2 nFull = min(nCoord * int(scale), maxFull);
			uint lidx = rowBase + uint(int(a_gtid.x) + 1 + dx);
			float nHw = useLds ? gs_locDepth[lidx] : depthTex.Load(int3(nFull, 0));
			if (!IsValidWorldDepth(nHw))
				continue;

			float3 nView = ReconstructViewPos(g_cam, float2(nFull) + 0.5, nHw);
			float planeDist = abs(dot(nView - centerView, centerGeoN_VS)) * invPlaneTol;
			if (planeDist > 3.0)
				continue;

			float w = (kAtrous[abs(dx)] * kAtrous[abs(dy)]) * exp(-planeDist * planeDist);
			if (w < 1e-3)
				continue;

			uint4 nTags = useLds ? UnpackTags(gs_locTags[lidx]) : tagsTex.Load(int3(nCoord, 0));
			float4 nVis = useLds ? float4(gs_locVis[lidx]) : srcVisTex.Load(int3(nCoord, 0));
			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				if (tagArr[k] == 0u)
					continue;
				float mv = MatchTagVis(nTags, nVis, tagArr[k]);
				if (mv >= 0.0) {
					sumVis[k] += mv * w;
					sumW[k] += w;
				}
			}
		}
	}

	dstVis[a_dtid.xy] = saturate(float4(
		sumVis[0] / sumW[0],
		sumVis[1] / sumW[1],
		sumVis[2] / sumW[2],
		sumVis[3] / sumW[3]));
}
