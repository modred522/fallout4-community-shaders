// SPDX-License-Identifier: GPL-3.0-only
// Phase G3a: Pure D3D11 SM5.0 Distant Nanite Cluster DAG GPU Culling Compute Shaders.
//   1. CS_NaniteInstanceCut       : LoadedCellMask + Frustum + monotonic ProjectedError LOD cut -> CandidateClusters
//   2. CS_FinalizeClusterDispatch : Writes DispatchIndirect args for CS_NaniteClusterCull
//   3. CS_NaniteClusterCull       : Tight cluster sphere frustum + normal cone + SharedHiZMax -> 4-bucket DrawInstancedIndirect
//   4. CS_NaniteShadowCull        : Orthographic Sun Cascade 1/2 distant shadow caster culling (coarsest DAG level)

cbuffer NaniteCullCB : register(b0)
{
	row_major float4x4 CullViewProj;  // Perspective: WorldToClip (relative to EffectivePosAdjust); Shadow: WorldToShadow (row-vector)
	float4 FrustumPlanes[6];          // Parent-world-space normalized planes (xyz = inward normal, w = offset)
	float4 EffectivePosAdjust;        // xyz = PosAdjust + WorldOffset, w = nearPlane
	float4 EffectiveEyeWorld;         // xyz = EyeWorldOrigin + WorldOffset, w = projFactor (0.5 * RenderH * Proj_11)
	float4 WorldOffsetAndError;       // xyz = WorldOffset (0 in Commonwealth, mapOffset in DiamondCity), w = pixelErrorThreshold
	float4 HiZParams;                 // xy = halfRenderDim, zw = HiZMaxMip0Dim
	uint4 Counts;                     // x = instanceCount, y = maxCandidates, z = maxVisiblePerBucket, w = options (bit0=hasHiZ, bit1=coneCull, bit2=disableCellMask)
	float4 ShadowParams;              // x = minShadowRadius, y = hizDepthEps, z = spherePad, w = maxDrawDistance
};

struct SnanMesh
{
	float4 LocalSphere;
	uint FirstGroup;
	uint GroupCount;
	uint Flags;
	uint Pad0;
};

struct SnanClusterGroup
{
	float4 BoundSphere;
	float ClusterError;
	float ParentError;
	uint FirstCluster;
	uint ClusterCount;
};

struct SnanCluster
{
	float4 BoundSphere;
	uint PackedCone;
	uint FirstVertex;
	uint FirstTriByte;
	uint TriCountMatFlags;  // [0..7]=triCount, [8..15]=ClusterFlags, [16..31]=materialId
};

struct SnanInstance
{
	float4 Row0;
	float4 Row1;
	float4 Row2;
	float4 WorldSphere;
	uint MeshId;
	uint CellPacked;  // low16 = cellX + 128, high16 = cellY + 128
	float UniformScale;
	uint Flags;
};

static const uint kClusterTwoSided = 1u << 0;
static const uint kClusterAlphaTest = 1u << 1;
static const uint kClusterCastShadow = 1u << 3;
static const uint kInstIdxMask = 0x00FFFFFFu;
static const uint kCellMaskWords = 2048u;

static const uint kArgsHeaderWords = 4u;  // word0 = candidateCount, word1 = visibleClusters, word2 = culledCell, word3 = culledHiZ
static const uint kBucketCount = 4u;      // 0: opaque back, 1: opaque none, 2: alpha back, 3: alpha none

StructuredBuffer<SnanInstance> Instances : register(t0);
StructuredBuffer<SnanMesh> Meshes : register(t1);
StructuredBuffer<SnanClusterGroup> Groups : register(t2);
StructuredBuffer<SnanCluster> Clusters : register(t3);
StructuredBuffer<uint> LoadedCellMask : register(t4);  // 256x256 bitset = 2048 uints
Texture2D<float> HiZMax : register(t5);
StructuredBuffer<uint2> CandidateIn : register(t6);

RWByteAddressBuffer DrawArgs : register(u0);
RWStructuredBuffer<uint2> CandidateOut : register(u1);
RWByteAddressBuffer DispatchArgsOut : register(u2);
RWStructuredBuffer<uint2> VisibleClustersOut : register(u3);

bool IsCellLoaded(uint cellPacked)
{
	if ((Counts.w & 4u) != 0u)
		return false;
	uint cx = cellPacked & 0xFFu;
	uint cy = (cellPacked >> 16u) & 0xFFu;
	uint bitIndex = (cy << 8u) | cx;
	uint word = LoadedCellMask[bitIndex >> 5u];
	return ((word >> (bitIndex & 31u)) & 1u) != 0u;
}

uint FindCellTransitionFadeCode(uint cellPacked)
{
	if ((Counts.w & 16u) == 0u || (Counts.w & 4u) != 0u)
		return 0u;
	uint count = min(LoadedCellMask[kCellMaskWords], 15u);
	if (count == 0u)
		return 0u;
	uint key = (cellPacked & 0xFFu) | (((cellPacked >> 16u) & 0xFFu) << 8u);
	[loop] for (uint i = 0u; i < count; ++i)
	{
		uint entry = LoadedCellMask[kCellMaskWords + 1u + i];
		if ((entry & 0xFFFFu) == key)
			return (entry >> 16u) & 0x7Fu;
	}
	return 0u;
}

bool SphereOutsideFrustum(float3 center, float radius)
{
	float r = radius * 1.02 + ShadowParams.z;
	[unroll] for (uint i = 0u; i < 6u; ++i)
	{
		if (dot(FrustumPlanes[i].xyz, center) + FrustumPlanes[i].w + r < 0.0)
			return true;
	}
	return false;
}

bool IsSphereOccludedByHiZ(float3 centerParentWorld, float radius)
{
	if ((Counts.w & 1u) == 0u || HiZParams.z <= 0.0 || HiZParams.w <= 0.0)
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

bool IsClusterBackfacing(SnanInstance inst, float3 worldCenter, float worldRadius, uint packedCone, uint clusterFlags)
{
	if ((Counts.w & 2u) == 0u || (clusterFlags & kClusterTwoSided) != 0u)
		return false;
	uint cc = (packedCone >> 24u) & 0xFFu;
	if (cc >= 255u)
		return false;

	// Sign-extend snorm8x3 axis packed in DagBaker::PackNormalCone.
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

[numthreads(64, 1, 1)] void CS_NaniteInstanceCut(uint instIdx : SV_DispatchThreadID) {
	if (instIdx >= Counts.x)
		return;

	SnanInstance inst = Instances[instIdx];
	if (inst.WorldSphere.w <= 0.0)
		return;

	uint cellFadeCode = FindCellTransitionFadeCode(inst.CellPacked);
	if ((Counts.w & 4u) == 0u && IsCellLoaded(inst.CellPacked) && cellFadeCode == 0u) {
		uint ignored;
		DrawArgs.InterlockedAdd(8u, 1u, ignored);
		return;
	}

	float3 delta = inst.WorldSphere.xyz - EffectiveEyeWorld.xyz;
	float dist = max(1.0, length(delta) - inst.WorldSphere.w);
	if (ShadowParams.w > 0.0 && dist > ShadowParams.w)
		return;

	if (SphereOutsideFrustum(inst.WorldSphere.xyz, inst.WorldSphere.w))
		return;

	// Phase G7-2: Physical-meter distance-adaptive culling & LOD error curve (resolution-independent meters).
	// Keeps full base pixel error right at the 5x5 cell border (~220 m) while smoothly relaxing distant
	// error and tiny-instance screen diameter past 250 m..1.2 km where aerial haze softens sub-pixel detail.
	float distM = dist * (1.0 / 70.0);
	float midBlend = smoothstep(220.0, 1200.0, distM);
	float farBlend = smoothstep(1200.0, 2800.0, distM);

	// Skip tiny far-off objects whose entire bounding sphere projects below the distance-adaptive diameter threshold.
	float projScale = EffectiveEyeWorld.w / dist;
	float minDiamPx = 2.5 + 3.5 * midBlend + 2.0 * farBlend;
	if (inst.WorldSphere.w * 2.0 * projScale < minDiamPx)
		return;

	// Quick coarse instance Hi-Z rejection before expanding mesh clusters.
	if (IsSphereOccludedByHiZ(inst.WorldSphere.xyz, inst.WorldSphere.w)) {
		uint ignored;
		DrawArgs.InterlockedAdd(12u, 1u, ignored);
		return;
	}

	SnanMesh mesh = Meshes[inst.MeshId];
	if (mesh.GroupCount == 0u)
		return;

	float baseErr = max(0.25, WorldOffsetAndError.w);
	float errThresh = baseErr * (1.0 + 3.0 * midBlend + 2.0 * farBlend);
	uint chosenLocal = mesh.GroupCount - 1u;  // fallback to coarsest root
	[loop] for (uint g = 0u; g < mesh.GroupCount; ++g)
	{
		SnanClusterGroup grp = Groups[mesh.FirstGroup + g];
		float errPx = grp.ClusterError * inst.UniformScale * projScale;
		float parentErrPx = grp.ParentError * inst.UniformScale * projScale;
		if (errPx <= errThresh && parentErrPx > errThresh) {
			chosenLocal = g;
			break;
		}
	}

	SnanClusterGroup sel = Groups[mesh.FirstGroup + chosenLocal];
	if (sel.ClusterCount == 0u)
		return;

	uint ditherCode0 = cellFadeCode;
	uint emitCount1 = 0u;
	uint firstCluster1 = 0u;
	uint ditherCode1 = 0u;
	if (cellFadeCode == 0u && mesh.GroupCount > 1u) {
		float selErrPx = sel.ClusterError * inst.UniformScale * projScale;
		float selParentPx = sel.ParentError * inst.UniformScale * projScale;
		if (chosenLocal + 1u < mesh.GroupCount && selParentPx < errThresh * 1.20) {
			float u = saturate((selParentPx / errThresh - 0.80) * 2.5);
			uint fc = clamp((uint)round(u * 128.0), 1u, 127u);
			SnanClusterGroup coarse = Groups[mesh.FirstGroup + chosenLocal + 1u];
			ditherCode0 = fc;
			emitCount1 = coarse.ClusterCount;
			firstCluster1 = coarse.FirstCluster;
			ditherCode1 = fc | 0x80u;
		} else if (chosenLocal > 0u && selErrPx > errThresh * 0.80) {
			float u = saturate((selErrPx / errThresh - 0.80) * 2.5);
			uint fc = clamp((uint)round(u * 128.0), 1u, 127u);
			SnanClusterGroup fine = Groups[mesh.FirstGroup + chosenLocal - 1u];
			ditherCode0 = fc | 0x80u;
			emitCount1 = fine.ClusterCount;
			firstCluster1 = fine.FirstCluster;
			ditherCode1 = fc;
		}
	}

	uint totalEmit = sel.ClusterCount + emitCount1;
	uint baseSlot;
	DrawArgs.InterlockedAdd(0u, totalEmit, baseSlot);
	if (baseSlot >= Counts.y)
		return;
	uint packed0 = (instIdx & kInstIdxMask) | (ditherCode0 << 24u);
	uint emit0 = min(sel.ClusterCount, Counts.y - baseSlot);
	[loop] for (uint c = 0u; c < emit0; ++c)
	{
		CandidateOut[baseSlot + c] = uint2(packed0, sel.FirstCluster + c);
	}
	uint base1 = baseSlot + emit0;
	if (emitCount1 > 0u && base1 < Counts.y) {
		uint packed1 = (instIdx & kInstIdxMask) | (ditherCode1 << 24u);
		uint emit1 = min(emitCount1, Counts.y - base1);
		[loop] for (uint c = 0u; c < emit1; ++c)
		{
			CandidateOut[base1 + c] = uint2(packed1, firstCluster1 + c);
		}
	}
}

	[numthreads(1, 1, 1)] void CS_FinalizeClusterDispatch()
{
	uint candCount = min(DrawArgs.Load(0u), Counts.y);
	uint groupsX = (candCount + 63u) / 64u;
	DispatchArgsOut.Store3(0u, uint3(groupsX, 1u, 1u));
}

[numthreads(64, 1, 1)] void CS_NaniteClusterCull(uint tid : SV_DispatchThreadID) {
	uint candCount = min(DrawArgs.Load(0u), Counts.y);
	if (tid >= candCount)
		return;

	uint2 pair = CandidateIn[tid];
	uint instIdx = pair.x & kInstIdxMask;
	uint ditherCode = pair.x >> 24u;
	SnanInstance inst = Instances[instIdx];
	SnanCluster cl = Clusters[pair.y];

	uint triCount = cl.TriCountMatFlags & 0xFFu;
	if (triCount == 0u)
		return;

	float3 worldCenter = float3(
		dot(inst.Row0.xyz, cl.BoundSphere.xyz) + inst.Row0.w,
		dot(inst.Row1.xyz, cl.BoundSphere.xyz) + inst.Row1.w,
		dot(inst.Row2.xyz, cl.BoundSphere.xyz) + inst.Row2.w);
	float worldRadius = cl.BoundSphere.w * inst.UniformScale;

	// O2-2 + FL1-3: Resolution-independent per-cluster sub-pixel culling beyond 350 m.
	// Keep a more conservative floor on foliage clusters (bit 2 = kClusterFoliage) so tree crowns never thin or speckle.
	uint cFlags = (cl.TriCountMatFlags >> 8u) & 0xFFu;
	float clDist = max(1.0, length(worldCenter - EffectiveEyeWorld.xyz) - worldRadius);
	float clDistM = clDist * (1.0 / 70.0);
	float clFarBlend = smoothstep(350.0, 1800.0, clDistM);
	bool isFoliageCl = (cFlags & (1u << 2)) != 0u;
	float minClDiamPx = clFarBlend * (isFoliageCl ? 0.45 : 1.15);
	if (minClDiamPx > 0.0 && (worldRadius * 2.0 * EffectiveEyeWorld.w) / clDist < minClDiamPx)
		return;

	if (SphereOutsideFrustum(worldCenter, worldRadius))
		return;

	if (IsClusterBackfacing(inst, worldCenter, worldRadius, cl.PackedCone, cFlags))
		return;

	if (IsSphereOccludedByHiZ(worldCenter, worldRadius)) {
		uint ignored;
		DrawArgs.InterlockedAdd(12u, 1u, ignored);
		return;
	}

	uint bucket = ((cFlags & kClusterTwoSided) != 0u ? 1u : 0u) |
	              (((cFlags & kClusterAlphaTest) != 0u || ditherCode != 0u) ? 2u : 0u);
	uint localSlot;
	uint argOff = (kArgsHeaderWords * 4u) + bucket * 16u + 4u;
	DrawArgs.InterlockedAdd(argOff, 1u, localSlot);
	if (localSlot >= Counts.z) {
		DrawArgs.InterlockedMin(argOff, Counts.z);
		return;
	}

	uint ignoredVis;
	DrawArgs.InterlockedAdd(4u, 1u, ignoredVis);
	VisibleClustersOut[bucket * Counts.z + localSlot] = pair;
}

	// Orthographic directional sun shadow culling for Cascades 1 & 2 (distant skyscraper/bridge shadow casters).
	// Emits coarsest DAG clusters into bucket 0 (opaque) and bucket 2 (alpha-tested).
	[numthreads(64, 1, 1)] void CS_NaniteShadowCull(uint instIdx : SV_DispatchThreadID)
{
	if (instIdx >= Counts.x)
		return;

	SnanInstance inst = Instances[instIdx];
	float r = inst.WorldSphere.w;
	if (r <= ShadowParams.x)
		return;

	if (IsCellLoaded(inst.CellPacked))
		return;

	// Transform parent-world sphere center into active child-world coordinates before row-vector WorldToShadow.
	float3 activeCenter = inst.WorldSphere.xyz - WorldOffsetAndError.xyz;
	float4 uvz = mul(float4(activeCenter, 1.0), CullViewProj);
	float padR = r * 1.04 + ShadowParams.z;
	float rx = padR * length(float3(CullViewProj._m00, CullViewProj._m10, CullViewProj._m20));
	float ry = padR * length(float3(CullViewProj._m01, CullViewProj._m11, CullViewProj._m21));
	float rz = padR * length(float3(CullViewProj._m02, CullViewProj._m12, CullViewProj._m22));

	// Note: never cull uvz.z + rz < 0 because tall buildings closer to the sun pancake onto z = 0!
	if (uvz.x + rx < 0.0 || uvz.x - rx > 1.0 ||
		uvz.y + ry < 0.0 || uvz.y - ry > 1.0 ||
		uvz.z - rz > 1.0) {
		return;
	}

	SnanMesh mesh = Meshes[inst.MeshId];
	if (mesh.GroupCount == 0u)
		return;

	// Pick coarsest root group for ultra-fast distant shadow rasterization.
	SnanClusterGroup grp = Groups[mesh.FirstGroup + mesh.GroupCount - 1u];
	[loop] for (uint c = 0u; c < grp.ClusterCount; ++c)
	{
		uint clIdx = grp.FirstCluster + c;
		SnanCluster cl = Clusters[clIdx];
		uint cFlags = (cl.TriCountMatFlags >> 8u) & 0xFFu;
		if ((cFlags & kClusterCastShadow) == 0u)
			continue;

		uint bucket = ((cFlags & kClusterAlphaTest) != 0u) ? 2u : 0u;
		uint localSlot;
		uint argOff = (kArgsHeaderWords * 4u) + bucket * 16u + 4u;
		DrawArgs.InterlockedAdd(argOff, 1u, localSlot);
		if (localSlot >= Counts.z) {
			DrawArgs.InterlockedMin(argOff, Counts.z);
			continue;
		}
		VisibleClustersOut[bucket * Counts.z + localSlot] = uint2(instIdx, clIdx);
	}
}
