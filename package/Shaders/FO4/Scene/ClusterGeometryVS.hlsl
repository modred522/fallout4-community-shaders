// SPDX-License-Identifier: GPL-3.0-only
// Phase G1: Zero-copy 8-Heap GPU Cluster Geometry Vertex Shader.
// Supports both:
//   - Perspective World Z-Prepass (default: jittered CameraViewProj + PosAdjust, paired with MinDepth=0.01 viewport)
//   - Orthographic Sun Shadow Cascades (SHADOW_PROJECTION: exact FO4 row-vector worldToShadow + depth pancaking)
// Variants: MERGE_INSTANCED, ALPHA_TEST, SHADOW_PROJECTION.

cbuffer Draw : register(b0)
{
	uint ChunkBase;
};

cbuffer PassCamera : register(b1)
{
	row_major float4x4 CameraMatrix;  // Perspective: CameraViewProj; Shadow: FO4 row-vector worldToShadow[c]
	float4 CameraPosAdjust;           // Perspective: world origin offset; Shadow: unused (0)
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
	uint Flags;  // bit 0: vertex-colour alpha joins test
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

struct VS_OUTPUT
{
	float4 Position: SV_Position;
	float2 TexCoord: TEXCOORD0;
	float VertexAlpha: TEXCOORD1;
	nointerpolation float AlphaRef: TEXCOORD2;
	nointerpolation uint Flags: TEXCOORD3;
};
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

uint HeapLoad(uint heap, uint address){ HEAP_SWITCH(Load(address)) } uint2 HeapLoad2(uint heap, uint address){ HEAP_SWITCH(Load2(address)) } uint3 HeapLoad3(uint heap, uint address){ HEAP_SWITCH(Load3(address)) }

uint LoadU16(uint heap, uint base, uint index)
{
	uint packed = HeapLoad(heap, base + 2u * index - 2u * (index & 1u));
	return (index & 1u) ? (packed >> 16u) : (packed & 0xffffu);
}

#ifdef ALPHA_TEST
VS_OUTPUT main(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
#else
float4 main(uint vertex : SV_VertexID, uint instance : SV_InstanceID) : SV_Position
#endif
{
#ifdef ALPHA_TEST
	VS_OUTPUT output = (VS_OUTPUT)0;
#	define RETURN_POSITION(p) \
		output.Position = p;   \
		return output;
#else
#	define RETURN_POSITION(p) return p;
#endif

	uint2 chunk = Chunks[ChunkBase + instance];
	Record record = Records[chunk.x];
	uint index = chunk.y + vertex;
	if (index >= record.IndexCount) {
		RETURN_POSITION(float4(0.0, 0.0, 0.0, 1.0))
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

	uint instanceSlot = index / max(record.TrianglesPerSlot * 3u, 3u);
	uint mergedInstance = LoadU16(slotHeap, record.SlotOffset, instanceSlot);
	MergedInstance inst = Instances[record.InstanceBase + mergedInstance];
	float3 instancePosition = float3(
		dot(localPosition, float3(inst.Row0.x, inst.Row1.x, inst.Row2.x)),
		dot(localPosition, float3(inst.Row0.y, inst.Row1.y, inst.Row2.y)),
		dot(localPosition, float3(inst.Row0.z, inst.Row1.z, inst.Row2.z)));
	float4 position = float4(inst.PositionScale.w * instancePosition + inst.PositionScale.xyz, 1.0);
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

#ifdef SHADOW_PROJECTION
	// Absolute world position -> exact FO4 row-vector worldToShadow[c] -> NDC [-1..1] + depth pancaking.
	float4 worldPos = float4(
		dot(record.World[0], position),
		dot(record.World[1], position),
		dot(record.World[2], position),
		1.0);
	float4 uvz = mul(worldPos, CameraMatrix);
	float4 clip = float4(uvz.x * 2.0 - 1.0, 1.0 - uvz.y * 2.0, max(uvz.z, 0.0), 1.0);
#else
	// Camera-relative world position -> exact FO4 jittered CameraViewProj (matches DoZPrePass/DFPrepass).
	float4x4 world = float4x4(record.World[0], record.World[1], record.World[2], record.World[3]);
	world[0].w -= CameraPosAdjust.x;
	world[1].w -= CameraPosAdjust.y;
	world[2].w -= CameraPosAdjust.z;
	float4 worldPos = mul(world, position);
	float4 clip = mul(CameraMatrix, worldPos);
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
	RETURN_POSITION(clip)
}
