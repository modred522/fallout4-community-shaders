// SPDX-License-Identifier: GPL-3.0-only
// Phase D1 SM6.6 Bindless D3D12 Compute Shader:
//   mode 0: Unpack static pos+octNormal+UV from SharedGeometryRing -> DEFAULT Pos/Attr buffers
//   mode 1: Unpack uint16 indices from SharedGeometryRing -> DEFAULT Index buffer
//   mode 2: Unpack skinned vertex weights/bone indices from SharedGeometryRing -> DEFAULT Skin buffer
//   mode 3: GPU vertex skinning (4-bone world-space palette) -> live dynamic Pos/Attr for BLAS PERFORM_UPDATE Refit
//   mode 4: Unpack .snan cluster vertices (UNORM16 quantized) -> DEFAULT Pos/Attr buffers

struct UnpackRootConstants
{
	uint mode;
	uint count;
	uint srcSrv0;   // mode 0/1/2: RingTex SRV; mode 3: restPosSrv; mode 4: snanVertSrv
	uint srcSrv1;   // mode 3: restAttrSrv; mode 4: unused
	uint srcSrv2;   // mode 3: restSkinSrv
	uint srcSrv3;   // mode 3: bonePaletteSrv (StructuredBuffer<float4>)
	uint dstUav0;   // mode 0/3/4: dstPos (RWByteAddressBuffer, 12 B/v); mode 1: dstIdx; mode 2: dstSkin (12 B/v)
	uint dstUav1;   // mode 0/3/4: dstAttr (RWByteAddressBuffer, 8 B/v)
	uint srcBase0;  // RingPosBase / RingIdxBase / RingSkinBase / restVertBase / snanVertBase
	uint srcBase1;  // RingUvBase / bonePaletteFloat4Offset
	uint dstBase0;  // dst vertex index or dst uint4 index-group offset
	uint param0;    // mode 3: boneCount; mode 4: clusterSphereCenterX (asuint)
	uint param1;    // mode 4: clusterSphereCenterY (asuint)
	uint param2;    // mode 4: clusterSphereCenterZ (asuint)
	uint param3;    // mode 4: clusterSphereRadius  (asuint)
	uint pad0;
};

ConstantBuffer<UnpackRootConstants> g_rc : register(b0, space0);

struct SnanVertex
{
	uint posXY;
	uint posZAndNormal;
	uint packedUV;
	uint colorAndFlags;
};

int2 RingCoord(uint linTexel)
{
	return int2(linTexel & 2047u, linTexel >> 11u);
}

float3 UnpackOctNormal16x2(uint packed)
{
	int ix = (int)(packed << 16u) >> 16;
	int iy = (int)packed >> 16;
	float2 e = float2(ix, iy) * (1.0 / 32767.0);
	float3 n = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
	if (n.z < 0.0) {
		float2 sgn = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
		n.xy = (1.0 - abs(n.yx)) * sgn;
	}
	return normalize(n);
}

uint PackOctNormal16x2(float3 n)
{
	float len = length(n);
	n = (len > 1e-6) ? (n / len) : float3(0.0, 0.0, 1.0);
	float sum = abs(n.x) + abs(n.y) + abs(n.z);
	n = (sum > 1e-6) ? (n / sum) : float3(0.0, 0.0, 1.0);
	if (n.z < 0.0) {
		float2 sgn = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
		n.xy = (1.0 - abs(n.yx)) * sgn;
	}
	int ix = (int)clamp(round(n.x * 32767.0), -32767.0, 32767.0);
	int iy = (int)clamp(round(n.y * 32767.0), -32767.0, 32767.0);
	return (asuint(ix) & 0xFFFFu) | ((asuint(iy) & 0xFFFFu) << 16u);
}

float3 UnpackOctNormal8x2(uint packed16)
{
	int ix = (int)((packed16 & 0xFFu) << 24u) >> 24;
	int iy = (int)(((packed16 >> 8u) & 0xFFu) << 24u) >> 24;
	float2 e = clamp(float2(ix, iy) * (1.0 / 127.0), -1.0, 1.0);
	float3 n = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
	if (n.z < 0.0) {
		float2 sgn = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
		n.xy = (1.0 - abs(n.yx)) * sgn;
	}
	return normalize(n);
}

[numthreads(64, 1, 1)] void main(uint3 a_dtid : SV_DispatchThreadID) {
	uint idx = a_dtid.x;
	if (idx >= g_rc.count)
		return;

	if (g_rc.mode == 0u) {
		// Unpack Pos (float3 -> 12 B) + Attr (octNormal16x2, uvHalf2 -> 8 B) from SharedGeometryRing.
		Texture2D<uint4> ring = ResourceDescriptorHeap[g_rc.srcSrv0];
		RWByteAddressBuffer dstPos = ResourceDescriptorHeap[g_rc.dstUav0];
		RWByteAddressBuffer dstAttr = ResourceDescriptorHeap[g_rc.dstUav1];

		uint4 posNorm = ring.Load(int3(RingCoord(g_rc.srcBase0 + idx), 0));
		uint4 uvPack = ring.Load(int3(RingCoord(g_rc.srcBase1 + (idx >> 2u)), 0));
		uint lane = idx & 3u;
		uint uvHalf2 = (lane == 0u) ? uvPack.x : ((lane == 1u) ? uvPack.y : ((lane == 2u) ? uvPack.z : uvPack.w));

		uint dstVert = g_rc.dstBase0 + idx;
		dstPos.Store3(dstVert * 12u, posNorm.xyz);
		dstAttr.Store2(dstVert * 8u, uint2(posNorm.w, uvHalf2));
	} else if (g_rc.mode == 1u) {
		// Unpack 8 x uint16 indices per uint4 texel -> RWByteAddressBuffer (16 B per group).
		Texture2D<uint4> ring = ResourceDescriptorHeap[g_rc.srcSrv0];
		RWByteAddressBuffer dstIdx = ResourceDescriptorHeap[g_rc.dstUav0];

		uint4 packed = ring.Load(int3(RingCoord(g_rc.srcBase0 + idx), 0));
		dstIdx.Store4((g_rc.dstBase0 + idx) * 16u, packed);
	} else if (g_rc.mode == 2u) {
		// Unpack skinned blend weights + bone indices -> RWByteAddressBuffer (12 B/vert).
		Texture2D<uint4> ring = ResourceDescriptorHeap[g_rc.srcSrv0];
		RWByteAddressBuffer dstSkin = ResourceDescriptorHeap[g_rc.dstUav0];

		uint4 skin = ring.Load(int3(RingCoord(g_rc.srcBase0 + idx), 0));
		dstSkin.Store3((g_rc.dstBase0 + idx) * 12u, skin.xyz);
	} else if (g_rc.mode == 3u) {
		// GPU 4-bone world-space vertex skinning matching DFPrepass.hlsl:3207-3211.
		ByteAddressBuffer restPos = ResourceDescriptorHeap[g_rc.srcSrv0];
		ByteAddressBuffer restAttr = ResourceDescriptorHeap[g_rc.srcSrv1];
		ByteAddressBuffer restSkin = ResourceDescriptorHeap[g_rc.srcSrv2];
		StructuredBuffer<float4> bonePalette = ResourceDescriptorHeap[g_rc.srcSrv3];
		RWByteAddressBuffer dstPos = ResourceDescriptorHeap[g_rc.dstUav0];
		RWByteAddressBuffer dstAttr = ResourceDescriptorHeap[g_rc.dstUav1];

		uint srcVert = g_rc.srcBase0 + idx;
		float3 pos = asfloat(restPos.Load3(srcVert * 12u));
		uint2 attr = restAttr.Load2(srcVert * 8u);
		uint3 skin = restSkin.Load3(srcVert * 12u);

		float3 nrm = UnpackOctNormal16x2(attr.x);
		float3 w3 = max(float3(
							f16tof32(skin.x),
							f16tof32(skin.x >> 16u),
							f16tof32(skin.y)),
			0.0);
		float wSum3 = w3.x + w3.y + w3.z;
		float4 w = (wSum3 > 1.0) ? float4(w3 * rcp(wSum3), 0.0) : float4(w3, 1.0 - wSum3);

		uint maxBone = max(g_rc.param0, 1u) - 1u;
		uint4 bIdx = uint4(
			min(skin.z & 0xFFu, maxBone),
			min((skin.z >> 8u) & 0xFFu, maxBone),
			min((skin.z >> 16u) & 0xFFu, maxBone),
			min((skin.z >> 24u) & 0xFFu, maxBone));

		uint palBase = g_rc.srcBase1;
		float4 row0 =
			w.x * bonePalette[palBase + bIdx.x * 3u + 0u] +
			w.y * bonePalette[palBase + bIdx.y * 3u + 0u] +
			w.z * bonePalette[palBase + bIdx.z * 3u + 0u] +
			w.w * bonePalette[palBase + bIdx.w * 3u + 0u];
		float4 row1 =
			w.x * bonePalette[palBase + bIdx.x * 3u + 1u] +
			w.y * bonePalette[palBase + bIdx.y * 3u + 1u] +
			w.z * bonePalette[palBase + bIdx.z * 3u + 1u] +
			w.w * bonePalette[palBase + bIdx.w * 3u + 1u];
		float4 row2 =
			w.x * bonePalette[palBase + bIdx.x * 3u + 2u] +
			w.y * bonePalette[palBase + bIdx.y * 3u + 2u] +
			w.z * bonePalette[palBase + bIdx.z * 3u + 2u] +
			w.w * bonePalette[palBase + bIdx.w * 3u + 2u];

		float4 p4 = float4(pos, 1.0);
		float3 worldPos = float3(dot(p4, row0), dot(p4, row1), dot(p4, row2));
		float3 worldNrm = float3(dot(nrm, row0.xyz), dot(nrm, row1.xyz), dot(nrm, row2.xyz));
		if (any(isnan(worldPos)) || any(isinf(worldPos))) {
			worldPos = float3(0.0, 0.0, 0.0);
		}

		uint dstVert = g_rc.dstBase0 + idx;
		dstPos.Store3(dstVert * 12u, asuint(worldPos));
		dstAttr.Store2(dstVert * 8u, uint2(PackOctNormal16x2(worldNrm), attr.y));
	} else if (g_rc.mode == 4u) {
		// Unpack quantized .snan cluster vertex into unified DEFAULT Pos/Attr layout.
		StructuredBuffer<SnanVertex> snanVerts = ResourceDescriptorHeap[g_rc.srcSrv0];
		RWByteAddressBuffer dstPos = ResourceDescriptorHeap[g_rc.dstUav0];
		RWByteAddressBuffer dstAttr = ResourceDescriptorHeap[g_rc.dstUav1];

		SnanVertex sv = snanVerts[g_rc.srcBase0 + idx];
		float3 center = float3(asfloat(g_rc.param0), asfloat(g_rc.param1), asfloat(g_rc.param2));
		float radius = asfloat(g_rc.param3);
		float3 q = float3(
					   float(sv.posXY & 0xFFFFu),
					   float(sv.posXY >> 16u),
					   float(sv.posZAndNormal & 0xFFFFu)) *
		           (1.0 / 65535.0);
		float3 localPos = center + (q * 2.0 - 1.0) * radius;
		float3 localNrm = UnpackOctNormal8x2(sv.posZAndNormal >> 16u);

		uint dstVert = g_rc.dstBase0 + idx;
		dstPos.Store3(dstVert * 12u, asuint(localPos));
		dstAttr.Store2(dstVert * 8u, uint2(PackOctNormal16x2(localNrm), sv.packedUV));
	}
}
