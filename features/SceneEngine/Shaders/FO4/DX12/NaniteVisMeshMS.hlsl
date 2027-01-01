// SPDX-License-Identifier: GPL-3.0-only
// @dxc-target: ms_6_6
// @dxc-entry: main
// Phase O2-3: Zero-LDS Single-Warp (32-thread) SM6.6 Bindless Hardware Mesh Shader for DistantNanite.
//   - Live RTX 4070 Ti profiling proved Zero-LDS direct-write outperforms software per-tri cull by ~0.4 ms
//     because freeing 2 KB LDS & barriers maximizes SM occupancy while the hardware Primitive Engine culls
//     backfaces, frustum, and zero-pixel-center triangles in 0 shader cycles.
//   - Handles all large opaque clusters (>= 36 px) + all alpha-tested foliage clusters via 2D Indirect DispatchMesh.

#include "NaniteVisCommon.hlsli"

cbuffer RootConsts : register(b0)
{
	uint BucketIndex;
	uint BaseVisSlot;
	uint BucketFlags;  // bit0 = twoSided, bit1 = alphaTest
	uint Pad0;
};

groupshared uint gsWaveMax[2];  // Only touched when WaveGetLaneCount() < 32 (Intel Wave16).

[numthreads(32, 1, 1)]
	[outputtopology("triangle")] void
	main(
		uint gtid : SV_GroupThreadID,
		uint3 gid : SV_GroupID,
		out vertices VisMeshVertOut verts[kMaxClusterVertsMesh],
		out indices uint3 tris[kMaxClusterTrisMesh],
		out primitives VisMeshPrimOut prims[kMaxClusterTrisMesh]) {
		ByteAddressBuffer countersSrv = ResourceDescriptorHeap[UavIndices1.w];
		uint4 meshArgs = countersSrv.Load4(kOffMeshArgsBase + BucketIndex * 16u);
		uint localSlot = gid.y * meshArgs.x + gid.x;
		bool isAlpha = (BucketFlags & 2u) != 0u;

		uint visSlot = BaseVisSlot + localSlot;
		SnanCluster cl = (SnanCluster)0;
		uint2 pair = uint2(0u, 0u);
		uint triCount = 0u;
		uint vertCount = 0u;
		uint3 triIdx0 = uint3(0u, 0u, 0u);
		uint3 triIdx1 = uint3(0u, 0u, 0u);
		uint t0 = gtid;
		uint t1 = gtid + 32u;

		if (localSlot < meshArgs.w) {
			StructuredBuffer<uint2> visibleClusters = ResourceDescriptorHeap[SrvIndices2.w];
			pair = visibleClusters[visSlot];
			StructuredBuffer<SnanCluster> clusters = ResourceDescriptorHeap[SrvIndices0.w];
			cl = clusters[pair.y];
			triCount = min(cl.TriCountMatFlags & 0xFFu, kMaxClusterTrisMesh);
			if (triCount > 0u) {
				Texture2D<uint4> triIndices = ResourceDescriptorHeap[SrvIndices1.y];
				uint localMaxV = 0u;
				if (t0 < triCount) {
					triIdx0 = LoadTriIndices3(triIndices, cl.FirstTriByte, t0);
					localMaxV = max(localMaxV, max(triIdx0.x, max(triIdx0.y, triIdx0.z)) + 1u);
				}
				if (t1 < triCount) {
					triIdx1 = LoadTriIndices3(triIndices, cl.FirstTriByte, t1);
					localMaxV = max(localMaxV, max(triIdx1.x, max(triIdx1.y, triIdx1.z)) + 1u);
				}
				uint wMax = WaveActiveMax(localMaxV);
				uint laneCount = WaveGetLaneCount();
				if (laneCount >= 32u) {
					vertCount = wMax;
				} else {
					uint wi = gtid / laneCount;
					if (WaveIsFirstLane()) {
						gsWaveMax[wi] = wMax;
					}
					GroupMemoryBarrierWithGroupSync();
					vertCount = max(gsWaveMax[0], gsWaveMax[1]);
				}
				vertCount = min(vertCount, kMaxClusterVertsMesh);
			}
		}

		uint outTris = (vertCount > 0u) ? triCount : 0u;
		SetMeshOutputCounts(vertCount, outTris);
		if (outTris == 0u) {
			return;
		}

		// Transform each unique vertex ONCE and write directly to hardware Mesh Output Buffer (0 B vertex LDS!).
		StructuredBuffer<SnanInstance> instances = ResourceDescriptorHeap[SrvIndices0.x];
		Texture2D<uint4> vertices = ResourceDescriptorHeap[SrvIndices1.x];
		uint instIdx = pair.x & kInstIdxMask;
		uint ditherCode = pair.x >> 24u;
		SnanInstance inst = instances[instIdx];
		float3 instTrans = float3(
			inst.Row0.w - EffectivePosAdjust.x,
			inst.Row1.w - EffectivePosAdjust.y,
			inst.Row2.w - EffectivePosAdjust.z);

		uint cFlags = (cl.TriCountMatFlags >> 8u) & 0xFFu;
		bool clusterHasAlpha = (cFlags & kClusterAlphaTest) != 0u;
		for (uint vi = gtid; vi < vertCount; vi += 32u) {
			SnanVertex v = LoadSnanVertex(vertices, cl.FirstVertex + vi);
			float3 lp = UnpackLocalPosition(cl, v);
			float3 wp = float3(
				dot(inst.Row0.xyz, lp) + instTrans.x,
				dot(inst.Row1.xyz, lp) + instTrans.y,
				dot(inst.Row2.xyz, lp) + instTrans.z);
			VisMeshVertOut vo;
			vo.Position = mul(WorldToClipRevZ, float4(wp, 1.0));
			vo.UV = (isAlpha && clusterHasAlpha) ? UnpackVertexUV(v) : float2(0.0, 0.0);
			verts[vi] = vo;
		}

		// MatPacked: [0..14] = albedoSlice, [15] = isFoliage (0xFFFF = kInvalidSlice), [16..23] = alphaRef8, [24..31] = ditherCode.
		uint matPacked = kInvalidSlice | (ditherCode << 24u);
		if (isAlpha && clusterHasAlpha) {
			StructuredBuffer<SnanMaterial> materials = ResourceDescriptorHeap[SrvIndices1.z];
			SnanMaterial mat = materials[(cl.TriCountMatFlags >> 16u) & 0xFFFFu];
			uint rawSlice = mat.SlicesPacked & 0xFFFFu;
			uint alphaRef8 = clamp((uint)round(saturate(mat.BaseColor.w) * 255.0), 1u, 254u);
			uint isFolBit = ((mat.FlagsAndPad & 4u) != 0u && rawSlice != kInvalidSlice) ? 0x8000u : 0u;
			matPacked = (rawSlice | isFolBit) | (alphaRef8 << 16u) | (ditherCode << 24u);
		}

		uint maxV = vertCount - 1u;
		if (t0 < outTris) {
			tris[t0] = min(triIdx0, maxV);
			VisMeshPrimOut p0;
			p0.Payload = MakePayload(visSlot, t0);
			p0.MatPacked = matPacked;
			prims[t0] = p0;
		}
		if (t1 < outTris) {
			tris[t1] = min(triIdx1, maxV);
			VisMeshPrimOut p1;
			p1.Payload = MakePayload(visSlot, t1);
			p1.MatPacked = matPacked;
			prims[t1] = p1;
		}
	}
