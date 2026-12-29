// SPDX-License-Identifier: GPL-3.0-only
// FO4 Phase G1: SharedHiZ-accelerated LightLimitFix Cluster Culling (zero edits to vendor/community-shaders-shared).
// Uses SharedHiZ MaxDepth (Standard-Z, mip 0 = 2x2px .. mip 5 = 64x64px matching LLF kTileSize = 64):
//   1. Per-tile Z-slice early-out: skips any cluster slice strictly behind the tile's farthest solid pixel.
//   2. Per-light sphere occlusion cull: projects each light sphere against SharedHiZMax and culls wall-occluded lights
//      at 0 ms before looping across clusters.

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "LightLimitFix/Common.hlsli"

cbuffer PerFrame : register(b0)
{
	uint LightCount;
	uint HiZEnabled;
	uint2 HiZMip0Dim;  // Allocated MaxDepth mip 0 dimensions (half-res padded)
	uint4 ClusterSize;
	uint2 RenderDim;  // Active render resolution (pixels)
	float NearPlane;
	float Pad0;
}

StructuredBuffer<ClusterAABB> clusters : register(t0);
StructuredBuffer<Light> lights : register(t1);
Texture2D<float> SharedHiZMax : register(t2);

RWStructuredBuffer<uint> lightIndexCounter : register(u0);
RWStructuredBuffer<uint> lightIndexList : register(u1);
RWStructuredBuffer<LightGrid> lightGrid : register(u2);

groupshared float4 sharedLightsVS[GROUP_SIZE];
groupshared uint sharedLightOccluded[GROUP_SIZE];

bool LightIntersectsCluster(float3 position, float radiusSquared, ClusterAABB cluster)
{
	float3 closest = max(cluster.minPoint.xyz, min(position, cluster.maxPoint.xyz));
	float3 dist = closest - position;
	return dot(dist, dist) <= radiusSquared;
}

// Conservative screen-space AABB projection of a view-space sphere (positive +Z forward).
// Returns true if the entire light sphere lies strictly behind opaque SharedHiZMax geometry.
bool IsLightSphereOccluded(float3 centerVS, float radius)
{
	if (!HiZEnabled || HiZMip0Dim.x == 0u || HiZMip0Dim.y == 0u)
		return false;

	float nearZ = centerVS.z - radius;
	// Camera is inside or nearly touching the light volume -> never cull.
	if (nearZ <= max(NearPlane, 1.0) * 1.15)
		return false;

	// Project 8 corners of the conservative view-space bounding box to NDC [-1..1].
	float3 bmin = centerVS - radius;
	float3 bmax = centerVS + radius;
	float2 uvMin = float2(1.0, 1.0);
	float2 uvMax = float2(0.0, 0.0);
	float minClipZ = 1.0;

	[unroll] for (uint c = 0u; c < 8u; ++c)
	{
		float3 corner = float3(
			(c & 1u) ? bmax.x : bmin.x,
			(c & 2u) ? bmax.y : bmin.y,
			(c & 4u) ? bmax.z : bmin.z);
		float4 clip = mul(FrameBuffer::CameraProj, float4(corner, 1.0));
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

	// Map normalized render UV [0..1] into active MaxDepth mip 0 texels (half-res of active render extent).
	// Clamp strictly inside [0 .. activeHalfDim - 1] before mip shift to avoid unwritten 0.0 border under DLSS-SR.
	float2 halfRender = float2(RenderDim) * 0.5;
	int2 maxHalfPx = max(int2(ceil(halfRender)) - 1, int2(0, 0));
	int2 pMinI = clamp(int2(floor(uvMin * halfRender)), int2(0, 0), maxHalfPx);
	int2 pMaxI = clamp(int2(floor(uvMax * halfRender)), int2(0, 0), maxHalfPx);
	int2 spanPx = max(pMaxI - pMinI + 1, int2(1, 1));
	uint mip = (uint)clamp(ceil(log2(float(max(spanPx.x, spanPx.y)))), 0.0, 7.0);

	int2 mipDim = max(int2(HiZMip0Dim >> mip), int2(1, 1));
	int2 tMin = clamp(pMinI >> mip, int2(0, 0), mipDim - 1);
	int2 tMax = clamp(pMaxI >> mip, int2(0, 0), mipDim - 1);

	// Never skip interior texels for large indoor lights spanning > 2x2 mip-7 texels (> 512 px):
	// scan every covered texel up to 4x4 at mip 7, and conservatively keep giant (> 1024 px) lights unculled.
	if ((tMax.x - tMin.x) > 3 || (tMax.y - tMin.y) > 3)
		return false;

	float maxOccZ = 0.0;
	[loop] for (int ty = tMin.y; ty <= tMax.y; ++ty)
	{
		[loop] for (int tx = tMin.x; tx <= tMax.x; ++tx)
		{
			maxOccZ = max(maxOccZ, SharedHiZMax.Load(int3(tx, ty, mip)));
		}
	}

	if (maxOccZ >= 0.999995)
		return false;

	// Standard-Z: larger Z is farther. Add small conservative epsilon against depth quantization.
	return minClipZ > maxOccZ + 1e-4;
}

[numthreads(NUMTHREAD_X, NUMTHREAD_Y, NUMTHREAD_Z)] void main(
	uint3 groupId : SV_GroupID,
	uint3 dispatchThreadId : SV_DispatchThreadID,
	uint3 groupThreadId : SV_GroupThreadID,
	uint groupIndex : SV_GroupIndex) {
	if (groupIndex < LightCount) {
		Light light = lights[groupIndex];
		float3 posVS = FrameBuffer::WorldToView(light.positionWS.xyz);
		sharedLightsVS[groupIndex] = float4(posVS, light.radius * light.radius);
		sharedLightOccluded[groupIndex] = IsLightSphereOccluded(posVS, light.radius) ? 1u : 0u;
	}

	GroupMemoryBarrierWithGroupSync();

	if (any(dispatchThreadId >= uint3(ClusterSize.x, ClusterSize.y, ClusterSize.z)))
		return;

	uint clusterIndex = dispatchThreadId.x +
	                    dispatchThreadId.y * ClusterSize.x +
	                    dispatchThreadId.z * (ClusterSize.x * ClusterSize.y);

	ClusterAABB cluster = clusters[clusterIndex];

	// Per-tile depth-slice early-out: map LLF tile UV [dispatchThreadId.xy / ClusterSize.xy .. (+1)]
	// conservatively onto SharedHiZMax mip 5 (64x64 full-res px per texel), taking max across all
	// overlapped mip-5 texels (<= 2x2) so non-multiple-of-64 heights (e.g. 1440 -> 23 tiles) never misalign.
	if (HiZEnabled && HiZMip0Dim.x > 0u && HiZMip0Dim.y > 0u && RenderDim.x > 0u && RenderDim.y > 0u) {
		float2 halfRender = float2(RenderDim) * 0.5;
		int2 maxHalfPx = max(int2(ceil(halfRender)) - 1, int2(0, 0));
		float2 uvMin = float2(dispatchThreadId.xy) / float2(ClusterSize.xy);
		float2 uvMax = float2(dispatchThreadId.xy + 1u) / float2(ClusterSize.xy);
		int2 pMin = clamp(int2(floor(uvMin * halfRender)), int2(0, 0), maxHalfPx);
		int2 pMax = clamp(int2(ceil(uvMax * halfRender)) - 1, pMin, maxHalfPx);
		int2 mip5Dim = max(int2(HiZMip0Dim >> 5u), int2(1, 1));
		int2 tMin = clamp(pMin >> 5, int2(0, 0), mip5Dim - 1);
		int2 tMax = clamp(pMax >> 5, int2(0, 0), mip5Dim - 1);
		float tileMaxNdcZ = 0.0;
		[loop] for (int ty = tMin.y; ty <= tMax.y; ++ty)
		{
			[loop] for (int tx = tMin.x; tx <= tMax.x; ++tx)
			{
				tileMaxNdcZ = max(tileMaxNdcZ, SharedHiZMax.Load(int3(tx, ty, 5)));
			}
		}
		if (tileMaxNdcZ < 0.999995) {
			float tileMaxViewZ = SharedData::GetScreenDepth(tileMaxNdcZ);
			if (cluster.minPoint.z > tileMaxViewZ * 1.02 + 4.0) {
				LightGrid empty = { 0u, 0u, 0u, 0u };
				lightGrid[clusterIndex] = empty;
				return;
			}
		}
	}

	uint visibleLightCount = 0u;
	uint visibleLightIndices[MAX_CLUSTER_LIGHTS];

	for (uint i = 0u; i < LightCount; ++i) {
		if (sharedLightOccluded[i] != 0u)
			continue;
		float4 lightVS = sharedLightsVS[i];
		[branch] if (LightIntersectsCluster(lightVS.xyz, lightVS.w, cluster))
		{
			visibleLightIndices[visibleLightCount] = i;
			visibleLightCount++;
			if (visibleLightCount >= MAX_CLUSTER_LIGHTS)
				break;
		}
	}

	uint offset = 0u;
	if (visibleLightCount > 0u) {
		InterlockedAdd(lightIndexCounter[0], visibleLightCount, offset);
		uint capacity, stride;
		lightIndexList.GetDimensions(capacity, stride);
		visibleLightCount = min(visibleLightCount, capacity - min(offset, capacity));
		for (uint j = 0u; j < visibleLightCount; ++j) {
			lightIndexList[offset + j] = visibleLightIndices[j];
		}
	}

	LightGrid output = { offset, visibleLightCount, 0u, 0u };
	lightGrid[clusterIndex] = output;
}
