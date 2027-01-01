// SPDX-License-Identifier: GPL-3.0-only
// @dxc-target: vs_6_6
// @dxc-entry: main
// Phase D3-A: Ultra-thin SM6.6 Bindless Vertex Shader for D3D12 Hardware Visibility Buffer.
//   Mode 0: Fullscreen triangle for Reverse-Z D32_FLOAT Depth Seed (establishes hardware Hi-Z).
//   Mode 1: Distant Nanite Cluster vertex projection (no PrevPos, no ViewNormal, no VertexColor, 85% lighter VS).

#include "NaniteVisCommon.hlsli"

cbuffer RootConsts : register(b0)
{
	uint Mode;
	uint BaseVisSlot;
	uint Pad1;
	uint Pad2;
};

VisVSOut main(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID)
{
	VisVSOut output = (VisVSOut)0;

	if (Mode == 0u) {
		float2 uv = float2((vertexId << 1u) & 2u, vertexId & 2u);
		output.Position = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
		output.UV = uv;
		return output;
	}

	uint visSlot = BaseVisSlot + instanceId;
	StructuredBuffer<uint2> visibleClusters = ResourceDescriptorHeap[SrvIndices2.w];
	uint2 pair = visibleClusters[visSlot];

	StructuredBuffer<SnanCluster> clusters = ResourceDescriptorHeap[SrvIndices0.w];
	SnanCluster cl = clusters[pair.y];
	uint triCount = cl.TriCountMatFlags & 0xFFu;
	uint triIdx = vertexId / 3u;
	if (triIdx >= triCount) {
		// Degenerate off-frustum vertex: hardware clips in 0 cycles.
		output.Position = float4(2.0, 2.0, 2.0, 1.0);
		return output;
	}

	StructuredBuffer<SnanInstance> instances = ResourceDescriptorHeap[SrvIndices0.x];
	Texture2D<uint4> vertices = ResourceDescriptorHeap[SrvIndices1.x];
	Texture2D<uint4> triIndices = ResourceDescriptorHeap[SrvIndices1.y];

	uint instIdx = pair.x & kInstIdxMask;
	uint ditherCode = pair.x >> 24u;
	SnanInstance inst = instances[instIdx];
	uint localV = LoadTriVertexIndex(triIndices, cl.FirstTriByte, vertexId);
	SnanVertex v = LoadSnanVertex(vertices, cl.FirstVertex + localV);
	float3 lp = UnpackLocalPosition(cl, v);

	float3 currWorldPos = float3(
		dot(inst.Row0.xyz, lp) + (inst.Row0.w - EffectivePosAdjust.x),
		dot(inst.Row1.xyz, lp) + (inst.Row1.w - EffectivePosAdjust.y),
		dot(inst.Row2.xyz, lp) + (inst.Row2.w - EffectivePosAdjust.z));

	output.Position = mul(WorldToClipRevZ, float4(currWorldPos, 1.0));
	output.Payload = MakePayload(visSlot, triIdx);

	// Skip 64-byte random SnanMaterial fetch & UV decode on Opaque buckets (buckets 0..1) or transitioning opaque clusters!
	uint cFlags = (cl.TriCountMatFlags >> 8u) & 0xFFu;
	if (BaseVisSlot >= 2u * kMaxClustersPerBucket && (cFlags & kClusterAlphaTest) != 0u) {
		StructuredBuffer<SnanMaterial> materials = ResourceDescriptorHeap[SrvIndices1.z];
		uint matId = (cl.TriCountMatFlags >> 16u) & 0xFFFFu;
		SnanMaterial mat = materials[matId];
		output.UV = UnpackVertexUV(v);
		uint isFolBit = ((mat.FlagsAndPad & 4u) != 0u) ? (1u << 24u) : 0u;
		output.AlbedoSlice = (mat.SlicesPacked & 0xFFFFu) | (ditherCode << 16u) | isFolBit;
		output.AlphaRef = mat.BaseColor.w;
	} else {
		output.AlbedoSlice = kInvalidSlice | (ditherCode << 16u);
	}
	return output;
}
