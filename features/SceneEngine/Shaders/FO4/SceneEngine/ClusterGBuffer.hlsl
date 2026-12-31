// SPDX-License-Identifier: GPL-3.0-only
// Phase G2: Quasi-Bindless Unified PBR G-Buffer Vertex & Pixel Shader for 64-triangle GPU clusters.
// Zero-copy reads FO4's 8 engine raw vertex/index heaps + 262,144-entry MergedInstance pool,
// reproduces DFPrepass.hlsl bit-for-bit across L0 Vanilla / L1 *_orm.dds / L2 Data\PBRMaterials\*.json,
// 3D POM + Parallax Soft Shadows, FO4 Sphere-Map View Normals, static Motion Vectors, and VertexAO.
//
// Compile defines:
//   Always: StandardShaderDefines() (FRAMEBUFFER_REGISTER=b4, ENABLE_LL), FO4_PBR_PREPASS=1, VANILLA_PBR=1, FO4_PREPASS_VERTEX_AO=1
//   VS: MERGE_INSTANCED (0/1), ALPHA_TEST (0/1)
//   PS: ALPHA_TEST (0/1), USE_TEX_ARRAY (0/1), GLOWMAP (0/1)

#ifndef MERGE_INSTANCED
#	define MERGE_INSTANCED 0
#endif
#ifndef ALPHA_TEST
#	define ALPHA_TEST 0
#endif
#ifndef USE_TEX_ARRAY
#	define USE_TEX_ARRAY 0
#endif
#ifndef GLOWMAP
#	define GLOWMAP 0
#endif
#ifndef GRADIENT_REMAP
#	define GRADIENT_REMAP 0
#endif

// Mirrors MaterialBucketPool.h GBufferMaterialFlags.
static const uint kMatFlagHasVertexColor = 1u << 0;
static const uint kMatFlagAlphaTest = 1u << 1;
static const uint kMatFlagVertexAlpha = 1u << 2;
static const uint kMatFlagHasEnvmap = 1u << 3;
static const uint kMatFlagHasGlowMap = 1u << 4;
static const uint kMatFlagHasMaterialTex = 1u << 5;
static const uint kMatFlagParallaxEligible = 1u << 6;
static const uint kMatFlagTwoSided = 1u << 7;
static const uint kMatFlagMergeInstanced = 1u << 8;
static const uint kMatFlagHasOwnEmit = 1u << 9;
static const uint kMatFlagUseTexArray = 1u << 10;
static const uint kMatFlagGradientRemap = 1u << 11;
static const uint kMatFlagFoliage = 1u << 12;
static const uint kMatFlagFoliageLeafMask = 1u << 13;

// Mirrors MaterialBucketPool.h GBufferSlotRecord (112 bytes).
struct GBufferSlotRecord
{
	float4 UvTransform;    // offset.xy, scale.zw
	float4 SpecParams;     // x = smoothness, y = specColorScale, z = subsurfaceRolloff, w = envMapScale
	float4 EmitAndAlpha;   // xyz = linear emissive RGB * scale, w = alphaRef
	float4 WetnessAndPbr;  // x = wetnessSpecScale, y = wetnessSpecPowerScale, z = pbrLaneCode, w = wetnessSpecMin
	float4 PaletteParams;  // x = lookupScale (gradient remap V offset), yzw = 0
	uint4 AttrOffsets;     // x = normalOffset, y = binormalOffset, z = uvOffset, w = colorOffset
	uint4 SlicesAndFlags;  // x = albedoSlice, y = normalSlice, z = materialSlice, w = materialFlagsBitmask
};

cbuffer DrawCB : register(b0)
{
	uint ChunkBase;
	uint3 DrawPad;
};

cbuffer GBufferCameraCB : register(b1)
{
	row_major float4x4 WorldToClip;
	row_major float4x4 WorldToView;
	row_major float4x4 UnjitteredWorldToClip;
	row_major float4x4 PreviousWorldToClip;
	row_major float4x4 ViewToWorld;
	float4 PosAdjust;
	float4 PreviousPosAdjust;
	float4 WetnessAndFlags;  // x = worldWetnessX, y = extraTargetsMask, z = parallaxAllowed, w = 0
};

struct VS_OUTPUT
{
	float4 Position: SV_POSITION;
	float3 TangentRow0: TEXCOORD0;
	float3 TangentRow1: TEXCOORD1;
	float3 TangentRow2: TEXCOORD2;
	float4 CurrPosAndU: TEXCOORD3;
	float4 PrevPosAndV: TEXCOORD4;
	float4 VertexColor: COLOR0;
	nointerpolation uint SlotIndex: COLOR1;
};

#ifdef CLUSTER_GBUFFER_VS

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
	float4 Tint;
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
StructuredBuffer<GBufferSlotRecord> SlotRecords : register(t11);

Buffer<float4> HeapColor0 : register(t20);
Buffer<float4> HeapColor1 : register(t21);
Buffer<float4> HeapColor2 : register(t22);
Buffer<float4> HeapColor3 : register(t23);
Buffer<float4> HeapColor4 : register(t24);
Buffer<float4> HeapColor5 : register(t25);
Buffer<float4> HeapColor6 : register(t26);
Buffer<float4> HeapColor7 : register(t27);

#	define HEAP_SWITCH(call)  \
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
} uint2 HeapLoad2(uint heap, uint address){
	HEAP_SWITCH(Load2(address))
} uint4 HeapLoad4(uint heap, uint address){
	HEAP_SWITCH(Load4(address))
}

float4 HeapColorLoad(uint heap, uint address)
{
	uint element = address / 4u;
	switch (heap) {
	case 0:
		return HeapColor0.Load(element);
	case 1:
		return HeapColor1.Load(element);
	case 2:
		return HeapColor2.Load(element);
	case 3:
		return HeapColor3.Load(element);
	case 4:
		return HeapColor4.Load(element);
	case 5:
		return HeapColor5.Load(element);
	case 6:
		return HeapColor6.Load(element);
	default:
		return HeapColor7.Load(element);
	}
}

uint LoadU16(uint heap, uint base, uint index)
{
	uint packed = HeapLoad(heap, base + 2u * index - 2u * (index & 1u));
	return (index & 1u) ? (packed >> 16u) : (packed & 0xffffu);
}

float UnpackUnormByte(uint packed, uint shift)
{
	return float((packed >> shift) & 0xFFu) * (1.0 / 255.0);
}

float4 UnpackUnorm4(uint packed)
{
	return float4(
		UnpackUnormByte(packed, 0u),
		UnpackUnormByte(packed, 8u),
		UnpackUnormByte(packed, 16u),
		UnpackUnormByte(packed, 24u));
}

float UnpackSignedByte(uint packed, uint shift)
{
	return UnpackUnormByte(packed, shift) * 2.0 - 1.0;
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

float3 ConcatenateRow(float4 viewRow, float3 col0, float3 col1, float3 col2)
{
	return float3(dot(viewRow.xyz, col0), dot(viewRow.xyz, col1), dot(viewRow.xyz, col2));
}

float3 ProjectBasis(float3 row, float3 t, float3 b, float3 n)
{
	return float3(dot(row, t), dot(row, b), dot(row, n));
}

VS_OUTPUT main(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
	VS_OUTPUT output = (VS_OUTPUT)0;

	uint2 chunk = Chunks[ChunkBase + instance];
	Record record = Records[chunk.x];
	uint index = chunk.y + vertex;
	if (index >= record.IndexCount) {
		output.Position = float4(0.0, 0.0, 0.0, 1.0);
		return output;
	}

	GBufferSlotRecord slotRec = SlotRecords[chunk.x];
	uint matFlags = slotRec.SlicesAndFlags.w;
	uint vertexHeap = record.Heaps & 0xfu;
	uint indexHeap = (record.Heaps >> 4u) & 0xfu;

#	if MERGE_INSTANCED
	uint slotHeap = (record.Heaps >> 8u) & 0xfu;
	uint mergedVertex = LoadU16(indexHeap, record.IndexOffset, index);
	uint vertexAddress = record.VertexOffset + mergedVertex * record.Stride;
	uint2 packedPos = HeapLoad2(vertexHeap, vertexAddress);
	float4 localPosAndTanX = float4(
		f16tof32(packedPos.x),
		f16tof32(packedPos.x >> 16u),
		f16tof32(packedPos.y),
		f16tof32(packedPos.y >> 16u));

	uint instanceSlot = index / max(record.TrianglesPerSlot * 3u, 3u);
	uint mergedInstance = LoadU16(slotHeap, record.SlotOffset, instanceSlot);
	MergedInstance inst = Instances[record.InstanceBase + mergedInstance];

	float3 localPosition = inst.PositionScale.w * TurnMerged(inst, localPosAndTanX.xyz) + inst.PositionScale.xyz;
	uint normalPacked = HeapLoad(vertexHeap, vertexAddress + slotRec.AttrOffsets.x);
	uint binormalPacked = HeapLoad(vertexHeap, vertexAddress + slotRec.AttrOffsets.y);
	float3 normal = normalize(TurnMerged(inst, UnpackSigned3(normalPacked)));
	float3 binormal = normalize(TurnMerged(inst, UnpackSigned3(binormalPacked)));
	float3 tangent = normalize(TurnMerged(inst, float3(
													localPosAndTanX.w,
													UnpackSignedByte(normalPacked, 24u),
													UnpackSignedByte(binormalPacked, 24u))));

	float4 vertexColor = float4(1.0, 1.0, 1.0, 1.0);
	if ((matFlags & (kMatFlagHasVertexColor | kMatFlagVertexAlpha)) != 0u) {
		uint colorPacked = HeapLoad(vertexHeap, vertexAddress + slotRec.AttrOffsets.w);
		float4 rawColor = UnpackUnorm4(colorPacked);
		vertexColor = float4(pow(max(inst.Tint.x * rawColor.rgb, 0.0), 2.2), rawColor.a);
	}
#	else
	uint vertexIndex = LoadU16(indexHeap, record.IndexOffset, index);
	uint vertexAddress = record.VertexOffset + vertexIndex * record.Stride;

	float3 localPosition;
	float tanX;
	if ((record.Heaps & 0x1000u) != 0u) {
		uint2 packedPos = HeapLoad2(vertexHeap, vertexAddress);
		localPosition = float3(
			f16tof32(packedPos.x),
			f16tof32(packedPos.x >> 16u),
			f16tof32(packedPos.y));
		tanX = f16tof32(packedPos.y >> 16u);
	} else {
		float4 fullPos = asfloat(HeapLoad4(vertexHeap, vertexAddress));
		localPosition = fullPos.xyz;
		tanX = fullPos.w;
	}

	uint normalPacked = HeapLoad(vertexHeap, vertexAddress + slotRec.AttrOffsets.x);
	uint binormalPacked = HeapLoad(vertexHeap, vertexAddress + slotRec.AttrOffsets.y);
	float4 n4 = UnpackUnorm4(normalPacked);
	float4 b4 = UnpackUnorm4(binormalPacked);
	float3 normal = normalize(n4.xyz * 2.0 - 1.0);
	float3 binormal = normalize(b4.xyz * 2.0 - 1.0);
	float3 tangent = normalize(float3(tanX, n4.w * 2.0 - 1.0, b4.w * 2.0 - 1.0));

	float4 vertexColor = float4(1.0, 1.0, 1.0, 1.0);
	if ((matFlags & (kMatFlagHasVertexColor | kMatFlagVertexAlpha)) != 0u) {
		float4 rawColor = HeapColorLoad(vertexHeap, vertexAddress + slotRec.AttrOffsets.w);
		vertexColor = float4(pow(max(rawColor.rgb, 0.0), 2.2), rawColor.a);
	}
#	endif

	// Exact DFPrepass.hlsl:2639 TransformPosition: subtract PosAdjust from world translation BEFORE dot!
	// Computing absWorldPos first destroys ~8 bits of float32 mantissa far from world origin (~100,000 units),
	// causing +-0.0078 unit depth error that fails hardware LESS_EQUAL Z-prepass tests (leaving stale G-Buffer ghosting)
	// and introduces quantized motion-vector jitter into DLSS-SR/DLSS-G.
	float4 position = float4(localPosition, 1.0);
	float3 currTrans = float3(
		record.World[0].w - PosAdjust.x,
		record.World[1].w - PosAdjust.y,
		record.World[2].w - PosAdjust.z);
	float3 currWorldPos = float3(
		dot(float4(record.World[0].xyz, currTrans.x), position),
		dot(float4(record.World[1].xyz, currTrans.y), position),
		dot(float4(record.World[2].xyz, currTrans.z), position));
	float3 prevTrans = float3(
		record.World[0].w - PreviousPosAdjust.x,
		record.World[1].w - PreviousPosAdjust.y,
		record.World[2].w - PreviousPosAdjust.z);
	float3 prevWorldPos = float3(
		dot(float4(record.World[0].xyz, prevTrans.x), position),
		dot(float4(record.World[1].xyz, prevTrans.y), position),
		dot(float4(record.World[2].xyz, prevTrans.z), position));
	output.Position = mul(WorldToClip, float4(currWorldPos, 1.0));

	// Exact DFPrepass.hlsl view-space TBN row construction.
	float3 col0 = float3(record.World[0].x, record.World[1].x, record.World[2].x);
	float3 col1 = float3(record.World[0].y, record.World[1].y, record.World[2].y);
	float3 col2 = float3(record.World[0].z, record.World[1].z, record.World[2].z);
	float3 viewRow0 = ConcatenateRow(WorldToView[0], col0, col1, col2);
	float3 viewRow1 = ConcatenateRow(WorldToView[1], col0, col1, col2);
	float3 viewRow2 = ConcatenateRow(WorldToView[2], col0, col1, col2);
	output.TangentRow0 = ProjectBasis(viewRow0, tangent, binormal, normal);
	output.TangentRow1 = ProjectBasis(viewRow1, tangent, binormal, normal);
	output.TangentRow2 = ProjectBasis(viewRow2, tangent, binormal, normal);

	uint packedUV = HeapLoad(vertexHeap, vertexAddress + slotRec.AttrOffsets.z);
	float2 rawUV = float2(f16tof32(packedUV), f16tof32(packedUV >> 16u));
	float2 uv = rawUV * slotRec.UvTransform.zw + slotRec.UvTransform.xy;

	output.CurrPosAndU = float4(currWorldPos, uv.x);
	output.PrevPosAndV = float4(prevWorldPos, uv.y);
	output.VertexColor = vertexColor;
	output.SlotIndex = chunk.x;
	return output;
}

#else  // CLUSTER_GBUFFER_PS

#	include "FO4/Foliage.hlsli"
#	include "FO4/PBR.hlsli"

#	if !USE_TEX_ARRAY
#		include "Common/Random.hlsli"
// FO4: landscape/object depth scale matching DFPrepass.hlsl.
static const float FO4DepthScale = 0.5;

float HeightScaleOf(Texture2D<float4> a_texture, SamplerState a_sampler)
{
	uint width, height, mips;
	a_texture.GetDimensions(0, width, height, mips);
	if ((max(width, height) >> (mips - 1)) > 4)
		return 0.0;
	return a_texture.SampleLevel(a_sampler, 0.5, mips - 1).a < 254.5 / 255.0 ? FO4DepthScale : 0.0;
}
#		include "ExtendedMaterials/ExtendedMaterials.hlsli"
#	endif

#	if USE_TEX_ARRAY
Texture2DArray<float4> g_tAlbedo : register(t0);
Texture2DArray<float4> g_tNormalMap : register(t1);
Texture2DArray<float4> g_tMaterial : register(t2);
#	else
Texture2D<float4> g_tAlbedo : register(t0);
Texture2D<float4> g_tNormalMap : register(t1);
Texture2D<float4> g_tMaterial : register(t2);
#	endif
#	if GLOWMAP && !USE_TEX_ARRAY
Texture2D<float4> g_tGlowMap : register(t3);
SamplerState g_sGlowMap : register(s3);
#	endif
#	if GRADIENT_REMAP && !USE_TEX_ARRAY
Texture2D<float4> g_tGradient : register(t4);
SamplerState g_sGradient : register(s4);
#	endif

SamplerState g_sAlbedo : register(s0);
SamplerState g_sNormalMap : register(s1);
SamplerState g_sMaterial : register(s2);

StructuredBuffer<GBufferSlotRecord> SlotRecords : register(t11);

struct PS_OUTPUT
{
	float4 Albedo: SV_Target0;
	float2 NormalOct: SV_Target1;
	float4 Material: SV_Target2;
	float4 AuxA: SV_Target3;
	float4 SpecTint: SV_Target4;
	float2 MotionVec: SV_Target5;
	float4 ParallaxShadow: SV_Target6;
	float4 SssProfile: SV_Target7;
};

#	if !ALPHA_TEST
[earlydepthstencil]
#	endif
	PS_OUTPUT main(VS_OUTPUT input, uint isFrontFace : SV_IsFrontFace) {
		PS_OUTPUT output = (PS_OUTPUT)0;

		GBufferSlotRecord slotRec = SlotRecords[input.SlotIndex];
		uint matFlags = slotRec.SlicesAndFlags.w;
		float2 uv = float2(input.CurrPosAndU.w, input.PrevPosAndV.w);
		float parallaxShadow = 1.0;

#	if !USE_TEX_ARRAY
		// Exact DFPrepass.hlsl 3D POM + Parallax Soft Shadows for L1 Texture2D buckets with alpha height maps.
		// Hoist quad derivatives out of non-uniform per-slot/per-material branches to prevent cross-quad derivative NaNs.
		[branch] if (WetnessAndFlags.z > 0.5 && SharedData::extendedMaterialSettings.EnableParallax)
		{
			float3x3 viewToWorld = (float3x3)ViewToWorld;
			float3 worldPosition = input.CurrPosAndU.xyz;
			float3x3 tbnTr = transpose(mul(viewToWorld, float3x3(input.TangentRow0, input.TangentRow1, input.TangentRow2)));
			tbnTr[0] = normalize(tbnTr[0]);
			tbnTr[1] = normalize(tbnTr[1]);
			tbnTr[2] = normalize(tbnTr[2]);
			float3 vertexNormal = tbnTr[2];
			float3 ndx = ddx(vertexNormal);
			float3 ndy = ddy(vertexNormal);
			float3 fdx = ddx(worldPosition);
			float3 fdy = ddy(worldPosition);
			float mipLevel = ExtendedMaterials::GetMipLevel(uv, g_tMaterial);

			[branch] if ((matFlags & kMatFlagParallaxEligible) != 0u)
			{
				float heightScale = HeightScaleOf(g_tMaterial, g_sMaterial) * FO4PBR::GetParallaxScale(slotRec.WetnessAndPbr.z);
				[branch] if (heightScale > 0.0)
				{
					float3 cameraPosition = ViewToWorld._14_24_34;
					float3 viewPosition = mul(worldPosition - cameraPosition, viewToWorld);
					float3 viewDirection = normalize(cameraPosition - worldPosition);

					DisplacementParams displacementParams;
					displacementParams.DisplacementScale = 1.0;
					displacementParams.DisplacementOffset = 0.0;
					displacementParams.HeightScale = heightScale;
					displacementParams.FlattenAmount = 0.0;

					if (SharedData::extendedMaterialSettings.EnableParallaxWarpingFix) {
						float fragSize = rcp(max(length(max(abs(fdx), abs(fdy))), 1e-6));
						float normalDelta = length(max(abs(ndx), abs(ndy))) * fragSize;
						float3 flatCross = -cross(fdx, fdy);
						float flatLenSq = dot(flatCross, flatCross);
						float3 flatWorldNormal = (flatLenSq > 1e-12) ? (flatCross * rsqrt(flatLenSq)) : vertexNormal;
						float normalSmoothness = saturate(1.0 - dot(vertexNormal, flatWorldNormal));
						float facing = saturate(dot(vertexNormal, viewDirection));
						float grazing = 1.0 - facing;
						float bend = saturate(normalSmoothness + normalDelta);
						float silhouette = saturate(grazing - facing);
						displacementParams.FlattenAmount = saturate(silhouette * bend * rcp(max(facing, 0.0625)));
					}

					float screenNoise = Random::InterleavedGradientNoise(input.Position.xy, SharedData::FrameCount);
					float2 surfaceHeight = 0.0;
					StochasticOffsets meshOffset = (StochasticOffsets)0;
					uv = ExtendedMaterials::GetParallaxCoords(viewPosition.z, uv, mipLevel, viewDirection, tbnTr, screenNoise, g_tMaterial, g_sMaterial, 3, displacementParams, false, meshOffset, surfaceHeight);
					const float parallaxShadowQuality = viewPosition.z < ExtendedMaterials::ParallaxCheapDistance ? ExtendedMaterials::ParallaxNearShadowQuality : ExtendedMaterials::ParallaxFarShadowQuality;
					[branch] if (SharedData::extendedMaterialSettings.EnableShadows && parallaxShadowQuality > 0.0)
					{
						float sh0 = g_tMaterial.SampleLevel(g_sMaterial, uv, mipLevel).a;
						const float3 dirLightDirectionTS = mul(tbnTr, SharedData::DirLightDirection.xyz);
						parallaxShadow = ExtendedMaterials::GetParallaxSoftShadowMultiplier(uv, mipLevel, dirLightDirectionTS, sh0, g_tMaterial, g_sMaterial, 3, parallaxShadowQuality, screenNoise, displacementParams, false, meshOffset);
					}
				}
			}
		}
#	endif

#	if USE_TEX_ARRAY
		float4 albedoSample = g_tAlbedo.SampleBias(g_sAlbedo, float3(uv, float(slotRec.SlicesAndFlags.x)), SharedData::MipBias);
		float4 normalMapSample = g_tNormalMap.SampleBias(g_sNormalMap, float3(uv, float(slotRec.SlicesAndFlags.y)), SharedData::MipBias);
		float4 materialSample = ((matFlags & kMatFlagHasMaterialTex) != 0u) ?
	                                g_tMaterial.SampleBias(g_sMaterial, float3(uv, float(slotRec.SlicesAndFlags.z)), SharedData::MipBias) :
	                                float4(1.0, 1.0, 1.0, 1.0);
#	else
	float4 albedoSample = g_tAlbedo.SampleBias(g_sAlbedo, uv, SharedData::MipBias);
	float4 normalMapSample = g_tNormalMap.SampleBias(g_sNormalMap, uv, SharedData::MipBias);
	float4 materialSample = ((matFlags & kMatFlagHasMaterialTex) != 0u) ?
	                            g_tMaterial.SampleBias(g_sMaterial, uv, SharedData::MipBias) :
	                            float4(1.0, 1.0, 1.0, 1.0);
#	endif

#	if GRADIENT_REMAP && !USE_TEX_ARRAY
		// Exact DFPrepass.hlsl:1157-1166, 1215, 1769, 1818 grayscale-to-palette color remap:
		// Sample palette from raw albedoSample.y (before VC multiply), modulate gloss by gradientSample.w,
		// and disable VertexAO because COLOR0.x carries the palette row offset.
		float gradientU = pow(max(albedoSample.y, 0.0), 1.0 / 2.2);
		float gradientV = slotRec.PaletteParams.x;
		if ((matFlags & kMatFlagHasVertexColor) != 0u) {
			float gradientVcPow = pow(max(input.VertexColor.x, 0.0), 1.0 / 2.2);
			gradientV = gradientV - (1.0 - gradientVcPow);
		}
		float4 gradientSample = g_tGradient.SampleLevel(g_sGradient, float2(gradientU, gradientV), 0.0);
		float auxRoughness = materialSample.y * gradientSample.w;
		if ((matFlags & (kMatFlagHasVertexColor | kMatFlagVertexAlpha)) != 0u)
			albedoSample.a *= input.VertexColor.a;
		albedoSample.xyz = gradientSample.xyz;
#	else
	float auxRoughness = materialSample.y;
	const bool isStaticFoliage = ((matFlags & kMatFlagFoliage) != 0u) && FO4Foliage::IsActive();
	if ((matFlags & kMatFlagHasVertexColor) != 0u) {
		if (isStaticFoliage && FO4Foliage::ShouldDecoupleCanopyAO()) {
			const float vcMax = max(max(input.VertexColor.x, input.VertexColor.y), input.VertexColor.z);
			albedoSample.xyz *= input.VertexColor.xyz / max(vcMax, 0.05);
			albedoSample.a *= input.VertexColor.a;
		} else {
			albedoSample *= input.VertexColor;
		}
	} else if ((matFlags & kMatFlagVertexAlpha) != 0u) {
		albedoSample.a *= input.VertexColor.a;
	}
#	endif

#	if ALPHA_TEST
		if ((matFlags & kMatFlagFoliage) != 0u) {
			FO4Foliage::ClipLeafAlpha(albedoSample.a, slotRec.EmitAndAlpha.w, input.Position.xy);
		} else {
			clip(albedoSample.a - slotRec.EmitAndAlpha.w);
		}
#	endif

		// Exact FO4 tangent-space normal decode & view-space sphere-map packing (DFPrepass.hlsl:1449-1610).
		float2 nts_xy = normalMapSample.xy * 2.0 - 1.0;
		float nts_z = sqrt(1.0 - saturate(dot(nts_xy, nts_xy)));
		float3 nts = float3(nts_xy, (isFrontFace != 0u) ? nts_z : -nts_z);

		float3 tNorm = normalize(input.TangentRow0);
		float3 bNorm = normalize(input.TangentRow1);
		float3 nGeom = normalize(input.TangentRow2);
		float axisX = dot(tNorm, nts);
		float axisY = dot(bNorm, nts);
		float axisZ = dot(nGeom, nts);

		float3 nRawView = float3(axisX, axisY, axisZ);
		float nRawLenSq = dot(nRawView, nRawView);
		float3 nView = (nRawLenSq > 1e-12) ? (nRawView * rsqrt(nRawLenSq)) : float3(0.0, 0.0, -1.0);
		if (nView.z > 0.90) {
			float xyLenSq = dot(nView.xy, nView.xy);
			nView.xy = (xyLenSq > 1e-8) ? (nView.xy * (0.43588989 * rsqrt(xyLenSq))) : float2(0.43588989, 0.0);
			nView.z = 0.90;
		}
		float octZ = sqrt(max(nView.z * -8.0 + 8.0, 1e-4));
		output.NormalOct = nView.xy / octZ.xx + 0.5;

		// Exact DFPrepass.hlsl:1493-1556 Specular-Gloss + wetness scroll contract (sval = svScrolls ? (svRaw * anchor) : anchor).
		const float worldWetnessX = ((FO4SharedData::EnabledWetnessEffects & 8u) != 0u) ? 0.0 : WetnessAndFlags.x;
		const float2 anchor = slotRec.SpecParams.xy;
		const float2 target = float2(slotRec.WetnessAndPbr.y, slotRec.WetnessAndPbr.x);
		const bool2 svScrolls = (target >= 0.0);
		const float2 svRaw = worldWetnessX.xx * (target - anchor) + anchor;
		const float2 sval = svScrolls ? (svRaw * anchor) : anchor;
		const float wetSpecMin = max(slotRec.WetnessAndPbr.w, 0.0);
		const float lerpedMatX = materialSample.x * mad(-wetSpecMin, worldWetnessX, 1.0) + worldWetnessX * wetSpecMin;
		float gloss = auxRoughness * sval.x;
		float specMask = lerpedMatX * sval.y;
		const bool hasEnv = (matFlags & kMatFlagHasEnvmap) != 0u;
		const float envScale = hasEnv ? max(slotRec.SpecParams.w, 0.0) : 0.0;

		// Legacy default packing (overwritten immediately below when Unified PBR is active).
		output.Albedo = float4(albedoSample.xyz, slotRec.SpecParams.z);
		output.AuxA = float4(gloss, specMask, 0.0, 1.0);
		output.Material = float4(0.0, hasEnv ? (1.0 / 255.0) : 0.0, sqrt(envScale * 0.02), hasEnv ? 1.0 : 0.0);

	// Emissive + VertexAO (1.0 - vertexAO in MRT4.w for SSGI & Skylighting).
#	if GLOWMAP && !USE_TEX_ARRAY
		float4 glowSample = g_tGlowMap.SampleBias(g_sGlowMap, uv, SharedData::MipBias);
		output.SpecTint.xyz = glowSample.xyz * slotRec.EmitAndAlpha.xyz;
#	else
	output.SpecTint.xyz = ((matFlags & kMatFlagHasOwnEmit) != 0u) ? slotRec.EmitAndAlpha.xyz : float3(0.0, 0.0, 0.0);
#	endif
#	if GRADIENT_REMAP && !USE_TEX_ARRAY
		output.SpecTint.w = 0.0;
#	else
	output.SpecTint.w = ((matFlags & kMatFlagHasVertexColor) != 0u) ?
	                        (1.0 - max(max(input.VertexColor.x, input.VertexColor.y), input.VertexColor.z)) :
	                        0.0;
#	endif

		// Phase FL2-1: Tag static non-TREE_ANIM two-sided backlit foliage (hedges, shrubs, vines)
		// with unified kMaterialClassFoliage (253/255) & LeafTranslucencyMask (matching DFPrepass.hlsl:1935).
		bool wroteFoliageClass = false;
#	if !GRADIENT_REMAP
		if (isStaticFoliage) {
			float leafMask = ((matFlags & kMatFlagFoliageLeafMask) != 0u) ?
		                         saturate(materialSample.z) :
		                         FO4Foliage::VanillaFallbackLeafMask(output.Albedo.xyz, output.Albedo.w, slotRec.SpecParams.z * 100.0);
			if (leafMask > 0.004) {
				const float3 absPosWS = input.CurrPosAndU.xyz + PosAdjust.xyz;
				output.Albedo.xyz = FO4Foliage::ApplyWorldAutumnTint(output.Albedo.xyz, absPosWS, leafMask);
				output.Albedo.w = leafMask;
				output.AuxA = float4(min(gloss, 0.35), min(specMask, 0.25), 0.0, FO4Foliage::kMaterialClassFoliage);
				output.Material = float4(0.0, 0.0, 0.0, 0.0);
				wroteFoliageClass = true;
			}
		}
#	endif

		// Unified Metallic-Roughness PBR (100% shared FO4PBR kernel across L0/L1/L2; skips 253/255 foliage matching DFPrepass).
		// Screen-space normal variance is evaluated in uniform control flow for Kaplanyan/Tokuyoshi Specular AA.
		const float pbrSpecAA = FO4PBR::ComputeNormalVariance(nView);
		[branch] if (!wroteFoliageClass && FO4PBR::UseUnifiedAtPixel(input.Position.xy))
		{
			const float pbrLane = slotRec.WetnessAndPbr.z;
			const float3 pbrMatSample = materialSample.xyz;
			FO4PBR::Surface pbr;
			[branch] if (pbrLane >= FO4PBR::kLaneCodeJsonBase - 0.5)
			{
				const bool isJsonOrm = (pbrLane >= FO4PBR::kLaneCodeJsonOrmBase - 0.5);
				const uint ovSlot = isJsonOrm ? uint(round(pbrLane - FO4PBR::kLaneCodeJsonOrmBase)) : uint(round(pbrLane - FO4PBR::kLaneCodeJsonBase));
				pbr = FO4PBR::ApplyPbrOverride(
					ovSlot, isJsonOrm, output.Albedo.xyz, pbrMatSample, gloss, specMask, hasEnv, envScale);
			}
			else if (pbrLane >= FO4PBR::kLaneCodeTruePbrOrm - 0.5)
			{
				pbr = FO4PBR::DirectTruePBR(output.Albedo.xyz, pbrMatSample, slotRec.SpecParams.z);
			}
			else
			{
				const bool pbrIsDielectricEnv = abs(pbrLane - FO4PBR::kLaneCodeVanillaDielectric) < 0.5;
				const bool pbrAllowConductor = !pbrIsDielectricEnv && (slotRec.SpecParams.z <= 0.01);
				pbr = FO4PBR::CanonicalizeVanilla(
					output.Albedo.xyz, gloss, specMask, hasEnv, envScale, pbrAllowConductor, pbrMatSample.x);
			}
			pbr.roughness = FO4PBR::ApplySpecularAA(pbr.roughness, pbrSpecAA);
			if (FO4PBR::IsClearCoat(pbr.materialClass))
				pbr.auxRoughness = FO4PBR::ApplySpecularAA(pbr.auxRoughness, pbrSpecAA);
			output.Albedo = float4(pbr.baseColor, pbr.layerWeight);
			output.AuxA = float4(pbr.roughness, pbr.metallic, pbr.materialAO, pbr.materialClass);
			output.Material = float4(FO4PBR::EncodeDielectricF0(pbr.dielectricF0), pbr.auxRoughness, pbr.auxTint, 0.0);
		}

		// Exact DFPrepass.hlsl static Motion Vector (unjittered curr vs prev NDC).
		float4 currClip = mul(UnjitteredWorldToClip, float4(input.CurrPosAndU.xyz, 1.0));
		float4 prevClip = mul(PreviousWorldToClip, float4(input.PrevPosAndV.xyz, 1.0));
		float2 currNDC = currClip.xy / currClip.w;
		float2 prevNDC = prevClip.xy / prevClip.w;
		output.MotionVec = (currNDC - prevNDC) * float2(-0.5, 0.5);

		// Always clear/write extra prepass targets so surfaces over parallax/skin never retain stale values.
		output.ParallaxShadow = float4(parallaxShadow, 0.0, 0.0, 1.0);
		output.SssProfile = float4(0.0, 0.0, 0.0, 1.0);
		return output;
	}

#endif
