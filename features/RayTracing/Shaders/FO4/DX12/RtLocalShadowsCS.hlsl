// SPDX-License-Identifier: GPL-3.0-only
// Phase D2a SM6.6 DXR 1.1 Per-Light Local Soft Shadows (breaks FO4's 16-slot shadow-map cap!).
// Mode 0: Selects top-4 shadow-eligible nearby local lights per pixel, traces 1-spp area-light RayQuery
//         using LightData::pad1 (exact 16-bit integer ID), writes raw Tags (R16G16B16A16_UINT) + Vis (RGBA8).
// Mode 1: Tag-matched temporal accumulation + 3x3 edge-stopping spatial filter -> shared t62/t63 outputs.

#include "RtCommon.hlsli"

struct LocalShadowRootConstants
{
	uint mode;  // 0 = trace raw, 1 = tag-matched temporal + spatial denoise
	uint width;
	uint height;
	uint rawTagsSrvOrUav;  // mode 0: out rawTags UAV; mode 1: in rawTags SRV
	uint rawVisSrvOrUav;   // mode 0: out rawVis UAV;  mode 1: in rawVis SRV
	uint prevTagsSrv;      // mode 1: previous frame tags SRV
	uint prevVisSrv;       // mode 1: previous frame denoised vis SRV
	uint outTagsUav;       // mode 1: ping-pong shared t62 RtLocalShadowTags[curr] UAV
	uint outVisUav;        // mode 1: ping-pong shared t63 RtLocalShadowVis[curr] UAV
	uint reserved0;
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

// Cooperative 8x8 tile light pre-cull (cuts 175-light interior cost by ~6x!)
static const uint kMaxTileLights = 32u;
groupshared uint gs_tileMinMaxX[2];
groupshared uint gs_tileMinMaxY[2];
groupshared uint gs_tileMinMaxZ[2];
groupshared uint gs_tileLightCount;
groupshared uint gs_tileLights[kMaxTileLights];

uint FloatToSortableUint(float f)
{
	uint u = asuint(f);
	return ((u & 0x80000000u) != 0u) ? ~u : (u | 0x80000000u);
}

float SortableUintToFloat(uint u)
{
	return asfloat(((u & 0x80000000u) != 0u) ? (u & 0x7FFFFFFFu) : ~u);
}

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID, uint a_gidx : SV_GroupIndex) {
	bool inBounds = (a_dtid.x < g_rc.width && a_dtid.y < g_rc.height);
	uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
	int2 fullPx = min(int2(a_dtid.xy * scale), max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0)));

	if (g_rc.mode == 0u) {
		RWTexture2D<uint4> outTags = ResourceDescriptorHeap[g_rc.rawTagsSrvOrUav];
		RWTexture2D<unorm float4> outVis = ResourceDescriptorHeap[g_rc.rawVisSrvOrUav];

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

		uint lightCount = min(g_cam.FrameAndCounts.y, 512u);
		bool hasInputs = inBounds && (lightCount > 0u) &&
		                 (g_cam.SceneSrvs.w != kInvalidDescriptor) &&
		                 (g_cam.ExtraSrvs.y != kInvalidDescriptor) &&
		                 (g_cam.ExtraSrvs.z != kInvalidDescriptor);

		float hwDepth = 1.0;
		float3 viewPos = 0.0;
		float3 worldPos = 0.0;
		bool validPixel = false;
		if (hasInputs) {
			Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
			hwDepth = depthTex.Load(int3(fullPx, 0));
			if (IsValidWorldDepth(hwDepth)) {
				validPixel = true;
				viewPos = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, hwDepth);
				worldPos = ViewPosToAbsWorld(g_cam, viewPos);
				float3 camRel = worldPos - g_cam.PosAdjust.xyz;
				uint sx = FloatToSortableUint(camRel.x);
				uint sy = FloatToSortableUint(camRel.y);
				uint sz = FloatToSortableUint(camRel.z);
				InterlockedMin(gs_tileMinMaxX[0], sx);
				InterlockedMax(gs_tileMinMaxX[1], sx);
				InterlockedMin(gs_tileMinMaxY[0], sy);
				InterlockedMax(gs_tileMinMaxY[1], sy);
				InterlockedMin(gs_tileMinMaxZ[0], sz);
				InterlockedMax(gs_tileMinMaxZ[1], sz);
			}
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

		StructuredBuffer<RtWorldLight> lights = ResourceDescriptorHeap[g_cam.ExtraSrvs.y];
		StructuredBuffer<RtWorldCone> cones = ResourceDescriptorHeap[g_cam.ExtraSrvs.z];

		// Pick top-4 brightest shadow-eligible local lights from the tile-culled list!
		uint topIdx[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		float topScore[4] = { 0.0, 0.0, 0.0, 0.0 };
		float3 topPos[4];
		float topDist[4];

		for (uint ti = 0u; ti < tileCount; ++ti) {
			uint i = gs_tileLights[ti];
			RtWorldLight lt = lights[i];
			float3 lPos;
			float lDist;
			float att = EvaluateWorldLightContribution(g_cam, lt, cones[i], worldPos, shadingN, lPos, lDist);
			if (att <= 1e-4)
				continue;
			float luma = dot(lt.Color, float3(0.2126, 0.7152, 0.0722)) * att;
			if (luma <= topScore[3])
				continue;

			// Insert sorted into top-4
			for (uint s = 0u; s < 4u; ++s) {
				if (luma > topScore[s]) {
					for (uint k = 3u; k > s; --k) {
						topIdx[k] = topIdx[k - 1u];
						topScore[k] = topScore[k - 1u];
						topPos[k] = topPos[k - 1u];
						topDist[k] = topDist[k - 1u];
					}
					topIdx[s] = i;
					topScore[s] = luma;
					topPos[s] = lPos;
					topDist[s] = lDist;
					break;
				}
			}
		}

		uint4 tags = uint4(0u, 0u, 0u, 0u);
		float4 vis = float4(1.0, 1.0, 1.0, 1.0);
		float3 rayOrigin = OffsetRayOrigin(worldPos, geoN, abs(viewPos.z));
		uint instMask = (g_cam.FrameAndCounts.z != 0u) ? g_cam.FrameAndCounts.z : 0xFFu;
		uint rng = InitPixelRng(a_dtid.xy, g_cam.FrameAndCounts.x, 73u);

		StructuredBuffer<RtInstanceMeta> instances = ResourceDescriptorHeap[g_cam.SceneSrvs.x];
		StructuredBuffer<RtMaterialSummary> materials = ResourceDescriptorHeap[g_cam.SceneSrvs.y];
		// ONE shared RayQuery local for all 4 local light rays!
		RayQuery<RAY_FLAG_NONE> q;

		[unroll] for (uint s = 0u; s < 4u; ++s)
		{
			if (topIdx[s] == 0xFFFFFFFFu)
				continue;
			RtWorldLight lt = lights[topIdx[s]];
			uint id = lt.RtLightId & 0xFFFFu;
			float3 toL = topPos[s] - rayOrigin;
			float dist = length(toL);
			// Clearance around lamp housing (~22 units = 0.31 m) prevents bulbs inside sconces/cages from self-occluding.
			float bulbClear = max(g_rc.lightRadiusUnits * 2.4, 22.0);
			float v = 1.0;
			if (dist > bulbClear + 2.0) {
				float3 dir = toL / dist;
				float3 lT, lB;
				BuildOrthonormalBasis(dir, lT, lB);
				float2 u = float2(NextFloat01(rng), NextFloat01(rng));
				float2 disk = VogelDiskSample(s, 4u, u.y * kTwoPi) * sqrt(u.x);
				float3 target = topPos[s] + (lT * disk.x + lB * disk.y) * g_rc.lightRadiusUnits;
				float3 jitterVec = target - rayOrigin;
				float jitterDist = length(jitterVec);
				float traceLen = max(jitterDist - bulbClear, 1.0);
				float hitT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
					rayOrigin, jitterVec / max(jitterDist, 1e-4), 1.0, traceLen, instMask, /*anyHitFast=*/true);
				v = (hitT < 0.0) ? 1.0 : 0.0;
			}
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

	// Mode 1: Tag-matched spatial (3x3 edge-stopping) + temporal stabilization
	if (!inBounds)
		return;
	Texture2D<uint4> rawTagsTex = ResourceDescriptorHeap[g_rc.rawTagsSrvOrUav];
	Texture2D<unorm float4> rawVisTex = ResourceDescriptorHeap[g_rc.rawVisSrvOrUav];
	RWTexture2D<uint4> outTags = ResourceDescriptorHeap[g_rc.outTagsUav];
	RWTexture2D<unorm float4> outVis = ResourceDescriptorHeap[g_rc.outVisUav];

	uint4 cTags = rawTagsTex.Load(int3(a_dtid.xy, 0));
	float4 cVis = rawVisTex.Load(int3(a_dtid.xy, 0));

	if (all(cTags == 0u) || g_cam.SceneSrvs.w == kInvalidDescriptor) {
		outTags[a_dtid.xy] = cTags;
		outVis[a_dtid.xy] = cVis;
		return;
	}

	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
	float centerDepth = depthTex.Load(int3(fullPx, 0));
	float centerZ = HwDepthToViewZ(g_cam, centerDepth);
	float3 centerN = LoadShadingNormalWS(g_cam, fullPx);

	// 3x3 depth + normal edge-stopping spatial filter matched STRICTLY by exact integer light ID!
	float4 sumVis = cVis * 4.0;
	float4 sumW = float4(4.0, 4.0, 4.0, 4.0);
	int2 maxDim = int2(g_rc.width - 1u, g_rc.height - 1u);
	int2 maxFull = max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0));

	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			if (dx == 0 && dy == 0)
				continue;
			int2 nCoord = clamp(int2(a_dtid.xy) + int2(dx, dy) * 2, int2(0, 0), maxDim);
			int2 nFull = min(nCoord * int(scale), maxFull);
			float nDepth = depthTex.Load(int3(nFull, 0));
			if (!IsValidWorldDepth(nDepth))
				continue;
			float nZ = HwDepthToViewZ(g_cam, nDepth);
			float dz = abs(nZ - centerZ) / max(centerZ * 0.03, 4.0);
			if (dz > 2.5)
				continue;
			float3 nN = LoadShadingNormalWS(g_cam, nFull);
			float w = exp(-dz * dz) * pow(saturate(dot(centerN, nN)), 16.0);
			if (w < 1e-3)
				continue;

			uint4 nTags = rawTagsTex.Load(int3(nCoord, 0));
			float4 nVis = rawVisTex.Load(int3(nCoord, 0));
			uint tagArr[4] = { cTags.x, cTags.y, cTags.z, cTags.w };
			float wArr[4] = { 0.0, 0.0, 0.0, 0.0 };
			float vArr[4] = { 0.0, 0.0, 0.0, 0.0 };
			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				uint id = tagArr[k];
				if (id == 0u)
					continue;
				if (nTags.x == id) {
					vArr[k] = nVis.x;
					wArr[k] = w;
				} else if (nTags.y == id) {
					vArr[k] = nVis.y;
					wArr[k] = w;
				} else if (nTags.z == id) {
					vArr[k] = nVis.z;
					wArr[k] = w;
				} else if (nTags.w == id) {
					vArr[k] = nVis.w;
					wArr[k] = w;
				}
			}
			sumVis += float4(vArr[0] * wArr[0], vArr[1] * wArr[1], vArr[2] * wArr[2], vArr[3] * wArr[3]);
			sumW += float4(wArr[0], wArr[1], wArr[2], wArr[3]);
		}
	}
	float4 filteredVis = sumVis / max(sumW, float4(1e-4, 1e-4, 1e-4, 1e-4));

	// Tag-matched temporal blend via FO4 MotionVectors (prevUV = currUV + mv)
	bool reset = (g_cam.FrameAndCounts.w & 64u) != 0u;
	if (!reset && (g_cam.FrameAndCounts.w & 8u) != 0u &&
		g_cam.GBufferSrvs.w != kInvalidDescriptor &&
		g_rc.prevTagsSrv != kInvalidDescriptor && g_rc.prevVisSrv != kInvalidDescriptor) {
		Texture2D<float2> mvTex = ResourceDescriptorHeap[g_cam.GBufferSrvs.w];
		float2 mv = mvTex.Load(int3(fullPx, 0));
		float2 curUV = (float2(a_dtid.xy) + 0.5) / float2(g_rc.width, g_rc.height);
		float2 prevUV = curUV + mv;
		if (all(prevUV >= 0.0) && all(prevUV < 1.0)) {
			Texture2D<uint4> prevTagsTex = ResourceDescriptorHeap[g_rc.prevTagsSrv];
			uint2 prevAlloc;
			prevTagsTex.GetDimensions(prevAlloc.x, prevAlloc.y);
			int2 prevCoord = PrevRenderUVToTexCoord(prevUV, g_cam.RenderAndPrevDims.zw, scale, prevAlloc);
			bool depthOk = true;
			if (g_cam.ExtraSrvs.w != kInvalidDescriptor) {
				Texture2D<float> prevDepthTex = ResourceDescriptorHeap[g_cam.ExtraSrvs.w];
				int2 prevFull = clamp(int2(prevUV * float2(g_cam.RenderAndPrevDims.zw)), int2(0, 0), max(int2(g_cam.RenderAndPrevDims.zw) - 1, int2(0, 0)));
				float prevHw = prevDepthTex.Load(int3(prevFull, 0));
				float prevZ = HwDepthToViewZ(g_cam, prevHw);
				depthOk = IsValidWorldDepth(prevHw) && (abs(prevZ - centerZ) <= max(centerZ * 0.05, 8.0));
			}
			if (depthOk) {
				Texture2D<unorm float4> prevVisTex = ResourceDescriptorHeap[g_rc.prevVisSrv];
				uint4 pTags = prevTagsTex.Load(int3(prevCoord, 0));
				float4 pVis = prevVisTex.Load(int3(prevCoord, 0));
				float alpha = 1.0 / float(max(g_rc.maxHistFrames, 4u));
				if (cTags.x != 0u) {
					float pv = (pTags.x == cTags.x) ? pVis.x : ((pTags.y == cTags.x) ? pVis.y : ((pTags.z == cTags.x) ? pVis.z : ((pTags.w == cTags.x) ? pVis.w : -1.0)));
					if (pv >= 0.0)
						filteredVis.x = lerp(pv, filteredVis.x, alpha);
				}
				if (cTags.y != 0u) {
					float pv = (pTags.x == cTags.y) ? pVis.x : ((pTags.y == cTags.y) ? pVis.y : ((pTags.z == cTags.y) ? pVis.z : ((pTags.w == cTags.y) ? pVis.w : -1.0)));
					if (pv >= 0.0)
						filteredVis.y = lerp(pv, filteredVis.y, alpha);
				}
				if (cTags.z != 0u) {
					float pv = (pTags.x == cTags.z) ? pVis.x : ((pTags.y == cTags.z) ? pVis.y : ((pTags.z == cTags.z) ? pVis.z : ((pTags.w == cTags.z) ? pVis.w : -1.0)));
					if (pv >= 0.0)
						filteredVis.z = lerp(pv, filteredVis.z, alpha);
				}
				if (cTags.w != 0u) {
					float pv = (pTags.x == cTags.w) ? pVis.x : ((pTags.y == cTags.w) ? pVis.y : ((pTags.z == cTags.w) ? pVis.z : ((pTags.w == cTags.w) ? pVis.w : -1.0)));
					if (pv >= 0.0)
						filteredVis.w = lerp(pv, filteredVis.w, alpha);
				}
			}
		}
	}

	outTags[a_dtid.xy] = cTags;
	outVis[a_dtid.xy] = saturate(filteredVis);
}
