// SPDX-License-Identifier: GPL-3.0-only
// @dxc-skip
// Phase D1 D3D11 SM5.0 Compute Shaders for SharedGeometryRing packing,
// diffuse mip-tail albedo/alpha-cutout extraction, and DXR debug view blit.

cbuffer PackParams : register(b0)
{
	uint JobIndex;
	uint ElementOffset;
	uint ElementCount;
	uint AuxParam;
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

// Mirrors SharedGeometryRing.h PackJobGpu (48 bytes).
struct PackJob
{
	uint RecordSlot;
	uint VertexCount;
	uint IndexCount;
	uint RingPosBaseTexel;
	uint RingUvBaseTexel;
	uint RingIdxBaseTexel;
	uint RingSkinBaseTexel;
	uint AttrOffsetsAndFlags;  // [0..7]=normOff, [8..15]=uvOff, [16..23]=skinOff, [24]=merge, [25]=hasNorm, [26]=hasUv, [27]=skinned, [28]=direct
	uint DirectVertexOffset;
	uint DirectIndexOffset;
	uint DirectHeapsAndStride;  // [0..3]=vHeap, [4..7]=iHeap, [12]=halfPos, [16..31]=stride
	uint DirectIndexCount;
};

static const uint kFlagMerge = 1u << 24;
static const uint kFlagHasNormal = 1u << 25;
static const uint kFlagHasUv = 1u << 26;
static const uint kFlagSkinned = 1u << 27;
static const uint kFlagDirect = 1u << 28;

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
StructuredBuffer<PackJob> Jobs : register(t10);

RWTexture2D<uint4> RingTex : register(u0);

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
	return (index & 1u) ? (packed >> 16u) : (packed & 0xFFFFu);
}

int2 RingCoord(uint linTexel)
{
	return int2(linTexel & 2047u, linTexel >> 11u);
}

float UnpackSignedByte(uint packed, uint shift)
{
	return (float((packed >> shift) & 0xFFu) * (1.0 / 255.0)) * 2.0 - 1.0;
}

float3 UnpackSigned3(uint packed)
{
	return float3(
		UnpackSignedByte(packed, 0u),
		UnpackSignedByte(packed, 8u),
		UnpackSignedByte(packed, 16u));
}

float3 TurnMerged(MergedInstance inst, float3 dir)
{
	return float3(
		dot(dir, float3(inst.Row0.x, inst.Row1.x, inst.Row2.x)),
		dot(dir, float3(inst.Row0.y, inst.Row1.y, inst.Row2.y)),
		dot(dir, float3(inst.Row0.z, inst.Row1.z, inst.Row2.z)));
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

void ResolveGeometrySource(
	PackJob job,
	out uint vHeap,
	out uint iHeap,
	out uint sHeap,
	out bool halfPos,
	out uint stride,
	out uint vOff,
	out uint iOff,
	out uint sOff,
	out uint trisPerSlot,
	out uint instBase)
{
	if ((job.AttrOffsetsAndFlags & kFlagDirect) != 0u) {
		vHeap = job.DirectHeapsAndStride & 0xFu;
		iHeap = (job.DirectHeapsAndStride >> 4u) & 0xFu;
		sHeap = 0u;
		halfPos = (job.DirectHeapsAndStride & 0x1000u) != 0u;
		stride = job.DirectHeapsAndStride >> 16u;
		vOff = job.DirectVertexOffset;
		iOff = job.DirectIndexOffset;
		sOff = 0u;
		trisPerSlot = 1u;
		instBase = 0u;
	} else {
		Record rec = Records[job.RecordSlot];
		vHeap = rec.Heaps & 0xFu;
		iHeap = (rec.Heaps >> 4u) & 0xFu;
		sHeap = (rec.Heaps >> 8u) & 0xFu;
		halfPos = (rec.Heaps & 0x1000u) != 0u;
		stride = rec.Stride;
		vOff = rec.VertexOffset;
		iOff = rec.IndexOffset;
		sOff = rec.SlotOffset;
		trisPerSlot = max(rec.TrianglesPerSlot, 1u);
		instBase = rec.InstanceBase;
	}
}

// Entry 1: Packs localPos.xyz + octNormal16x2 (1 uint4 per vertex) into SharedGeometryRing.
[numthreads(64, 1, 1)] void CS_PackPosNormal(uint3 dtid : SV_DispatchThreadID) {
	uint v = ElementOffset + dtid.x;
	PackJob job = Jobs[JobIndex];
	if (v >= job.VertexCount)
		return;

	uint vHeap, iHeap, sHeap, stride, vOff, iOff, sOff, trisPerSlot, instBase;
	bool halfPos;
	ResolveGeometrySource(job, vHeap, iHeap, sHeap, halfPos, stride, vOff, iOff, sOff, trisPerSlot, instBase);

	uint normOff = job.AttrOffsetsAndFlags & 0xFFu;
	bool isMerge = (job.AttrOffsetsAndFlags & kFlagMerge) != 0u;
	bool hasNorm = (job.AttrOffsetsAndFlags & kFlagHasNormal) != 0u;

	float3 localPos;
	float3 localNorm = float3(0.0, 0.0, 1.0);

	if (isMerge) {
		uint mVert = LoadU16(iHeap, iOff, v);
		uint vAddr = vOff + mVert * stride;
		uint2 packedPos = HeapLoad2(vHeap, vAddr);
		float3 shapePos = float3(
			f16tof32(packedPos.x),
			f16tof32(packedPos.x >> 16u),
			f16tof32(packedPos.y));
		uint instSlot = v / max(trisPerSlot * 3u, 3u);
		uint mergedInst = LoadU16(sHeap, sOff, instSlot);
		MergedInstance inst = Instances[instBase + mergedInst];
		localPos = inst.PositionScale.w * TurnMerged(inst, shapePos) + inst.PositionScale.xyz;
		if (hasNorm) {
			uint np = HeapLoad(vHeap, vAddr + normOff);
			localNorm = TurnMerged(inst, UnpackSigned3(np));
		}
	} else {
		uint vAddr = vOff + v * stride;
		if (halfPos) {
			uint2 packedPos = HeapLoad2(vHeap, vAddr);
			localPos = float3(
				f16tof32(packedPos.x),
				f16tof32(packedPos.x >> 16u),
				f16tof32(packedPos.y));
		} else {
			localPos = asfloat(HeapLoad3(vHeap, vAddr));
		}
		if (hasNorm) {
			uint np = HeapLoad(vHeap, vAddr + normOff);
			localNorm = UnpackSigned3(np);
		}
	}

	uint octN = PackOctNormal16x2(localNorm);
	RingTex[RingCoord(job.RingPosBaseTexel + v)] = uint4(asuint(localPos.x), asuint(localPos.y), asuint(localPos.z), octN);
}

	// Entry 2: Packs 4 x half2 UVs per uint4 texel into SharedGeometryRing.
	[numthreads(64, 1, 1)] void CS_PackUVs(uint3 dtid : SV_DispatchThreadID)
{
	uint q = ElementOffset + dtid.x;
	PackJob job = Jobs[JobIndex];
	uint uvTexels = (job.VertexCount + 3u) >> 2u;
	if (q >= uvTexels)
		return;

	uint vHeap, iHeap, sHeap, stride, vOff, iOff, sOff, trisPerSlot, instBase;
	bool halfPos;
	ResolveGeometrySource(job, vHeap, iHeap, sHeap, halfPos, stride, vOff, iOff, sOff, trisPerSlot, instBase);

	uint uvOff = (job.AttrOffsetsAndFlags >> 8u) & 0xFFu;
	bool isMerge = (job.AttrOffsetsAndFlags & kFlagMerge) != 0u;
	bool hasUv = (job.AttrOffsetsAndFlags & kFlagHasUv) != 0u;

	uint4 packedUvs = uint4(0u, 0u, 0u, 0u);
	if (hasUv) {
		[unroll] for (uint k = 0u; k < 4u; ++k)
		{
			uint v = (q << 2u) + k;
			if (v < job.VertexCount) {
				uint srcV = isMerge ? LoadU16(iHeap, iOff, v) : v;
				uint vAddr = vOff + srcV * stride;
				uint uvVal = HeapLoad(vHeap, vAddr + uvOff);
				if (k == 0u)
					packedUvs.x = uvVal;
				else if (k == 1u)
					packedUvs.y = uvVal;
				else if (k == 2u)
					packedUvs.z = uvVal;
				else
					packedUvs.w = uvVal;
			}
		}
	}
	RingTex[RingCoord(job.RingUvBaseTexel + q)] = packedUvs;
}

// Entry 3: Packs 8 x uint16 indices per uint4 texel into SharedGeometryRing.
[numthreads(64, 1, 1)] void CS_PackIndices(uint3 dtid : SV_DispatchThreadID) {
	uint g = ElementOffset + dtid.x;
	PackJob job = Jobs[JobIndex];
	uint idxTexels = (job.IndexCount + 7u) >> 3u;
	if (g >= idxTexels)
		return;

	uint vHeap, iHeap, sHeap, stride, vOff, iOff, sOff, trisPerSlot, instBase;
	bool halfPos;
	ResolveGeometrySource(job, vHeap, iHeap, sHeap, halfPos, stride, vOff, iOff, sOff, trisPerSlot, instBase);

	uint4 packedIdx = uint4(0u, 0u, 0u, 0u);
	[unroll] for (uint p = 0u; p < 4u; ++p)
	{
		uint base = (g << 3u) + (p << 1u);
		uint lo = (base < job.IndexCount) ? LoadU16(iHeap, iOff, base) : 0u;
		uint hi = (base + 1u < job.IndexCount) ? LoadU16(iHeap, iOff, base + 1u) : 0u;
		uint word = (lo & 0xFFFFu) | ((hi & 0xFFFFu) << 16u);
		if (p == 0u)
			packedIdx.x = word;
		else if (p == 1u)
			packedIdx.y = word;
		else if (p == 2u)
			packedIdx.z = word;
		else
			packedIdx.w = word;
	}
	RingTex[RingCoord(job.RingIdxBaseTexel + g)] = packedIdx;
}

	// Entry 4: Packs skinned vertex blend weights (half4 = 2 uint32) + bone indices (u8x4 = 1 uint32).
	[numthreads(64, 1, 1)] void CS_PackSkinWeights(uint3 dtid : SV_DispatchThreadID)
{
	uint v = ElementOffset + dtid.x;
	PackJob job = Jobs[JobIndex];
	if (v >= job.VertexCount || (job.AttrOffsetsAndFlags & kFlagSkinned) == 0u)
		return;

	uint vHeap, iHeap, sHeap, stride, vOff, iOff, sOff, trisPerSlot, instBase;
	bool halfPos;
	ResolveGeometrySource(job, vHeap, iHeap, sHeap, halfPos, stride, vOff, iOff, sOff, trisPerSlot, instBase);

	uint skinOff = (job.AttrOffsetsAndFlags >> 16u) & 0xFFu;
	uint vAddr = vOff + v * stride;
	uint2 weightsHalf4 = HeapLoad2(vHeap, vAddr + skinOff);
	uint boneIndicesU8x4 = HeapLoad(vHeap, vAddr + skinOff + 8u);
	RingTex[RingCoord(job.RingSkinBaseTexel + v)] = uint4(weightsHalf4.x, weightsHalf4.y, boneIndicesU8x4, 0u);
}

// =========================================================================
// Entry 5: Samples diffuse texture mip-tail average linear RGB & optional
//          128x128 mip-filtered alpha-cutout mask into shared D3D11->D3D12 staging textures.
// =========================================================================
Texture2D<float4> SrcDiffuseTex : register(t0);
SamplerState LinearWrapSampler : register(s0);
RWTexture2D<float4> OutAlbedoRow : register(u0);             // 1024x1 R16G16B16A16_FLOAT
RWTexture2DArray<unorm float> OutAlphaTiles : register(u1);  // 128x128x16 R8_UNORM (when AuxParam bit 0 != 0)

[numthreads(8, 8, 1)] void CS_SampleMaterialThumb(uint3 dtid : SV_DispatchThreadID) {
	// AuxParam:
	//   bit 0     = write 128x128 mip-filtered alpha tile into OutAlphaTiles slice ((AuxParam >> 8) & 0xFF)
	//   bit 1     = decode non-SRGB diffuse texture via pow(2.2) to physical linear albedo
	//   JobIndex  = destination slot in OutAlbedoRow.x
	if ((AuxParam & 1u) != 0u && dtid.x < 128u && dtid.y < 128u) {
		uint sliceIdx = (AuxParam >> 8u) & 0xFFu;
		uint srcW = 128u, srcH = 128u, srcMips = 1u;
		SrcDiffuseTex.GetDimensions(0u, srcW, srcH, srcMips);
		float2 uv = (float2(dtid.xy) + 0.5) / 128.0;
		float scale = max(float(max(srcW, srcH)) / 128.0, 1.0);
		float a = 0.0;
		if (srcMips > 1u && scale > 1.0) {
			// Sample 1 mip finer than 128x128 with 2x2 bilinear taps to preserve thin foliage twigs
			// and Ignacio Castano coverage-preserved mipmaps while keeping atlas L2-cache resident (4 MiB).
			float mip = clamp(log2(scale) - 1.0, 0.0, float(srcMips - 1u));
			float2 halfTex = float2(0.25, 0.25) / 128.0;
			a = 0.25 * (SrcDiffuseTex.SampleLevel(LinearWrapSampler, uv + float2(-halfTex.x, -halfTex.y), mip).a +
						   SrcDiffuseTex.SampleLevel(LinearWrapSampler, uv + float2(halfTex.x, -halfTex.y), mip).a +
						   SrcDiffuseTex.SampleLevel(LinearWrapSampler, uv + float2(-halfTex.x, halfTex.y), mip).a +
						   SrcDiffuseTex.SampleLevel(LinearWrapSampler, uv + float2(halfTex.x, halfTex.y), mip).a);
		} else if (scale > 1.5) {
			// Unmipped high-res source fallback: 4x4 box filter spanning the exact 1/128 texel footprint.
			float2 baseUv = float2(dtid.xy) / 128.0;
			float2 subStep = float2(0.25, 0.25) / 128.0;
			[unroll] for (uint sy = 0u; sy < 4u; ++sy)
			{
				[unroll] for (uint sx = 0u; sx < 4u; ++sx)
				{
					a += SrcDiffuseTex.SampleLevel(LinearWrapSampler, baseUv + (float2(sx, sy) + 0.5) * subStep, 0.0).a;
				}
			}
			a *= (1.0 / 16.0);
		} else {
			a = SrcDiffuseTex.SampleLevel(LinearWrapSampler, uv, 0.0).a;
		}
		OutAlphaTiles[uint3(dtid.xy, sliceIdx)] = a;
	}
	if (dtid.x == 0u && dtid.y == 0u) {
		bool decodeSrgb = (AuxParam & 2u) != 0u;
		float3 sum = float3(0.0, 0.0, 0.0);
		float3 fallbackSum = float3(0.0, 0.0, 0.0);
		float wSum = 0.0;
		[unroll] for (uint y = 0u; y < 4u; ++y)
		{
			[unroll] for (uint x = 0u; x < 4u; ++x)
			{
				float2 uv = (float2(x, y) + 0.5) * 0.25;
				// Sample mip 4 with alpha-weighted averaging so foliage cutout cards with black
				// transparent margins keep true leaf linear albedo instead of 2x-4x darkened GI bounce.
				float4 raw = SrcDiffuseTex.SampleLevel(LinearWrapSampler, uv, 4.0);
				float3 s = saturate(raw.rgb);
				if (decodeSrgb) {
					s = pow(s, 2.2);
				}
				fallbackSum += s;
				if (raw.a > 0.05) {
					sum += s * raw.a;
					wSum += raw.a;
				}
			}
		}
		float3 avgRgb = (wSum > 0.05) ? (sum / wSum) : (fallbackSum * (1.0 / 16.0));
		OutAlbedoRow[int2(JobIndex & 1023u, 0)] = float4(avgRgb, 1.0);
	}
}

// =========================================================================
// Entry 6: Fullscreen debug view blit (D3D12 RayTracingDebugCS shared RGBA8
//          -> active PostTonemap scene target when DXR debug view is active).
// =========================================================================
Texture2D<float4> DxrDebugSrc : register(t0);
RWTexture2D<float4> BackbufferDst : register(u0);

[numthreads(8, 8, 1)] void CS_BlitDebugOverlay(uint3 dtid : SV_DispatchThreadID) {
	// JobIndex = dstWidth, ElementOffset = dstHeight, ElementCount = srcWidth, AuxParam = srcHeight
	if (dtid.x >= JobIndex || dtid.y >= ElementOffset)
		return;
	float2 uv = (float2(dtid.xy) + 0.5) / float2(max(JobIndex, 1u), max(ElementOffset, 1u));
	int2 srcCoord = int2(uv * float2(max(ElementCount, 1u), max(AuxParam, 1u)));
	srcCoord = clamp(srcCoord, int2(0, 0), int2(max(ElementCount, 1u) - 1u, max(AuxParam, 1u) - 1u));
	BackbufferDst[dtid.xy] = float4(DxrDebugSrc.Load(int3(srcCoord, 0)).rgb, 1.0);
}
