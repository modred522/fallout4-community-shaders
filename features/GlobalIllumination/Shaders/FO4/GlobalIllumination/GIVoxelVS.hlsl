// SPDX-License-Identifier: GPL-3.0-only
// World-space vertex puller for GI voxelization & GI Sun Ortho Shadow Map,
// reusing OccluderBatch heaps and merge-instance pool without touching engine PerFrame CB.

cbuffer Draw : register(b0)
{
	uint ChunkBase;
}

#ifdef GI_SUN_SHADOW
cbuffer SunShadowParams : register(b1)
{
	float4 SunOrigin;  // xyz = texel-snapped world anchor (FO4 units), w = unused
	float4 SunRight;   // xyz = ortho right axis, w = invHalfExtent
	float4 SunUp;      // xyz = ortho up axis, w = invDepthSpan
	float4 SunDepth;   // xyz = -sunDir (forward into scene), w = unused
}
#endif

// Mirrors OccluderBatch.h BatchRecord.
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

ByteAddressBuffer Heap0 : register(t0);
ByteAddressBuffer Heap1 : register(t1);
ByteAddressBuffer Heap2 : register(t2);
ByteAddressBuffer Heap3 : register(t3);
ByteAddressBuffer Heap4 : register(t4);
ByteAddressBuffer Heap5 : register(t5);
ByteAddressBuffer Heap6 : register(t6);
ByteAddressBuffer Heap7 : register(t7);
StructuredBuffer<MergedInstance> Instances : register(t8);
StructuredBuffer<uint2> Chunks : register(t9);
StructuredBuffer<Record> Records : register(t10);

#ifdef ALPHA_TEST
struct AlphaRecord
{
	float4 UvTransform;
	float AlphaRef;
	uint Flags;
	uint UvOffset;
	uint ColorOffset;
};
StructuredBuffer<AlphaRecord> AlphaRecords : register(t11);
Buffer<float4> HeapColor0 : register(t20);
Buffer<float4> HeapColor1 : register(t21);
Buffer<float4> HeapColor2 : register(t22);
Buffer<float4> HeapColor3 : register(t23);
Buffer<float4> HeapColor4 : register(t24);
Buffer<float4> HeapColor5 : register(t25);
Buffer<float4> HeapColor6 : register(t26);
Buffer<float4> HeapColor7 : register(t27);

float HeapColorAlpha(uint heap, uint address)
{
	uint element = address / 4u;
	switch (heap) {
	case 0:
		return HeapColor0.Load(element).w;
	case 1:
		return HeapColor1.Load(element).w;
	case 2:
		return HeapColor2.Load(element).w;
	case 3:
		return HeapColor3.Load(element).w;
	case 4:
		return HeapColor4.Load(element).w;
	case 5:
		return HeapColor5.Load(element).w;
	case 6:
		return HeapColor6.Load(element).w;
	default:
		return HeapColor7.Load(element).w;
	}
}
#endif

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

uint HeapLoad(uint heap, uint address){
	HEAP_SWITCH(Load(address))
}

uint2 HeapLoad2(uint heap, uint address){
	HEAP_SWITCH(Load2(address))
}

uint3 HeapLoad3(uint heap, uint address){
	HEAP_SWITCH(Load3(address))
}

uint LoadU16(uint heap, uint base, uint index)
{
	uint packed = HeapLoad(heap, base + 2u * index - 2u * (index & 1u));
	return (index & 1u) ? (packed >> 16u) : (packed & 0xffffu);
}

struct VS_OUTPUT
{
#ifdef GI_SUN_SHADOW
	float4 Position: SV_Position;
#	ifdef ALPHA_TEST
	float2 TexCoord: TEXCOORD0;
	float VertexAlpha: TEXCOORD1;
	nointerpolation float AlphaRef: TEXCOORD2;
	nointerpolation uint Flags: TEXCOORD3;
#	endif
#else
	float3 WorldPos: TEXCOORD0;
	nointerpolation uint Valid: TEXCOORD1;
#	ifdef ALPHA_TEST
	float2 TexCoord: TEXCOORD2;
	float VertexAlpha: TEXCOORD3;
	nointerpolation float AlphaRef: TEXCOORD4;
	nointerpolation uint Flags: TEXCOORD5;
#	endif
#endif
};

VS_OUTPUT main(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
	VS_OUTPUT output = (VS_OUTPUT)0;
	uint2 chunk = Chunks[ChunkBase + instance];
	Record record = Records[chunk.x];
	uint index = chunk.y + vertex;
	if (index >= record.IndexCount) {
#ifdef GI_SUN_SHADOW
		output.Position = float4(0.0, 0.0, 0.0, 0.0);
#else
		output.Valid = 0u;
#endif
		return output;
	}

	uint vertexHeap = record.Heaps & 0xfu;
	uint indexHeap = (record.Heaps >> 4u) & 0xfu;

#ifdef MERGE_INSTANCED
	uint slotHeap = (record.Heaps >> 8u) & 0xfu;
	uint mergedVertex = LoadU16(indexHeap, record.IndexOffset, index);
	uint vertexAddress = record.VertexOffset + mergedVertex * record.Stride;
	uint2 packedPosition = HeapLoad2(vertexHeap, vertexAddress);
	float3 localPosition = float3(
		f16tof32(packedPosition.x),
		f16tof32(packedPosition.x >> 16u),
		f16tof32(packedPosition.y));

	uint instanceSlot = index / (record.TrianglesPerSlot * 3u);
	uint mergedInstance = LoadU16(slotHeap, record.SlotOffset, instanceSlot);

	MergedInstance instanceTransform = Instances[record.InstanceBase + mergedInstance];
	float3 instancePosition = float3(
		dot(localPosition, float3(instanceTransform.Row0.x, instanceTransform.Row1.x, instanceTransform.Row2.x)),
		dot(localPosition, float3(instanceTransform.Row0.y, instanceTransform.Row1.y, instanceTransform.Row2.y)),
		dot(localPosition, float3(instanceTransform.Row0.z, instanceTransform.Row1.z, instanceTransform.Row2.z)));
	float4 position = float4(
		instanceTransform.PositionScale.w * instancePosition + instanceTransform.PositionScale.xyz,
		1.0);
#else
	uint vertexIndex = LoadU16(indexHeap, record.IndexOffset, index);
	uint vertexAddress = record.VertexOffset + vertexIndex * record.Stride;
	float3 localPosition;
	if (record.Heaps & 0x1000u) {
		uint2 packedPosition = HeapLoad2(vertexHeap, vertexAddress);
		localPosition = float3(
			f16tof32(packedPosition.x),
			f16tof32(packedPosition.x >> 16u),
			f16tof32(packedPosition.y));
	} else {
		localPosition = asfloat(HeapLoad3(vertexHeap, vertexAddress));
	}
	float4 position = float4(localPosition, 1.0);
#endif

	// Absolute world position (FO4 units) matching OccluderRecordTable world bounds.
	float4x4 world = float4x4(record.World[0], record.World[1], record.World[2], record.World[3]);
	float3 worldPos = mul(world, position).xyz;

#ifdef GI_SUN_SHADOW
	float3 rel = worldPos - SunOrigin.xyz;
	float ndcX = dot(rel, SunRight.xyz) * SunRight.w;
	float ndcY = dot(rel, SunUp.xyz) * SunRight.w;
	float depth01 = dot(rel, SunDepth.xyz) * SunUp.w + 0.5;
	output.Position = float4(ndcX, ndcY, depth01, 1.0);
#else
	output.WorldPos = worldPos;
	output.Valid = 1u;
#endif

#ifdef ALPHA_TEST
	AlphaRecord alpha = AlphaRecords[chunk.x];
	uint packedTexCoord = HeapLoad(vertexHeap, vertexAddress + alpha.UvOffset);
	float2 uv = float2(f16tof32(packedTexCoord), f16tof32(packedTexCoord >> 16u));
	output.TexCoord = uv * alpha.UvTransform.zw + alpha.UvTransform.xy;
	output.VertexAlpha = 1.0;
	if (alpha.Flags & 1u) {
#	ifdef MERGE_INSTANCED
		uint packedColor = HeapLoad(vertexHeap, vertexAddress + alpha.ColorOffset);
		output.VertexAlpha = (packedColor >> 24u) / 255.0;
#	else
		output.VertexAlpha = HeapColorAlpha(vertexHeap, vertexAddress + alpha.ColorOffset);
#	endif
	}
	output.AlphaRef = alpha.AlphaRef;
	output.Flags = alpha.Flags;
#endif
	return output;
}
