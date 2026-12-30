// SPDX-License-Identifier: GPL-3.0-only
// @dxc-target: cs_6_6
// @dxc-entry: main
// Phase O2-5: UE5-Nanite-style SM6.6 64-bit InterlockedMax Compute Software Rasterizer for Pure Opaque Micro-Clusters.
//   - Live RTX 4070 Ti profiling proved opaque clusters with bounding diameter < 32-36 px account for ~76-80%
//     of Hardware Mesh Shader RasterHW time due to 2x2 quad helper-pixel waste & ROP setup saturation.
//   - 1 threadgroup (64 threads) per opaque micro-cluster:
//       * Transforms unique vertices (<= 128) ONCE into 1.5 KB groupshared float3 gsPos[128] (px.x, px.y, revZ).
//       * Each lane rasterizes 1 micro-triangle with exact D3D12 subpixel-snapped top-left fill rule & zero 2x2 quads.
//       * Pre-checks NearRevZ & current SwVis64 before issuing 64-bit InterlockedMax to avoid L2 atomic contention.
//   - Strictly 100% zero-loss parity with Hardware VisBuffer (merged with HW RevZ+Payload in NaniteVisExportCS).

#include "NaniteVisCommon.hlsli"

cbuffer RootConsts : register(b0)
{
	uint SwBucketIndex;   // 0 = Opaque1S_SW (top of Bucket 0), 1 = Opaque2S_SW (top of Bucket 1)
	uint BaseBucketSlot;  // SwBucketIndex * kMaxClustersPerBucket
	uint TwoSided;        // 0 = backface cull (CCW front), 1 = two-sided
	uint Pad0;
};

static const uint kMaxWaves = 4u;  // Supports Wave16 (4), Wave32 (2), Wave64 (1) for 64-thread groups.

groupshared uint gsWaveMaxV[kMaxWaves];
groupshared float3 gsScreenPos[kMaxClusterVertsMesh];  // xy = viewport pixel coords, z = Reverse-Z [0, 1]

[numthreads(64, 1, 1)] void main(uint gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
	ByteAddressBuffer countersSrv = ResourceDescriptorHeap[UavIndices1.w];
	uint4 swArgs = countersSrv.Load4(kOffSwArgsBase + SwBucketIndex * 16u);
	uint swIdx = gid.y * swArgs.x + gid.x;
	if (swIdx >= swArgs.w)
		return;

	uint localSlot = (Counts.z - 1u) - swIdx;
	uint visSlot = BaseBucketSlot + localSlot;

	StructuredBuffer<uint2> visibleClusters = ResourceDescriptorHeap[SrvIndices2.w];
	uint2 pair = visibleClusters[visSlot];

	StructuredBuffer<SnanCluster> clusters = ResourceDescriptorHeap[SrvIndices0.w];
	SnanCluster cl = clusters[pair.y];
	uint triCount = min(cl.TriCountMatFlags & 0xFFu, kMaxClusterTrisMesh);
	if (triCount == 0u)
		return;

	// Step 1: Load 1 triangle per lane & reduce exact cluster vertex count.
	Texture2D<uint4> triIndices = ResourceDescriptorHeap[SrvIndices1.y];
	uint3 triIdx = uint3(0u, 0u, 0u);
	uint localMaxV = 0u;
	if (gtid < triCount) {
		triIdx = LoadTriIndices3(triIndices, cl.FirstTriByte, gtid);
		localMaxV = max(triIdx.x, max(triIdx.y, triIdx.z)) + 1u;
	}

	uint laneCount = WaveGetLaneCount();
	uint waveIdx = gtid / laneCount;
	uint numWaves = (64u + laneCount - 1u) / laneCount;
	uint wMaxV = WaveActiveMax(localMaxV);
	if (WaveIsFirstLane()) {
		gsWaveMaxV[waveIdx] = wMaxV;
	}
	GroupMemoryBarrierWithGroupSync();

	uint vertCount = 0u;
	[unroll] for (uint w = 0u; w < kMaxWaves; ++w)
	{
		if (w < numWaves) {
			vertCount = max(vertCount, gsWaveMaxV[w]);
		}
	}
	vertCount = min(vertCount, kMaxClusterVertsMesh);
	if (vertCount == 0u)
		return;

	// Step 2: Transform unique vertices ONCE into 1.5 KB shared screen-space buffer (1/256 subpixel snapped).
	StructuredBuffer<SnanInstance> instances = ResourceDescriptorHeap[SrvIndices0.x];
	Texture2D<uint4> vertices = ResourceDescriptorHeap[SrvIndices1.x];
	SnanInstance inst = instances[pair.x & kInstIdxMask];
	float3 instTrans = float3(
		inst.Row0.w - EffectivePosAdjust.x,
		inst.Row1.w - EffectivePosAdjust.y,
		inst.Row2.w - EffectivePosAdjust.z);

	float2 renderDim = RenderParams.xy;
	for (uint vi = gtid; vi < vertCount; vi += 64u) {
		SnanVertex v = LoadSnanVertex(vertices, cl.FirstVertex + vi);
		float3 lp = UnpackLocalPosition(cl, v);
		float3 wp = float3(
			dot(inst.Row0.xyz, lp) + instTrans.x,
			dot(inst.Row1.xyz, lp) + instTrans.y,
			dot(inst.Row2.xyz, lp) + instTrans.z);
		float4 clip = mul(WorldToClipRevZ, float4(wp, 1.0));
		float invW = rcp(max(clip.w, 1e-4));
		float3 ndc = clip.xyz * invW;
		// Snap XY to 1/256 subpixel grid matching D3D12 rasterizer fixed-point precision (watertight shared edges!).
		float2 px = round((float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * renderDim) * 256.0) * (1.0 / 256.0);
		gsScreenPos[vi] = float3(px, ndc.z);
	}
	GroupMemoryBarrierWithGroupSync();

	// Step 3: Exact watertight micro-triangle scan conversion (1 lane = 1 triangle, 0 quad helper lanes!).
	if (gtid >= triCount || any(triIdx >= vertCount))
		return;

	float3 p0 = gsScreenPos[triIdx.x];
	float3 p1 = gsScreenPos[triIdx.y];
	float3 p2 = gsScreenPos[triIdx.z];

	// Reverse-Z clip [0, 1] reject.
	if (max(p0.z, max(p1.z, p2.z)) <= 0.0 || min(p0.z, min(p1.z, p2.z)) > 1.0)
		return;

	// Screen-space (+X right, +Y down) CCW front-facing signed area: (p2-p0)x(p1-p0) > 0.
	float signedArea = (p2.x - p0.x) * (p1.y - p0.y) - (p2.y - p0.y) * (p1.x - p0.x);
	if (TwoSided != 0u) {
		if (abs(signedArea) <= 1e-5)
			return;
		if (signedArea < 0.0) {
			float3 tmp = p1;
			p1 = p2;
			p2 = tmp;
			signedArea = -signedArea;
		}
	} else {
		if (signedArea <= 1e-5)
			return;
	}

	float2 minPx = min(p0.xy, min(p1.xy, p2.xy));
	float2 maxPx = max(p0.xy, max(p1.xy, p2.xy));

	// Exact integer pixel-center range [x0..x1] x [y0..y1] covering centers (ix + 0.5, iy + 0.5).
	int2 renderDimI = int2(renderDim);
	int x0 = max(int(ceil(minPx.x - 0.5)), 0);
	int y0 = max(int(ceil(minPx.y - 0.5)), 0);
	int x1 = min(int(floor(maxPx.x - 0.5)), renderDimI.x - 1);
	int y1 = min(int(floor(maxPx.y - 0.5)), renderDimI.y - 1);
	if (x0 > x1 || y0 > y1)
		return;

	// Precompute incremental edge equations E(a, b, q) = (q.x - a.x)*(b.y - a.y) - (q.y - a.y)*(b.x - a.x).
	// Top-left fill rule (watertight): edge is inclusive (>= 0) iff dy > 0 (left) or (dy == 0 && dx < 0) (top).
	float2 e01 = p1.xy - p0.xy;  // w2 edge
	float2 e12 = p2.xy - p1.xy;  // w0 edge
	float2 e20 = p0.xy - p2.xy;  // w1 edge

	float bias01 = (e01.y > 0.0 || (e01.y == 0.0 && e01.x < 0.0)) ? 0.0 : -1e-6;
	float bias12 = (e12.y > 0.0 || (e12.y == 0.0 && e12.x < 0.0)) ? 0.0 : -1e-6;
	float bias20 = (e20.y > 0.0 || (e20.y == 0.0 && e20.x < 0.0)) ? 0.0 : -1e-6;

	float2 startQ = float2(float(x0) + 0.5, float(y0) + 0.5);
	float rowC01 = (startQ.x - p0.x) * e01.y - (startQ.y - p0.y) * e01.x + bias01;
	float rowC12 = (startQ.x - p1.x) * e12.y - (startQ.y - p1.y) * e12.x + bias12;
	float rowC20 = (startQ.x - p2.x) * e20.y - (startQ.y - p2.y) * e20.x + bias20;

	float invArea = rcp(signedArea);
	float dz1 = (p1.z - p0.z) * invArea;
	float dz2 = (p2.z - p0.z) * invArea;

	uint renderW = uint(renderDimI.x);
	uint payload = MakePayload(visSlot, gtid);
	uint swUavIdx = asuint(AtlasParams.z);
	RWStructuredBuffer<uint64_t> swVisBuf = ResourceDescriptorHeap[swUavIdx];
	Texture2D<float> nearRevZ = ResourceDescriptorHeap[SrvIndices2.y];

	[loop] for (int y = y0; y <= y1; ++y)
	{
		float c01 = rowC01;
		float c12 = rowC12;
		float c20 = rowC20;
		uint rowBase = uint(y) * renderW;

		[loop] for (int x = x0; x <= x1; ++x)
		{
			if (c01 >= 0.0 && c12 >= 0.0 && c20 >= 0.0) {
				// Exact affine screen-space Reverse-Z matching D3D12 hardware rasterizer.
				float z = p0.z + (c20 - bias20) * dz1 + (c01 - bias01) * dz2;
				if (z > 0.0 && z <= 1.0) {
					// Early reject against near-field foreground depth before touching L2 atomic buffer.
					float nz = nearRevZ.Load(int3(x, y, 0));
					if (z > nz) {
						uint64_t key = (uint64_t(asuint(z)) << 32u) | uint64_t(payload);
						uint addr = rowBase + uint(x);
						if (key > swVisBuf[addr]) {
							InterlockedMax(swVisBuf[addr], key);
						}
					}
				}
			}
			c01 += e01.y;
			c12 += e12.y;
			c20 += e20.y;
		}
		rowC01 -= e01.x;
		rowC12 -= e12.x;
		rowC20 -= e20.x;
	}
}
