// SPDX-License-Identifier: GPL-3.0-only
// Phase G1: Pure D3D11 SM5.0 GPU Cluster Culling for:
//   1. Perspective Two-Phase Hi-Z Z-Prepass (CS_CullPerspectivePhase1 -> CS_FinalizePhase2Args -> CS_CullPerspectivePhase2)
//   2. Orthographic Sun 3-Cascade Shadows (CS_CullOrthoShadow) with Sub-Texel radius culling.

cbuffer ClusterCullCB : register(b0)
{
	row_major float4x4 CullViewProj;  // Perspective: CameraViewProj (curr or prev); Shadow: WorldToShadow (row-vector)
	float4 FrustumPlanes[6];          // World-space normalized planes (xyz = inward normal, w = offset)
	float4 CameraPos;                 // xyz = world camera pos (relative origin for CullViewProj), w = nearPlane
	float4 HiZParams;                 // xy = halfRenderDim (pixels), zw = HiZMaxMip0Dim (padded texels)
	uint4 Counts;                     // x = ClusterSlots, y = RequiredFlags, z = ForbiddenFlags, w = Options (bit0=hasHiZ, bit1=coneCull, bit2=alphaAllowed)
	float4 ShadowParams;              // x = minClusterRadius, y = depthEpsilon, z = spherePad, w = maxGroupCount
	float4 EyeWorldPos;               // xyz = current-frame camera world origin (for exact backface normal-cone culling)
};

// Mirrors ClusterGeometryPool.h ClusterMeta (32 bytes).
struct ClusterMeta
{
	float4 BoundSphere;  // xyz = world center, w = world radius
	uint PackedCone;
	uint RecordSlot;
	uint FirstIndexAndCount;  // low 24 = firstIndex, high 8 = indexCount
	uint GroupAndFlags;       // low 12 = drawGroup, bits 12..19 = StaticInstanceFlags
};

static const uint kArgsHeaderWords = 4u;  // word0 = visibleClusters, word1 = candidateClusters, word2 = culledFrustum, word3 = culledHiZ
static const uint kArgsStrideBytes = 16u;

StructuredBuffer<ClusterMeta> Clusters : register(t0);
StructuredBuffer<uint> InstanceActiveMask : register(t1);
StructuredBuffer<uint> GroupBase : register(t2);
Texture2D<float> HiZMax : register(t3);
StructuredBuffer<uint> CandidateIn : register(t4);
StructuredBuffer<uint> Phase2Meta : register(t5);
// Phase G2: maps OccluderRecordTable recordSlot -> MaterialBucketPool bucketId (0xFFFFFFFF = ineligible).
StructuredBuffer<uint> SlotToBucket : register(t6);

RWByteAddressBuffer DrawArgs : register(u0);
RWStructuredBuffer<uint2> VisibleChunks : register(u1);
RWStructuredBuffer<uint> CandidateOut : register(u2);
RWByteAddressBuffer Phase2DispatchArgs : register(u3);
RWStructuredBuffer<uint> Phase2MetaOut : register(u4);

bool IsInstanceActive(uint recordSlot)
{
	uint word = InstanceActiveMask[recordSlot >> 5u];
	return ((word >> (recordSlot & 31u)) & 1u) != 0u;
}

bool SphereOutsideFrustum(float3 center, float radius)
{
	float r = radius * 1.01 + ShadowParams.z;
	[unroll] for (uint i = 0u; i < 6u; ++i)
	{
		if (dot(FrustumPlanes[i].xyz, center) + FrustumPlanes[i].w + r < 0.0)
			return true;
	}
	return false;
}

// Conservative screen-space AABB test against Standard-Z SharedHiZMax (0 = near, 1 = far).
// Returns true ONLY when the entire bounding sphere is strictly behind solid opaque geometry.
bool IsSphereOccludedByHiZ(float3 centerWorld, float radius)
{
	if ((Counts.w & 1u) == 0u || HiZParams.z <= 0.0 || HiZParams.w <= 0.0)
		return false;

	float3 relCenter = centerWorld - CameraPos.xyz;
	// If the camera is inside or very close to the bounding sphere, never cull.
	float distSq = dot(relCenter, relCenter);
	float safeR = radius * 1.04 + 2.0 + CameraPos.w * 1.5;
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

	// Clamp half-res coordinates strictly inside [0 .. activeHalfDim - 1] before mip shift so uvMax == 1.0
	// never overreads unwritten 0.0 border texels when render resolution < allocated Hi-Z (e.g. DLSS-SR).
	int2 maxHalfPx = max(int2(ceil(HiZParams.xy)) - 1, int2(0, 0));
	int2 pMinI = clamp(int2(floor(uvMin * HiZParams.xy)), int2(0, 0), maxHalfPx);
	int2 pMaxI = clamp(int2(floor(uvMax * HiZParams.xy)), int2(0, 0), maxHalfPx);
	int2 spanPx = max(pMaxI - pMinI + 1, int2(1, 1));
	uint mip = (uint)clamp(ceil(log2(float(max(spanPx.x, spanPx.y)))), 0.0, 7.0);

	int2 mipDim = max(int2(uint2(HiZParams.zw) >> mip), int2(1, 1));
	int2 tMin = clamp(pMinI >> mip, int2(0, 0), mipDim - 1);
	int2 tMax = clamp(pMaxI >> mip, int2(0, 0), mipDim - 1);

	// Never skip interior texels when screen AABB exceeds 2x2 mip-7 texels (> 512 px full-res):
	// scan every covered texel up to 4x4 at mip 7, and conservatively skip Hi-Z cull for giant (> 1024 px) clusters
	// so looking through doorways/pillars indoors never falsely culls a visible far wall or room module.
	if ((tMax.x - tMin.x) > 3 || (tMax.y - tMin.y) > 3)
		return false;

	float maxOccZ = 0.0;
	[loop] for (int ty = tMin.y; ty <= tMax.y; ++ty)
	{
		[loop] for (int tx = tMin.x; tx <= tMax.x; ++tx)
		{
			maxOccZ = max(maxOccZ, HiZMax.Load(int3(tx, ty, mip)));
		}
	}

	if (maxOccZ >= 0.999995)
		return false;

	return minClipZ > maxOccZ + ShadowParams.y;
}

// Exact conservative sphere-cone backface culling (Zeux/meshoptimizer convention matching ClusterBuildBoundsCS).
// Never culls two-sided clusters (instFlags bit 3) or wide/degenerate cones (cutoff == 255).
bool IsClusterBackfacing(float3 center, float radius, uint packedCone, uint instFlags)
{
	if ((Counts.w & 2u) == 0u || (instFlags & 8u) != 0u)
		return false;
	uint cc = (packedCone >> 24u) & 0xFFu;
	if (cc >= 255u)
		return false;
	float3 axis = float3(
					  (float)(packedCone & 0xFFu),
					  (float)((packedCone >> 8u) & 0xFFu),
					  (float)((packedCone >> 16u) & 0xFFu)) *
	                  (1.0 / 127.0) -
	              1.0;
	float cutoff = (float)cc * (1.0 / 254.0);
	float3 toCluster = center - EyeWorldPos.xyz;
	float dist = length(toCluster);
	return dot(toCluster, axis) >= cutoff * dist + radius * 1.05 + 2.0;
}

void EmitCluster(ClusterMeta meta)
{
	uint group = meta.GroupAndFlags & 0xFFFu;
	if (group >= (uint)ShadowParams.w)
		return;
	uint first;
	DrawArgs.InterlockedAdd((kArgsHeaderWords * 4u) + group * kArgsStrideBytes + 4u, 1u, first);
	uint ignored;
	DrawArgs.InterlockedAdd(0u, 1u, ignored);
	uint base = GroupBase[group] + first;
	VisibleChunks[base] = uint2(meta.RecordSlot, meta.FirstIndexAndCount & 0xFFFFFFu);
}

[numthreads(64, 1, 1)] void CS_CullPerspectivePhase1(uint clusterIdx : SV_DispatchThreadID) {
	if (clusterIdx >= Counts.x)
		return;
	ClusterMeta meta = Clusters[clusterIdx];
	if (meta.BoundSphere.w <= 0.0)
		return;
	uint instFlags = (meta.GroupAndFlags >> 12u) & 0xFFu;
	if ((instFlags & Counts.y) != Counts.y || (instFlags & Counts.z) != 0u)
		return;
	if (!IsInstanceActive(meta.RecordSlot))
		return;

	if (SphereOutsideFrustum(meta.BoundSphere.xyz, meta.BoundSphere.w))
		return;

	if (IsClusterBackfacing(meta.BoundSphere.xyz, meta.BoundSphere.w, meta.PackedCone, instFlags))
		return;

	if (IsSphereOccludedByHiZ(meta.BoundSphere.xyz, meta.BoundSphere.w)) {
		uint candSlot;
		DrawArgs.InterlockedAdd(4u, 1u, candSlot);
		uint maxCand, stride;
		CandidateOut.GetDimensions(maxCand, stride);
		if (candSlot < maxCand) {
			CandidateOut[candSlot] = clusterIdx;
			return;
		}
		// Fallback if candidate buffer is saturated: draw conservatively in Phase 1.
	}

	EmitCluster(meta);
}

	// Writes indirect dispatch dimensions for CS_CullPerspectivePhase2 from Phase 1's candidate counter.
	[numthreads(1, 1, 1)] void CS_FinalizePhase2Args()
{
	uint candCount = DrawArgs.Load(4u);
	uint groupsX = (candCount + 63u) / 64u;
	Phase2DispatchArgs.Store3(0u, uint3(groupsX, 1u, 1u));
	Phase2MetaOut[0] = candCount;
}

[numthreads(64, 1, 1)] void CS_CullPerspectivePhase2(uint tid : SV_DispatchThreadID) {
	uint candCount = Phase2Meta[0];
	if (tid >= candCount)
		return;
	uint clusterIdx = CandidateIn[tid];
	if (clusterIdx >= Counts.x)
		return;
	ClusterMeta meta = Clusters[clusterIdx];
	if (meta.BoundSphere.w <= 0.0 || !IsInstanceActive(meta.RecordSlot))
		return;

	// Re-test against current-frame SharedHiZMax built from Phase 1 depth.
	if (IsSphereOccludedByHiZ(meta.BoundSphere.xyz, meta.BoundSphere.w))
		return;

	EmitCluster(meta);
}

	// Orthographic directional shadow cascade culling using exact FO4 row-vector worldToShadow[c].
	[numthreads(64, 1, 1)] void CS_CullOrthoShadow(uint clusterIdx : SV_DispatchThreadID)
{
	if (clusterIdx >= Counts.x)
		return;
	ClusterMeta meta = Clusters[clusterIdx];
	float r = meta.BoundSphere.w;
	if (r <= ShadowParams.x)
		return;
	uint instFlags = (meta.GroupAndFlags >> 12u) & 0xFFu;
	if ((instFlags & Counts.y) != Counts.y || (instFlags & Counts.z) != 0u)
		return;
	if (!IsInstanceActive(meta.RecordSlot))
		return;

	// Row-vector (world, 1) * WorldToShadow yields [0..1] shadow UV and [0..1] forward depth.
	float4 uvz = mul(float4(meta.BoundSphere.xyz, 1.0), CullViewProj);
	float padR = r * 1.02 + ShadowParams.z;
	// Column norms of the upper 3x3 give exact axis-aligned projection extents of the sphere.
	float rx = padR * length(float3(CullViewProj._m00, CullViewProj._m10, CullViewProj._m20));
	float ry = padR * length(float3(CullViewProj._m01, CullViewProj._m11, CullViewProj._m21));
	float rz = padR * length(float3(CullViewProj._m02, CullViewProj._m12, CullViewProj._m22));

	// Note: do NOT cull uvz.z + rz < 0 because tall buildings/ridges closer to the sun pancake to z = 0!
	if (uvz.x + rx < 0.0 || uvz.x - rx > 1.0 ||
		uvz.y + ry < 0.0 || uvz.y - ry > 1.0 ||
		uvz.z - rz > 1.0) {
		return;
	}

	EmitCluster(meta);
}

// Phase G2: Single-pass zero-latency perspective G-Buffer cluster culling against current-frame SharedHiZMax.
// Emits visible clusters directly into per-MaterialBucket draw lists (sharing the exact same 64-tri ClusterMeta pool).
[numthreads(64, 1, 1)] void CS_CullPerspectiveGBuffer(uint clusterIdx : SV_DispatchThreadID) {
	if (clusterIdx >= Counts.x)
		return;
	ClusterMeta meta = Clusters[clusterIdx];
	if (meta.BoundSphere.w <= 0.0)
		return;
	uint instFlags = (meta.GroupAndFlags >> 12u) & 0xFFu;
	if ((instFlags & Counts.y) != Counts.y || (instFlags & Counts.z) != 0u)
		return;
	if (!IsInstanceActive(meta.RecordSlot))
		return;

	uint bucket = SlotToBucket[meta.RecordSlot];
	if (bucket >= (uint)ShadowParams.w)
		return;

	if (SphereOutsideFrustum(meta.BoundSphere.xyz, meta.BoundSphere.w))
		return;

	if (IsClusterBackfacing(meta.BoundSphere.xyz, meta.BoundSphere.w, meta.PackedCone, instFlags))
		return;

	if (IsSphereOccludedByHiZ(meta.BoundSphere.xyz, meta.BoundSphere.w))
		return;

	uint first;
	DrawArgs.InterlockedAdd((kArgsHeaderWords * 4u) + bucket * kArgsStrideBytes + 4u, 1u, first);
	uint ignored;
	DrawArgs.InterlockedAdd(0u, 1u, ignored);
	uint base = GroupBase[bucket] + first;
	VisibleChunks[base] = uint2(meta.RecordSlot, meta.FirstIndexAndCount & 0xFFFFFFu);
}
