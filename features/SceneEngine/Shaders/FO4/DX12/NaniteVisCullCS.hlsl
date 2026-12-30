// SPDX-License-Identifier: GPL-3.0-only
// Phase D3-A: SM6.6 Wave-Compacted Distant Nanite Instance LOD Cut & 4-Bucket Tight Cluster Culling.
//   Mode 4: CS_ResetCounters          (zeros 32 bytes of counters in 1 thread -> 0.001 ms)
//   Mode 0: CS_InstanceCut            (216k+ instances -> CandidateClusters)
//   Mode 1: CS_FinalizeClusterCull    (writes DispatchIndirect args for Mode 2)
//   Mode 2: CS_ClusterCull            (Frustum + Cone + SharedHiZMax -> 4-bucket linear VisibleClusters)
//   Mode 3: CS_FinalizeDrawArgs       (writes 4x D3D12_DRAW_ARGUMENTS + Mode 5 pack dispatch args)
//   Mode 5: CS_PackSharedVisClusters  (coalesced 2-pair pack of live clusters -> 1024x1024 SharedVisClustersTex)

#include "NaniteVisCommon.hlsli"

cbuffer RootConsts : register(b0)
{
	uint Mode;
	uint Pad0;
	uint Pad1;
	uint Pad2;
};

bool IsCellLoaded(StructuredBuffer<uint> cellMask, uint cellPacked)
{
	if ((Counts.w & 4u) != 0u)
		return false;
	uint cx = cellPacked & 0xFFu;
	uint cy = (cellPacked >> 16u) & 0xFFu;
	uint bitIndex = (cy << 8u) | cx;
	uint word = cellMask[bitIndex >> 5u];
	return ((word >> (bitIndex & 31u)) & 1u) != 0u;
}

// Phase FL1b: Returns IGN dither fadeCode (1..127) if cellPacked is currently cross-fading across the 5x5 cell border, else 0.
uint FindCellTransitionFadeCode(StructuredBuffer<uint> cellMask, uint cellPacked)
{
	if ((Counts.w & 16u) == 0u || (Counts.w & 4u) != 0u)
		return 0u;
	uint count = min(cellMask[kCellMaskWords], 15u);
	if (count == 0u)
		return 0u;
	uint key = (cellPacked & 0xFFu) | (((cellPacked >> 16u) & 0xFFu) << 8u);
	[loop] for (uint i = 0u; i < count; ++i)
	{
		uint entry = cellMask[kCellMaskWords + 1u + i];
		if ((entry & 0xFFFFu) == key)
			return (entry >> 16u) & 0x7Fu;
	}
	return 0u;
}

bool SphereOutsideFrustum(float3 center, float radius)
{
	float r = radius * 1.02 + AtlasParams.w;
	[unroll] for (uint i = 0u; i < 6u; ++i)
	{
		if (dot(FrustumPlanes[i].xyz, center) + FrustumPlanes[i].w + r < 0.0)
			return true;
	}
	return false;
}

bool IsSphereOccludedByHiZ(float3 centerParentWorld, float radius)
{
	if ((Counts.w & 1u) == 0u || HiZParams.z <= 0.0 || HiZParams.w <= 0.0 || SrvIndices2.x == kInvalidDescriptor)
		return false;

	float3 relCenter = centerParentWorld - EffectivePosAdjust.xyz;
	float distSq = dot(relCenter, relCenter);
	float safeR = radius * 1.06 + 4.0 + EffectivePosAdjust.w * 2.0;
	if (distSq <= safeR * safeR)
		return false;

	float3 bmin = relCenter - radius;
	float3 bmax = relCenter + radius;
	float2 uvMin = float2(1.0, 1.0);
	float2 uvMax = float2(0.0, 0.0);
	float minClipZ = 1.0;

	[unroll] for (uint c = 0u; c < 8u; ++c)
	{
		float3 corner = float3(
			(c & 1u) ? bmax.x : bmin.x,
			(c & 2u) ? bmax.y : bmin.y,
			(c & 4u) ? bmax.z : bmin.z);
		float4 clip = mul(CullViewProj, float4(corner, 1.0));
		if (clip.w <= 1e-4)
			return false;
		float invW = rcp(clip.w);
		float2 ndc = clip.xy * invW;
		float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
		uvMin = min(uvMin, uv);
		uvMax = max(uvMax, uv);
		minClipZ = min(minClipZ, clip.z * invW);
	}

	if (uvMax.x < 0.0 || uvMax.y < 0.0 || uvMin.x > 1.0 || uvMin.y > 1.0)
		return false;
	if (minClipZ <= 0.0)
		return false;

	uvMin = saturate(uvMin);
	uvMax = saturate(uvMax);

	int2 maxHalfPx = max(int2(ceil(HiZParams.xy)) - 1, int2(0, 0));
	int2 pMinI = clamp(int2(floor(uvMin * HiZParams.xy)), int2(0, 0), maxHalfPx);
	int2 pMaxI = clamp(int2(floor(uvMax * HiZParams.xy)), int2(0, 0), maxHalfPx);
	int2 spanPx = max(pMaxI - pMinI + 1, int2(1, 1));
	uint mip = (uint)clamp(ceil(log2(float(max(spanPx.x, spanPx.y)))), 0.0, 7.0);

	int2 mipDim = max(int2(uint2(HiZParams.zw) >> mip), int2(1, 1));
	int2 tMin = clamp(pMinI >> mip, int2(0, 0), mipDim - 1);
	int2 tMax = clamp(pMaxI >> mip, int2(0, 0), mipDim - 1);

	if ((tMax.x - tMin.x) > 3 || (tMax.y - tMin.y) > 3)
		return false;

	Texture2D<float> hiZMax = ResourceDescriptorHeap[SrvIndices2.x];
	float maxOccZ = 0.0;
	[loop] for (int ty = tMin.y; ty <= tMax.y; ++ty)
	{
		[loop] for (int tx = tMin.x; tx <= tMax.x; ++tx)
		{
			maxOccZ = max(maxOccZ, hiZMax.Load(int3(tx, ty, mip)));
		}
	}

	if (maxOccZ >= 0.999995)
		return false;

	return minClipZ > maxOccZ + RenderParams.z;
}

bool IsClusterBackfacing(SnanInstance inst, float3 worldCenter, float worldRadius, uint packedCone, uint clusterFlags)
{
	if ((Counts.w & 2u) == 0u || (clusterFlags & kClusterTwoSided) != 0u)
		return false;
	uint cc = (packedCone >> 24u) & 0xFFu;
	if (cc >= 255u)
		return false;

	int ix = (int)(packedCone << 24u) >> 24;
	int iy = (int)(packedCone << 16u) >> 24;
	int iz = (int)(packedCone << 8u) >> 24;
	float3 localAxis = float3(ix, iy, iz) * (1.0 / 127.0);
	float3 worldAxis = float3(
		dot(inst.Row0.xyz, localAxis),
		dot(inst.Row1.xyz, localAxis),
		dot(inst.Row2.xyz, localAxis));
	float axisLen = length(worldAxis);
	if (axisLen <= 1e-4)
		return false;
	worldAxis /= axisLen;

	float cutoff = (float(cc) / 254.0) * 2.0 - 1.0;
	float3 toCluster = worldCenter - EffectiveEyeWorld.xyz;
	float dist = length(toCluster);
	return dot(toCluster, worldAxis) >= cutoff * dist + worldRadius * 1.06 + 4.0;
}

uint4 MakeMeshArgs(uint count)
{
	if (count == 0u)
		return uint4(0u, 0u, 1u, 0u);
	// D3D12 guarantees ThreadGroupCountX <= 65535; split counts > 32768 into compact 2D grids (<= 16 rows for 524288).
	uint gy = (count <= 32768u) ? 1u : ((count + 32767u) >> 15u);
	uint gx = (count + gy - 1u) / gy;
	return uint4(gx, gy, 1u, count);
}

[numthreads(64, 1, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	RWByteAddressBuffer counters = ResourceDescriptorHeap[UavIndices0.x];

	if (Mode == 4u) {
		if (dtid.x == 0u) {
			counters.Store4(0u, uint4(0u, 0u, 0u, 0u));
			counters.Store4(16u, uint4(0u, 0u, 0u, 0u));
		}
		return;
	}

	if (Mode == 1u) {
		if (dtid.x == 0u) {
			uint candCount = min(counters.Load(kOffCandidateCount), Counts.y);
			uint groupsX = (candCount + 63u) / 64u;
			counters.Store3(kOffClusterCullArgs, uint3(groupsX, 1u, 1u));
		}
		return;
	}

	if (Mode == 3u) {
		if (dtid.x == 0u) {
			uint c0 = min(counters.Load(kOffBucketCountBase + 0u), Counts.z);
			uint c1 = min(counters.Load(kOffBucketCountBase + 4u), Counts.z);
			uint c2 = min(counters.Load(kOffBucketCountBase + 8u), Counts.z);
			uint c3 = min(counters.Load(kOffBucketCountBase + 12u), Counts.z);
			// SW micro-cluster counts grow downward from the top of Buckets 0 & 1 (zero extra SharedVisClustersTex VRAM!).
			uint sw0 = min(counters.Load(kOffSwBucketCountBase + 0u), Counts.z - c0);
			uint sw1 = min(counters.Load(kOffSwBucketCountBase + 4u), Counts.z - c1);

			// D3D12_DRAW_ARGUMENTS (VS fallback)
			counters.Store4(kOffDrawArgsBase + 0u, uint4(kMaxClusterVertsDraw, c0, 0u, 0u));
			counters.Store4(kOffDrawArgsBase + 16u, uint4(kMaxClusterVertsDraw, c1, 0u, 0u));
			counters.Store4(kOffDrawArgsBase + 32u, uint4(kMaxClusterVertsDraw, c2, 0u, 0u));
			counters.Store4(kOffDrawArgsBase + 48u, uint4(kMaxClusterVertsDraw, c3, 0u, 0u));

			// Coalesced 2-pair pack metadata for all 4 HW ranges + 2 SW top-of-bucket ranges.
			uint e0 = (c0 + 1u) >> 1u;
			uint e1 = e0 + ((c1 + 1u) >> 1u);
			uint e2 = e1 + ((c2 + 1u) >> 1u);
			uint e3 = e2 + ((c3 + 1u) >> 1u);
			// SW range [Counts.z - sw .. Counts.z - 1] spans texels [firstTex .. (Counts.z/2) - 1].
			uint sw0Pairs = (sw0 > 0u) ? ((Counts.z >> 1u) - ((Counts.z - sw0) >> 1u)) : 0u;
			uint sw1Pairs = (sw1 > 0u) ? ((Counts.z >> 1u) - ((Counts.z - sw1) >> 1u)) : 0u;
			uint eSw0 = e3 + sw0Pairs;
			uint totalPairs = eSw0 + sw1Pairs;

			counters.Store4(kOffPackMeta, uint4(e0, e1, e2, e3));
			counters.Store4(kOffPackDispatchArgs, uint4((totalPairs + 63u) / 64u, 1u, 1u, totalPairs));
			counters.Store4(kOffPackMetaSw, uint4(eSw0, totalPairs, sw0, sw1));

			// 4 x D3D12_DISPATCH_MESH_ARGUMENTS + exact cluster count in .w (2D grid obeying X <= 65535).
			counters.Store4(kOffMeshArgsBase + 0u, MakeMeshArgs(c0));
			counters.Store4(kOffMeshArgsBase + 16u, MakeMeshArgs(c1));
			counters.Store4(kOffMeshArgsBase + 32u, MakeMeshArgs(c2));
			counters.Store4(kOffMeshArgsBase + 48u, MakeMeshArgs(c3));

			// 2 x D3D12_DISPATCH_ARGUMENTS for O2-5 SW Raster (Opaque1S_SW, Opaque2S_SW; 2D grid obeying X <= 65535).
			counters.Store4(kOffSwArgsBase + 0u, MakeMeshArgs(sw0));
			counters.Store4(kOffSwArgsBase + 16u, MakeMeshArgs(sw1));
		}
		return;
	}

	if (Mode == 5u) {
		uint4 meta = counters.Load4(kOffPackMeta);
		uint4 metaSw = counters.Load4(kOffPackMetaSw);
		uint tid = dtid.x;
		if (tid >= metaSw.y)
			return;

		uint globalSlot0 = 0u;
		if (tid < meta.w) {
			uint b = 0u;
			uint localPair = tid;
			if (tid < meta.x) {
				b = 0u;
				localPair = tid;
			} else if (tid < meta.y) {
				b = 1u;
				localPair = tid - meta.x;
			} else if (tid < meta.z) {
				b = 2u;
				localPair = tid - meta.y;
			} else {
				b = 3u;
				localPair = tid - meta.z;
			}
			globalSlot0 = b * kMaxClustersPerBucket + (localPair << 1u);
		} else {
			uint swB = (tid < metaSw.x) ? 0u : 1u;
			uint swCount = (swB == 0u) ? metaSw.z : metaSw.w;
			uint swPairIdx = (swB == 0u) ? (tid - meta.w) : (tid - metaSw.x);
			uint firstEvenSlot = (Counts.z - swCount) & ~1u;
			globalSlot0 = swB * kMaxClustersPerBucket + firstEvenSlot + (swPairIdx << 1u);
		}

		RWStructuredBuffer<uint2> visIn = ResourceDescriptorHeap[UavIndices0.z];
		RWTexture2D<uint4> sharedVisClusters = ResourceDescriptorHeap[UavIndices0.w];

		uint2 pair0 = visIn[globalSlot0];
		uint2 pair1 = visIn[globalSlot0 + 1u];
		uint texIdx = globalSlot0 >> 1u;  // 0..1048575 -> 1024x1024 R32G32B32A32_UINT (2 pairs/texel)
		sharedVisClusters[uint2(texIdx & 1023u, texIdx >> 10u)] = uint4(pair0.x, pair0.y, pair1.x, pair1.y);
		return;
	}

	StructuredBuffer<SnanInstance> instances = ResourceDescriptorHeap[SrvIndices0.x];
	StructuredBuffer<SnanMesh> meshes = ResourceDescriptorHeap[SrvIndices0.y];
	StructuredBuffer<SnanClusterGroup> groups = ResourceDescriptorHeap[SrvIndices0.z];
	StructuredBuffer<SnanCluster> clusters = ResourceDescriptorHeap[SrvIndices0.w];

	if (Mode == 0u) {
		uint instIdx = dtid.x;
		uint emitCount0 = 0u;
		uint firstCluster0 = 0u;
		uint ditherCode0 = 0u;
		uint emitCount1 = 0u;
		uint firstCluster1 = 0u;
		uint ditherCode1 = 0u;

		if (instIdx < Counts.x) {
			SnanInstance inst = instances[instIdx];
			StructuredBuffer<uint> cellMask = ResourceDescriptorHeap[SrvIndices1.w];
			uint cellFadeCode = FindCellTransitionFadeCode(cellMask, inst.CellPacked);
			bool cellLoaded = ((Counts.w & 4u) == 0u) && IsCellLoaded(cellMask, inst.CellPacked);
			bool alive = (inst.WorldSphere.w > 0.0) && (!cellLoaded || cellFadeCode != 0u);
			if (alive) {
				float3 delta = inst.WorldSphere.xyz - EffectiveEyeWorld.xyz;
				float dist = max(1.0, length(delta) - inst.WorldSphere.w);
				if (RenderParams.w > 0.0 && dist > RenderParams.w)
					alive = false;
				if (alive && SphereOutsideFrustum(inst.WorldSphere.xyz, inst.WorldSphere.w))
					alive = false;

				if (alive) {
					float distM = dist * (1.0 / 70.0);
					float midBlend = smoothstep(220.0, 1200.0, distM);
					float farBlend = smoothstep(1200.0, 2800.0, distM);
					float projScale = EffectiveEyeWorld.w / dist;
					float minDiamPx = 2.5 + 3.5 * midBlend + 2.0 * farBlend;
					if (inst.WorldSphere.w * 2.0 * projScale < minDiamPx)
						alive = false;

					if (alive && IsSphereOccludedByHiZ(inst.WorldSphere.xyz, inst.WorldSphere.w))
						alive = false;

					if (alive) {
						SnanMesh mesh = meshes[inst.MeshId];
						if (mesh.GroupCount > 0u) {
							float baseErr = max(0.25, WorldOffsetAndError.w);
							float errThresh = baseErr * (1.0 + 3.0 * midBlend + 2.0 * farBlend);
							uint chosenLocal = mesh.GroupCount - 1u;
							[loop] for (uint g = 0u; g < mesh.GroupCount; ++g)
							{
								SnanClusterGroup grp = groups[mesh.FirstGroup + g];
								float errPx = grp.ClusterError * inst.UniformScale * projScale;
								float parentErrPx = grp.ParentError * inst.UniformScale * projScale;
								if (errPx <= errThresh && parentErrPx > errThresh) {
									chosenLocal = g;
									break;
								}
							}
							SnanClusterGroup sel = groups[mesh.FirstGroup + chosenLocal];
							emitCount0 = sel.ClusterCount;
							firstCluster0 = sel.FirstCluster;
							ditherCode0 = cellFadeCode;

							// Phase FL1b: UE5 complementary IGN DitheredLODTransition across [0.80 .. 1.20] * errThresh!
							// Smoothly morphs L0 <-> L1 <-> L2 pixel-by-pixel with zero 1-frame snap and zero overlap.
							if (cellFadeCode == 0u && mesh.GroupCount > 1u) {
								float selErrPx = sel.ClusterError * inst.UniformScale * projScale;
								float selParentPx = sel.ParentError * inst.UniformScale * projScale;
								if (chosenLocal + 1u < mesh.GroupCount && selParentPx < errThresh * 1.20) {
									float u = saturate((selParentPx / errThresh - 0.80) * 2.5);
									uint fc = clamp((uint)round(u * 128.0), 1u, 127u);
									SnanClusterGroup coarse = groups[mesh.FirstGroup + chosenLocal + 1u];
									ditherCode0 = fc;
									emitCount1 = coarse.ClusterCount;
									firstCluster1 = coarse.FirstCluster;
									ditherCode1 = fc | 0x80u;
								} else if (chosenLocal > 0u && selErrPx > errThresh * 0.80) {
									float u = saturate((selErrPx / errThresh - 0.80) * 2.5);
									uint fc = clamp((uint)round(u * 128.0), 1u, 127u);
									SnanClusterGroup fine = groups[mesh.FirstGroup + chosenLocal - 1u];
									ditherCode0 = fc | 0x80u;
									emitCount1 = fine.ClusterCount;
									firstCluster1 = fine.FirstCluster;
									ditherCode1 = fc;
								}
							}
						}
					}
				}
			}
		}

		// Wave-level single-atomic compaction (32x fewer global InterlockedAdds than D3D11 SM5.0).
		uint emitTotal = emitCount0 + emitCount1;
		uint waveTotal = WaveActiveSum(emitTotal);
		uint waveBase = 0u;
		if (waveTotal > 0u && WaveIsFirstLane()) {
			counters.InterlockedAdd(kOffCandidateCount, waveTotal, waveBase);
		}
		waveBase = WaveReadLaneFirst(waveBase);
		uint laneBase = waveBase + WavePrefixSum(emitTotal);

		if (emitTotal > 0u && laneBase < Counts.y) {
			RWStructuredBuffer<uint2> candOut = ResourceDescriptorHeap[UavIndices0.y];
			uint packed0 = (instIdx & kInstIdxMask) | (ditherCode0 << 24u);
			uint c0 = min(emitCount0, Counts.y - laneBase);
			[loop] for (uint c = 0u; c < c0; ++c)
			{
				candOut[laneBase + c] = uint2(packed0, firstCluster0 + c);
			}
			uint base1 = laneBase + c0;
			if (emitCount1 > 0u && base1 < Counts.y) {
				uint packed1 = (instIdx & kInstIdxMask) | (ditherCode1 << 24u);
				uint c1 = min(emitCount1, Counts.y - base1);
				[loop] for (uint c = 0u; c < c1; ++c)
				{
					candOut[base1 + c] = uint2(packed1, firstCluster1 + c);
				}
			}
		}
		return;
	}

	// Mode 2: Tight cluster culling -> 4 HW buckets + 2 O2-5 SW micro-cluster buckets (top of Buckets 0 & 1).
	uint candCount = min(counters.Load(kOffCandidateCount), Counts.y);
	uint tid = dtid.x;
	bool keepHw = false;
	bool keepSw = false;
	uint bucket = 0u;
	uint2 pair = uint2(0u, 0u);

	if (tid < candCount) {
		RWStructuredBuffer<uint2> candIn = ResourceDescriptorHeap[UavIndices0.y];
		pair = candIn[tid];
		uint instIdx = pair.x & kInstIdxMask;
		uint ditherCode = pair.x >> 24u;
		SnanInstance inst = instances[instIdx];
		SnanCluster cl = clusters[pair.y];
		uint triCount = cl.TriCountMatFlags & 0xFFu;
		if (triCount > 0u) {
			float3 worldCenter = float3(
				dot(inst.Row0.xyz, cl.BoundSphere.xyz) + inst.Row0.w,
				dot(inst.Row1.xyz, cl.BoundSphere.xyz) + inst.Row1.w,
				dot(inst.Row2.xyz, cl.BoundSphere.xyz) + inst.Row2.w);
			float worldRadius = cl.BoundSphere.w * inst.UniformScale;
			uint cFlags = (cl.TriCountMatFlags >> 8u) & 0xFFu;

			// O2-2 + FL1-3: Resolution-independent per-cluster sub-pixel culling beyond 350 m.
			// Use a more conservative floor on foliage clusters (bit 2 = kClusterFoliage) to prevent distant crown pop/speckling.
			float clDist = max(1.0, length(worldCenter - EffectiveEyeWorld.xyz) - worldRadius);
			float clDistM = clDist * (1.0 / 70.0);
			float clFarBlend = smoothstep(350.0, 1800.0, clDistM);
			bool isFoliageCl = (cFlags & (1u << 2)) != 0u;
			float minClDiamPx = clFarBlend * (isFoliageCl ? 0.45 : 1.15);
			float clDiamPx = (worldRadius * 2.0 * EffectiveEyeWorld.w) / clDist;
			bool subPixel = (minClDiamPx > 0.0) && (clDiamPx < minClDiamPx);

			if (!subPixel &&
				!SphereOutsideFrustum(worldCenter, worldRadius) &&
				!IsClusterBackfacing(inst, worldCenter, worldRadius, cl.PackedCone, cFlags) &&
				!IsSphereOccludedByHiZ(worldCenter, worldRadius)) {
				bool isAlpha = (cFlags & kClusterAlphaTest) != 0u;
				bool isTwoSided = (cFlags & kClusterTwoSided) != 0u;
				bool needsAlphaPs = isAlpha || (ditherCode != 0u);
				// O2-5: Route pure opaque non-transitioning micro-clusters (< 36 px) to SM6.6 SW rasterizer.
				bool routeSw = ((Counts.w & 8u) != 0u) && !needsAlphaPs &&
				               (clDist > worldRadius * 1.5 + 128.0) && (clDiamPx < 36.0);
				if (routeSw) {
					keepSw = true;
					bucket = isTwoSided ? 1u : 0u;
				} else {
					keepHw = true;
					bucket = (needsAlphaPs ? 2u : 0u) | (isTwoSided ? 1u : 0u);
				}
			}
		}
	}

	RWStructuredBuffer<uint2> visOut = ResourceDescriptorHeap[UavIndices0.z];

	[unroll] for (uint b = 0u; b < 4u; ++b)
	{
		bool inB = keepHw && (bucket == b);
		uint wCount = WaveActiveCountBits(inB);
		uint wBase = 0u;
		if (wCount > 0u && WaveIsFirstLane()) {
			counters.InterlockedAdd(kOffBucketCountBase + b * 4u, wCount, wBase);
		}
		wBase = WaveReadLaneFirst(wBase);
		if (inB) {
			uint localSlot = wBase + WavePrefixCountBits(inB);
			if (localSlot < Counts.z) {
				uint globalSlot = b * kMaxClustersPerBucket + localSlot;
				visOut[globalSlot] = pair;
			}
		}
	}

	if ((Counts.w & 8u) != 0u) {
		[unroll] for (uint sb = 0u; sb < 2u; ++sb)
		{
			bool inSw = keepSw && (bucket == sb);
			uint wCount = WaveActiveCountBits(inSw);
			uint wBase = 0u;
			if (wCount > 0u && WaveIsFirstLane()) {
				counters.InterlockedAdd(kOffSwBucketCountBase + sb * 4u, wCount, wBase);
			}
			wBase = WaveReadLaneFirst(wBase);
			if (inSw) {
				uint swIdx = wBase + WavePrefixCountBits(inSw);
				if (swIdx < Counts.z) {
					// Grow downward from top of Bucket 0/1 so HW & SW share VisibleClusters with zero extra VRAM!
					uint localSlot = (Counts.z - 1u) - swIdx;
					uint globalSlot = sb * kMaxClustersPerBucket + localSlot;
					visOut[globalSlot] = pair;
				}
			}
		}
	}
}
