// SPDX-License-Identifier: GPL-3.0-or-later
// BSUtilityShader non-skinned TREE_ANIM vertex shaders (19 descriptors, 14 unique stock DXBC blobs,
// byte-identical across AE 1.11.240 and OG 1.10.163).
//
// When FO4_FOLIAGE_VS is enabled, routes directional/spot/omni/depth shadow-map geometry through
// the exact same Phase F3 4-layer hierarchical wind (FO4Foliage::EvaluateTreeWindUnits) and Phase F2
// shrub interaction (FO4Foliage::SampleShrubBendUnits) as DFPrepass.hlsl, eliminating stock TREE_ANIM
// normal inflation & giant out-of-phase shadow sway on trees.

#if defined(FO4_FOLIAGE_VS)
#	include "Common/SharedData.hlsli"
#	include "FO4/Foliage.hlsli"
#endif

#ifndef MERGE_INSTANCED
#	define MERGE_INSTANCED 0
#endif
#ifndef ALPHA_TEST
#	define ALPHA_TEST 0
#endif
#ifndef CLAMP_Z
#	define CLAMP_Z 0
#endif
#ifndef UTILITY_TREE_MODE
#	define UTILITY_TREE_MODE 0
#endif

// Output mode enum (matches stock BSUtilityShader descriptor bits):
//   0 = CLIP_ONLY        (0x0400001b, 0x2500001b)
//   1 = DEPTH            (0x0400209b, 0x0400401b, 0x0400409b, 0x0400c01b, 0x0400c09b,
//                         0x1400c09b, 0x8400c09b, 0x04a0409b, 0x04a0c01b, 0x04a0c09b)
//   2 = PARABOLOID       (0x0401401b, 0x0401409b, 0x04a1409b)
//   3 = UV_CLIPZ         (0x0404001b)
//   4 = NORMAL_UV_COLOR  (0x0500009b)
//   5 = UV_COLOR         (0x0600009b, 0x2500009b)

cbuffer PerFrame : register(b12)
{
	float4 WorldToView_row0;
	float4 WorldToView_row1;
	float4 WorldToView_row2;
	float4 WorldToView_row3;
	float4 ViewToClip_row0;
	float4 ViewToClip_row1;
	float4 ViewToClip_row2;
	float4 ViewToClip_row3;
	float4 WorldToClip_row0;
	float4 WorldToClip_row1;
	float4 WorldToClip_row2;
	float4 WorldToClip_row3;
	float4 PerFramePad[23];
	float4 PosAdjust;
};

#if UTILITY_TREE_MODE == 2
cbuffer PerTechnique : register(b0)
{
	float4 ParaboloidPad;
	float4 ParaboloidParams;  // x = invFar, y = hemisphereSign (+1 / -1)
};
#endif

#if ALPHA_TEST || UTILITY_TREE_MODE == 3
cbuffer PerMaterial : register(b1)
{
	float4 TexCoordOffsetScale;  // xy = offset, zw = scale
};
#endif

cbuffer PerGeometry : register(b2)
{
	float4 World_row0;
	float4 World_row1;
	float4 World_row2;
	float4 World_row3;
	float4 GeometryPad4;
	float4 TreeParams;
	float4 GeometryPad6;
#if MERGE_INSTANCED
	uint4 AttributeOffsets;     // x = normal, y = binormal, z = uv, w = color
	uint4 MergeInstanceParams;  // x = stride, y = trisPerShape, z = startIndex
	float4 GeometryPad9;
#endif
	float4 WindVector;
	float4 WindVectorEx;
};

#if MERGE_INSTANCED
ByteAddressBuffer g_MergedVertices : register(t5);
ByteAddressBuffer g_MergedIndices : register(t6);
ByteAddressBuffer g_MergedObjects : register(t7);

struct MergedTransform
{
	float4 row0;
	float4 row1;
	float4 row2;
	float4 row3;
	float4 tint;
};

StructuredBuffer<MergedTransform> g_MergedTransforms : register(t8);

uint LoadMergedIndex(ByteAddressBuffer buffer, uint entry)
{
	uint odd = entry & 1;
	uint packed = buffer.Load(2 * entry - 2 * odd);
	return (packed & 0xFFFF) * (1 - odd) + (packed >> 16) * odd;
}

float2 UnpackHalf2(uint packed)
{
	return float2(f16tof32(packed), f16tof32(packed >> 16));
}

float UnpackUnormByte(uint packed, uint shift)
{
	return ((packed >> shift) & 0xFF) / 255.0;
}

float4 UnpackUnorm4(uint packed)
{
	return float4(UnpackUnormByte(packed, 0), UnpackUnormByte(packed, 8),
		UnpackUnormByte(packed, 16), UnpackUnormByte(packed, 24));
}

float UnpackSignedByte(uint packed, uint shift)
{
	return UnpackUnormByte(packed, shift) * 2.0 - 1.0;
}

float3 UnpackSigned3(uint packed)
{
	return float3(UnpackSignedByte(packed, 0), UnpackSignedByte(packed, 8),
		UnpackSignedByte(packed, 16));
}

float3 TurnMerged(MergedTransform transform, float3 direction)
{
	return float3(
		dot(direction, float3(transform.row0.x, transform.row1.x, transform.row2.x)),
		dot(direction, float3(transform.row0.y, transform.row1.y, transform.row2.y)),
		dot(direction, float3(transform.row0.z, transform.row1.z, transform.row2.z)));
}

float3 PlaceMerged(MergedTransform transform, float3 pos)
{
	return transform.row3.w * TurnMerged(transform, pos) + transform.row3.xyz;
}
#endif

struct VS_INPUT
{
#if MERGE_INSTANCED
	uint vertex_id: SV_VertexID;
#else
	float4 position: POSITION0;
	float2 texcoord: TEXCOORD0;
	float4 normal: NORMAL0;
	float4 binormal: BINORMAL0;
	float4 color: COLOR0;
#endif
};

struct VS_OUTPUT
{
	float4 position: SV_POSITION;
#if UTILITY_TREE_MODE == 1
#	if ALPHA_TEST
	float4 depthAndUV: TEXCOORD4;
	float4 color: TEXCOORD5;
#	else
	float2 depth: TEXCOORD1;
#	endif
#elif UTILITY_TREE_MODE == 2
#	if ALPHA_TEST
	float4 uv: TEXCOORD0;
	float3 paraboloid: TEXCOORD1;
	float4 color: TEXCOORD5;
#	else
	float3 paraboloid: TEXCOORD1;
#	endif
#elif UTILITY_TREE_MODE == 3
	float4 uv: TEXCOORD0;
	float clipZ: TEXCOORD1;
#elif UTILITY_TREE_MODE == 4
	float4 uv: TEXCOORD0;
	float4 viewNormal: TEXCOORD1;
	float4 color: TEXCOORD5;
#elif UTILITY_TREE_MODE == 5
	float4 uv: TEXCOORD0;
	float4 color: TEXCOORD5;
#endif
};

float3 TransformPosition(float4 row0, float4 row1, float4 row2, float3 offset, float4 pos)
{
	float3 translation = float3(row0.w - offset.x, row1.w - offset.y, row2.w - offset.z);
	return float3(
		dot(float4(row0.xyz, translation.x), pos),
		dot(float4(row1.xyz, translation.y), pos),
		dot(float4(row2.xyz, translation.z), pos));
}

float WindHalfRange()
{
	return (WindVectorEx.y - WindVectorEx.x) * 0.5;
}

float3 TreeThrow(float ratio, float seed, float wind)
{
	float2 gust = sin(sin(ratio * -1.5 + seed + wind) * float2(3.1415927, 6.2831853));
	float3 swing = ((gust.x * 0.3 + gust.y + 2.0) * WindHalfRange() + WindVectorEx.x) * ratio;
	return swing / 3.0;
}

float3 BendTree(float3 origin, float3 delta, float distance, float3 lean)
{
	return normalize(delta + lean) * distance + origin;
}

VS_OUTPUT main(VS_INPUT input)
{
	VS_OUTPUT output;

#if MERGE_INSTANCED
	uint mergedVertex = input.vertex_id + MergeInstanceParams.z;
	MergedTransform merged = g_MergedTransforms[LoadMergedIndex(g_MergedObjects,
		mergedVertex / (MergeInstanceParams.y * 3))];
	uint mergedAddress = LoadMergedIndex(g_MergedIndices, mergedVertex) * MergeInstanceParams.x;
	uint2 packedPos = g_MergedVertices.Load2(mergedAddress);
	float3 localPos = float3(UnpackHalf2(packedPos.x), UnpackHalf2(packedPos.y).x);
	float4 position = float4(PlaceMerged(merged, localPos), 1.0);
	uint normalPacked = g_MergedVertices.Load(mergedAddress + AttributeOffsets.x);
	float3 normal = TurnMerged(merged, UnpackSigned3(normalPacked));
#	if ALPHA_TEST
	float2 uvIn = UnpackHalf2(g_MergedVertices.Load(mergedAddress + AttributeOffsets.z));
#	endif
	uint colorPacked = g_MergedVertices.Load(mergedAddress + AttributeOffsets.w);
	float4 vertexColor = UnpackUnorm4(colorPacked);
#else
	float4 position = float4(input.position.xyz, 1.0);
	float3 normal = input.normal.xyz * 2.0 - 1.0;
	float4 vertexColor = input.color;
#	if ALPHA_TEST || UTILITY_TREE_MODE == 3
	float2 uvIn = input.texcoord;
#	endif
#endif

#if defined(FO4_FOLIAGE_VS)
	const float3 foliageLocalRestPos = position.xyz;
	const float3 foliageLocalRestNormal = normal;
#endif

	float3 treeOrigin = float3(
		World_row0.w - PosAdjust.x,
		World_row1.w - PosAdjust.y,
		World_row2.w - PosAdjust.z);
	float windSeed = treeOrigin.x + treeOrigin.y + treeOrigin.z + PosAdjust.x + PosAdjust.y + PosAdjust.z;
	float windPhase = (normal.x + normal.y + normal.z) * 3.0 + windSeed;
	float2 windScale = TreeParams.wz * float2(20.0, 0.035);
	float windStrength = windScale.x;
	float windClock = windStrength * WindVectorEx.z * 5.0;
	float leafAngle = WindVector.w * windClock + windPhase;
	float leafGust = sin(leafAngle) * WindHalfRange() + WindVectorEx.x;
	float leafSway = leafGust * windScale.y;
	float windWeight = saturate(vertexColor.a);

#if defined(FO4_FOLIAGE_VS)
	// Suppress stock isotropic normal inflation when Phase F3 Next-Gen hierarchical wind is active.
	if (!FO4Foliage::IsNextGenWindActive())
		position.xyz = normal * leafSway * windWeight + position.xyz;
#else
	position.xyz = normal * leafSway * windWeight + position.xyz;
#endif

	float3 treePlaced = TransformPosition(World_row0, World_row1, World_row2, PosAdjust.xyz, position);
	float treeDepth = dot(World_row3, position);
	float3 treeDelta = treePlaced - treeOrigin;
	float treeDistance = length(treeDelta);

#if defined(FO4_FOLIAGE_VS)
	float4 world;
	[branch] if (FO4Foliage::IsNextGenWindActive())
	{
		const float3 absTreeOrigin = treeOrigin + PosAdjust.xyz;
		const float3 absVertPos = treePlaced + PosAdjust.xyz;
		const float3 windDisp = FO4Foliage::EvaluateTreeWindUnits(
			absTreeOrigin, absVertPos, foliageLocalRestPos, foliageLocalRestNormal,
			windWeight, FO4Foliage::FoliageWindCurr, FO4Foliage::WindClockCurr());
		world = float4(treePlaced + windDisp, treeDepth);
	}
	else
	{
		float treeRatio = (treeDelta.x + treeDelta.y + treeDelta.z) / TreeParams.x;
		float3 windLean;
		sincos(WindVector.x, windLean.y, windLean.x);
		windLean.z = 0.0;
		world = float4(BendTree(treeOrigin, treeDelta, treeDistance,
						   (TreeThrow(treeRatio, windSeed, WindVector.w * WindVectorEx.z * windStrength) * windLean) * windWeight),
			treeDepth);
	}
	[branch] if (FO4Foliage::IsInteractionActive())
	{
		const float3 absTreeOrigin = treeOrigin + PosAdjust.xyz;
		const float3 absVertPos = world.xyz + PosAdjust.xyz;
		world.xyz += FO4Foliage::SampleShrubBendUnits(
			FO4Foliage::FoliageBendCurr, absTreeOrigin, absVertPos, foliageLocalRestPos.z, windWeight);
	}
#else
	float treeRatio = (treeDelta.x + treeDelta.y + treeDelta.z) / TreeParams.x;
	float3 windLean;
	sincos(WindVector.x, windLean.y, windLean.x);
	windLean.z = 0.0;
	float4 world = float4(BendTree(treeOrigin, treeDelta, treeDistance,
							  (TreeThrow(treeRatio, windSeed, WindVector.w * WindVectorEx.z * windStrength) * windLean) * windWeight),
		treeDepth);
#endif

#if UTILITY_TREE_MODE == 0
	output.position = float4(
		dot(WorldToClip_row0, world),
		dot(WorldToClip_row1, world),
		dot(WorldToClip_row2, world),
		dot(WorldToClip_row3, world));
#elif UTILITY_TREE_MODE == 1
	float clipZ = dot(WorldToClip_row2, world);
#	if CLAMP_Z
	clipZ = max(clipZ, 0.0);
#	endif
	float clipW = dot(WorldToClip_row3, world);
	output.position = float4(
		dot(WorldToClip_row0, world),
		dot(WorldToClip_row1, world),
		clipZ,
		clipW);
#	if ALPHA_TEST
	output.depthAndUV = float4(clipZ, clipW, uvIn * TexCoordOffsetScale.zw + TexCoordOffsetScale.xy);
	output.color = float4(vertexColor.rgb, 1.0);
#	else
	output.depth = float2(clipZ, clipW);
#	endif
#elif UTILITY_TREE_MODE == 2
	float4 clip = float4(
		dot(WorldToClip_row0, world),
		dot(WorldToClip_row1, world),
		dot(WorldToClip_row2, world),
		dot(WorldToClip_row3, world));
	float3 p = clip.xyz / clip.w;
	float hemiZ = clip.z * ParaboloidParams.y;
	float dist = length(p);
	float depthOut = dist * ParaboloidParams.x;
	float3 dir = normalize(normalize(p) + float3(0.0, 0.0, ParaboloidParams.y));
	output.position = float4(dir.xy / dir.z, depthOut, clip.w);
	output.paraboloid = float3(depthOut, clip.w, hemiZ * 0.5 + 0.5);
#	if ALPHA_TEST
	output.uv = float4(uvIn * TexCoordOffsetScale.zw + TexCoordOffsetScale.xy, 1.0, 1.0);
	output.color = float4(vertexColor.rgb, 1.0);
#	endif
#elif UTILITY_TREE_MODE == 3
	float clipZ = dot(WorldToClip_row2, world);
	output.position = float4(
		dot(WorldToClip_row0, world),
		dot(WorldToClip_row1, world),
		clipZ,
		dot(WorldToClip_row3, world));
	output.uv = float4(uvIn * TexCoordOffsetScale.zw + TexCoordOffsetScale.xy, 1.0, 1.0);
	output.clipZ = clipZ;
#elif UTILITY_TREE_MODE == 4
	output.position = float4(
		dot(WorldToClip_row0, world),
		dot(WorldToClip_row1, world),
		dot(WorldToClip_row2, world),
		dot(WorldToClip_row3, world));
	output.uv = float4(uvIn * TexCoordOffsetScale.zw + TexCoordOffsetScale.xy, 1.0, 1.0);
	float4 col0 = float4(World_row0.x, World_row1.x, World_row2.x, World_row3.x);
	float4 col1 = float4(World_row0.y, World_row1.y, World_row2.y, World_row3.y);
	float4 col2 = float4(World_row0.z, World_row1.z, World_row2.z, World_row3.z);
	float3 row0 = float3(dot(WorldToView_row0, col0), dot(WorldToView_row0, col1), dot(WorldToView_row0, col2));
	float3 row1 = float3(dot(WorldToView_row1, col0), dot(WorldToView_row1, col1), dot(WorldToView_row1, col2));
	float3 row2 = float3(dot(WorldToView_row2, col0), dot(WorldToView_row2, col1), dot(WorldToView_row2, col2));
	output.viewNormal = float4(dot(row0, normal), dot(row1, normal), dot(row2, normal), 1.0);
	output.color = float4(vertexColor.rgb, 1.0);
#elif UTILITY_TREE_MODE == 5
	output.position = float4(
		dot(WorldToClip_row0, world),
		dot(WorldToClip_row1, world),
		dot(WorldToClip_row2, world),
		dot(WorldToClip_row3, world));
	output.uv = float4(uvIn * TexCoordOffsetScale.zw + TexCoordOffsetScale.xy, 1.0, 1.0);
	output.color = float4(vertexColor.rgb, 1.0);
#endif

	return output;
}
