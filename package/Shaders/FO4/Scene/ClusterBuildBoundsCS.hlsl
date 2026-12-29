// SPDX-License-Identifier: GPL-3.0-only
// Phase G1: Zero-copy GPU 64-triangle Cluster Bounds & Normal Cone builder.
// Reads FO4's 8 engine raw vertex/index heaps directly on GPU (0 CPU staging readbacks, 0 vertex copies)
// and runs ONLY for newly registered or moved clusters (0.000 ms/frame steady state).

cbuffer BuildParams : register(b0)
{
	uint DirtyCount;
	uint JobOffset;
	uint2 Pad0;
};

// Mirrors OccluderBatch.h BatchRecord (96 bytes).
struct Record
{
	float4 World[4];
	uint VertexOffset;
	uint IndexOffset;
	uint SlotOffset;
	uint Heaps;  // vertex | index << 4 | slot << 8 | half position << 12
	uint Stride;
	uint IndexCount;
	uint TrianglesPerSlot;
	uint InstanceBase;
};

struct MergedInstance
{
	float4 Row0;
	float4 Row1;
	float4 Row2;
	float4 PositionScale;
	float4 Unused;
};

struct BuildJob
{
	uint ClusterIndex;
	uint RecordSlot;
	uint FirstIndexAndCount;  // low 24 = firstIndex, high 8 = indexCount (<= 192)
	uint GroupAndFlags;       // low 12 = drawGroup, bits 12..19 = StaticInstanceFlags
};

// Mirrors ClusterGeometryPool.h ClusterMeta (32 bytes).
struct ClusterMeta
{
	float4 BoundSphere;  // xyz = tight world-space center, w = tight world-space radius
	uint PackedCone;     // s8 axis.xyz | u8 cutoff (255 = degenerate / two-sided -> never cone-culled)
	uint RecordSlot;
	uint FirstIndexAndCount;
	uint GroupAndFlags;
};

ByteAddressBuffer Heap0 : register(t0);
ByteAddressBuffer Heap1 : register(t1);
ByteAddressBuffer Heap2 : register(t2);
ByteAddressBuffer Heap3 : register(t3);
ByteAddressBuffer Heap4 : register(t4);
ByteAddressBuffer Heap5 : register(t5);
ByteAddressBuffer Heap6 : register(t6);
ByteAddressBuffer Heap7 : register(t7);
StructuredBuffer<MergedInstance> Instances : register(t8);
StructuredBuffer<Record> Records : register(t9);
StructuredBuffer<BuildJob> Jobs : register(t10);

RWStructuredBuffer<ClusterMeta> Clusters : register(u0);

#define HEAP_SWITCH(call)  \
	switch (heap) {        \
	case 0:                \
		return Heap0.call; \
	case 1:                \
		return Heap1.call; \
	case 2:                \
		return Heap2.call; \
	case 3:                \
		return Heap3.call; \
	case 4:                \
		return Heap4.call; \
	case 5:                \
		return Heap5.call; \
	case 6:                \
		return Heap6.call; \
	default:               \
		return Heap7.call; \
	}

uint HeapLoad(uint heap, uint address){ HEAP_SWITCH(Load(address)) } uint2 HeapLoad2(uint heap, uint address){ HEAP_SWITCH(Load2(address)) } uint3 HeapLoad3(uint heap, uint address){ HEAP_SWITCH(Load3(address)) }

uint LoadU16(uint heap, uint base, uint index)
{
	uint packed = HeapLoad(heap, base + 2u * index - 2u * (index & 1u));
	return (index & 1u) ? (packed >> 16u) : (packed & 0xffffu);
}

float3 LoadWorldVertex(Record rec, uint index, bool isMerge)
{
	uint vertexHeap = rec.Heaps & 0xfu;
	uint indexHeap = (rec.Heaps >> 4u) & 0xfu;
	uint vIdx = LoadU16(indexHeap, rec.IndexOffset, index);
	uint vAddr = rec.VertexOffset + vIdx * rec.Stride;

	float3 localPos;
	if (isMerge) {
		uint2 packedPos = HeapLoad2(vertexHeap, vAddr);
		float3 shapePos = float3(
			f16tof32(packedPos.x),
			f16tof32(packedPos.x >> 16u),
			f16tof32(packedPos.y));
		uint slotHeap = (rec.Heaps >> 8u) & 0xfu;
		uint instSlot = index / max(rec.TrianglesPerSlot * 3u, 3u);
		uint mergedInst = LoadU16(slotHeap, rec.SlotOffset, instSlot);
		MergedInstance inst = Instances[rec.InstanceBase + mergedInst];
		float3 instPos = float3(
			dot(shapePos, float3(inst.Row0.x, inst.Row1.x, inst.Row2.x)),
			dot(shapePos, float3(inst.Row0.y, inst.Row1.y, inst.Row2.y)),
			dot(shapePos, float3(inst.Row0.z, inst.Row1.z, inst.Row2.z)));
		localPos = inst.PositionScale.w * instPos + inst.PositionScale.xyz;
	} else if (rec.Heaps & 0x1000u) {
		uint2 packedPos = HeapLoad2(vertexHeap, vAddr);
		localPos = float3(
			f16tof32(packedPos.x),
			f16tof32(packedPos.x >> 16u),
			f16tof32(packedPos.y));
	} else {
		localPos = asfloat(HeapLoad3(vertexHeap, vAddr));
	}

	float4 p = float4(localPos, 1.0);
	return float3(dot(rec.World[0], p), dot(rec.World[1], p), dot(rec.World[2], p));
}

groupshared float3 gsMin[64];
groupshared float3 gsMax[64];
groupshared float3 gsNormalSum[64];
groupshared float gsMaxDistSq[64];
groupshared float gsMinDot[64];

static const uint kFlagTwoSided = 1u << 3;
static const uint kFlagMergeInstanced = 1u << 4;

[numthreads(64, 1, 1)] void main(uint3 gid : SV_GroupID, uint gtid : SV_GroupThreadID) {
	uint jobIdx = JobOffset + gid.x;
	if (jobIdx >= DirtyCount)
		return;

	BuildJob job = Jobs[jobIdx];
	uint firstIndex = job.FirstIndexAndCount & 0xFFFFFFu;
	uint indexCount = (job.FirstIndexAndCount >> 24u) & 0xFFu;
	if (indexCount == 0u) {
		if (gtid == 0u) {
			ClusterMeta cleared;
			cleared.BoundSphere = float4(0.0, 0.0, 0.0, 0.0);
			cleared.PackedCone = 0xFF000000u;
			cleared.RecordSlot = 0u;
			cleared.FirstIndexAndCount = 0u;
			cleared.GroupAndFlags = 0u;
			Clusters[job.ClusterIndex] = cleared;
		}
		return;
	}

	Record rec = Records[job.RecordSlot];
	uint triCount = min(indexCount / 3u, 64u);
	uint instFlags = (job.GroupAndFlags >> 12u) & 0xFFu;
	bool isMerge = (instFlags & kFlagMergeInstanced) != 0u;
	bool isTwoSided = (instFlags & kFlagTwoSided) != 0u;

	float3 v0 = 0.0, v1 = 0.0, v2 = 0.0;
	bool validTri = (gtid < triCount) && (firstIndex + gtid * 3u + 2u < rec.IndexCount);
	float3 tMin = float3(3.4e38, 3.4e38, 3.4e38);
	float3 tMax = float3(-3.4e38, -3.4e38, -3.4e38);
	float3 fNorm = float3(0.0, 0.0, 0.0);

	if (validTri) {
		uint base = firstIndex + gtid * 3u;
		v0 = LoadWorldVertex(rec, base + 0u, isMerge);
		v1 = LoadWorldVertex(rec, base + 1u, isMerge);
		v2 = LoadWorldVertex(rec, base + 2u, isMerge);
		tMin = min(v0, min(v1, v2));
		tMax = max(v0, max(v1, v2));
		float3 cr = cross(v1 - v0, v2 - v0);
		float len = length(cr);
		if (len > 1e-6)
			fNorm = cr / len;
	}

	gsMin[gtid] = tMin;
	gsMax[gtid] = tMax;
	gsNormalSum[gtid] = fNorm;
	GroupMemoryBarrierWithGroupSync();

	[unroll] for (uint stride = 32u; stride > 0u; stride >>= 1u)
	{
		if (gtid < stride) {
			gsMin[gtid] = min(gsMin[gtid], gsMin[gtid + stride]);
			gsMax[gtid] = max(gsMax[gtid], gsMax[gtid + stride]);
			gsNormalSum[gtid] += gsNormalSum[gtid + stride];
		}
		GroupMemoryBarrierWithGroupSync();
	}

	float3 center = 0.5 * (gsMin[0] + gsMax[0]);
	float3 avgNorm = gsNormalSum[0];
	float avgLen = length(avgNorm);
	bool coneValid = !isTwoSided && (avgLen > 1e-4);
	float3 coneAxis = coneValid ? (avgNorm / avgLen) : float3(0.0, 0.0, 1.0);

	float distSq = 0.0;
	float minDot = 1.0;
	if (validTri) {
		float3 d0 = v0 - center;
		float3 d1 = v1 - center;
		float3 d2 = v2 - center;
		distSq = max(dot(d0, d0), max(dot(d1, d1), dot(d2, d2)));
		if (coneValid && dot(fNorm, fNorm) > 0.5)
			minDot = dot(fNorm, coneAxis);
	}

	gsMaxDistSq[gtid] = distSq;
	gsMinDot[gtid] = minDot;
	GroupMemoryBarrierWithGroupSync();

	[unroll] for (uint stride2 = 32u; stride2 > 0u; stride2 >>= 1u)
	{
		if (gtid < stride2) {
			gsMaxDistSq[gtid] = max(gsMaxDistSq[gtid], gsMaxDistSq[gtid + stride2]);
			gsMinDot[gtid] = min(gsMinDot[gtid], gsMinDot[gtid + stride2]);
		}
		GroupMemoryBarrierWithGroupSync();
	}

	if (gtid == 0u) {
		ClusterMeta meta;
		float radius = (triCount > 0u && gsMin[0].x <= gsMax[0].x) ? sqrt(max(gsMaxDistSq[0], 0.0)) : 0.0;
		meta.BoundSphere = float4(center, radius);

		// Pack normal cone (Zeux / meshoptimizer convention): cutoff = sin(halfAngle) + eps = sqrt(1 - minDot^2).
		// If minDot <= 0.05 (cone half-angle >= ~87 deg) or two-sided, store cutoff = 255 (never cone-culled).
		uint packedCone = 0xFF000000u;
		if (coneValid && gsMinDot[0] > 0.05) {
			float sinHalf = sqrt(saturate(1.0 - gsMinDot[0] * gsMinDot[0]));
			float cutoff = saturate(sinHalf + 0.02);
			uint cx = (uint)clamp(round(coneAxis.x * 127.0 + 127.0), 0.0, 254.0);
			uint cy = (uint)clamp(round(coneAxis.y * 127.0 + 127.0), 0.0, 254.0);
			uint cz = (uint)clamp(round(coneAxis.z * 127.0 + 127.0), 0.0, 254.0);
			uint cc = (uint)clamp(ceil(cutoff * 254.0), 0.0, 254.0);
			packedCone = cx | (cy << 8u) | (cz << 16u) | (cc << 24u);
		}
		meta.PackedCone = packedCone;
		meta.RecordSlot = job.RecordSlot;
		meta.FirstIndexAndCount = job.FirstIndexAndCount;
		meta.GroupAndFlags = job.GroupAndFlags;
		Clusters[job.ClusterIndex] = meta;
	}
}
