// SPDX-License-Identifier: GPL-3.0-only
// Phase D3-A: Shared SM6.6 Bindless structures and helpers for DistantNanite D3D12 Hardware Visibility Buffer.
// Exact layout parity with cs::nanite (.snan v1) and NaniteDagCullCS.hlsl / NaniteDagGBuffer.hlsl.

#ifndef FO4_DX12_NANITE_VIS_COMMON_HLSLI
#define FO4_DX12_NANITE_VIS_COMMON_HLSLI

static const uint kClusterTwoSided = 1u << 0;
static const uint kClusterAlphaTest = 1u << 1;
static const uint kInvalidSlice = 0xFFFFu;
static const uint kInvalidDescriptor = 0xFFFFFFFFu;
static const uint kMaxClustersPerBucket = 524288u;  // 4 buckets x 524288 = 2097152 (matches D3D11 1:1; 2 pairs/texel in 1024x1024 SharedVisClustersTex)
static const uint kMaxClusterVertsDraw = 192u;      // 64 tris x 3 verts

// Standard sampler indices matching D3D12Descriptors::StandardSampler.
static const uint kSamplerPointClamp = 0u;
static const uint kSamplerLinearClamp = 1u;
static const uint kSamplerPointWrap = 2u;
static const uint kSamplerLinearWrap = 3u;
static const uint kSamplerAnisoWrap = 4u;

// Counters buffer byte offsets (256 bytes total, RWByteAddressBuffer):
//   0:        candidateCount
//   4..19:    bucketCount[0..3] (0=Opaque1S, 1=Opaque2S, 2=Alpha1S, 3=Alpha2S)
//   32..43:   DispatchIndirect args for ClusterCull (groupsX, 1, 1)
//   48..111:  4 x D3D12_DRAW_ARGUMENTS (16 bytes each: VertexCount=192, InstanceCount, StartVertex=0, StartInstance=0)
//   112..127: PackMeta uint4(endPair0, endPair1, endPair2, totalPairs) for coalesced 2-pair SharedVisClustersTex packing
//   128..139: DispatchIndirect args for Mode 5 PackSharedVisClusters ((totalPairs+63)/64, 1, 1)
static const uint kOffCandidateCount = 0u;
static const uint kOffBucketCountBase = 4u;
static const uint kOffClusterCullArgs = 32u;
static const uint kOffDrawArgsBase = 48u;
static const uint kOffPackMeta = 112u;
static const uint kOffPackDispatchArgs = 128u;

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

struct SnanVertex
{
	uint PosXY;          // low16 = unorm16 X, high16 = unorm16 Y
	uint PosZAndNormal;  // low16 = unorm16 Z, [16..23]=octX snorm8, [24..31]=octY snorm8
	uint PackedUV;       // half2
	uint ColorAndFlags;  // RGBA8
};

struct SnanMaterial
{
	float4 BaseColor;  // xyz = linear fallback albedo, w = alphaTestRef
	float Roughness;
	float Metallic;
	float AO;
	float FoliageSubsurface;
	uint SlicesPacked;  // low16 = albedoSlice, high16 = normalSlice
	uint FlagsAndPad;   // low16 = MaterialFlags
	float2 UvScale;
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

struct VisVSOut
{
	float4 Position: SV_Position;
	float2 UV: TEXCOORD0;
	nointerpolation uint Payload: PAYLOAD;
	nointerpolation uint AlbedoSlice: ALBEDOSLICE;
	nointerpolation float AlphaRef: ALPHAREF;
};

// Constant buffer bound at b1 (kFrameCbv) — 416 bytes, 16-byte aligned.
cbuffer NaniteVisFrameCB : register(b1)
{
	row_major float4x4 CullViewProj;
	row_major float4x4 WorldToClipRevZ;
	float4 FrustumPlanes[6];
	float4 EffectivePosAdjust;   // xyz = PosAdjust + WorldOffset, w = nearPlane
	float4 EffectiveEyeWorld;    // xyz = EyeWorldOrigin + WorldOffset, w = projFactor
	float4 WorldOffsetAndError;  // xyz = WorldOffset, w = pixelErrorThreshold
	float4 HiZParams;            // xy = halfRenderDim, zw = HiZMaxMip0Dim
	uint4 Counts;                // x = instanceCount, y = maxCandidates, z = maxClustersPerBucket, w = options (bit0=hasHiZ, bit1=coneCull, bit2=disableCellMask)
	float4 RenderParams;         // x = renderW, y = renderH, z = hizDepthEps, w = maxDrawDistance
	float4 AtlasParams;          // x = atlasSize, y = mipBias, z = reserved, w = spherePad
	uint4 SrvIndices0;           // x = Instances, y = Meshes, z = Groups, w = Clusters
	uint4 SrvIndices1;           // x = Vertices, y = TriIndices, z = Materials, w = LoadedCellMask
	uint4 SrvIndices2;           // x = HiZMax, y = NearRevZ, z = AlbedoAtlas, w = VisibleClustersSRV
	uint4 UavIndices0;           // x = Counters (RWByteAddress), y = Candidates, z = VisibleClustersUAV, w = SharedVisClustersTex
	uint4 UavIndices1;           // x = RevZTexSRV (R32_FLOAT), y = PayloadTexSRV (R32_UINT), z = SharedVisTex (R32G32B32A32_UINT UAV), w = Reserved
};

float3 UnpackLocalPosition(SnanCluster cl, SnanVertex v)
{
	float3 q = float3(
				   float(v.PosXY & 0xFFFFu),
				   float(v.PosXY >> 16u),
				   float(v.PosZAndNormal & 0xFFFFu)) *
	           (1.0 / 65535.0);
	return (cl.BoundSphere.xyz - cl.BoundSphere.w) + q * (2.0 * cl.BoundSphere.w);
}

float2 UnpackVertexUV(SnanVertex v)
{
	return float2(f16tof32(v.PackedUV), f16tof32(v.PackedUV >> 16u));
}

uint LoadTriVertexIndex(ByteAddressBuffer triIndices, uint firstTriByte, uint vertexId)
{
	uint byteAddr = firstTriByte + vertexId;
	uint word = triIndices.Load(byteAddr & ~3u);
	return (word >> ((byteAddr & 3u) * 8u)) & 0xFFu;
}

uint MakePayload(uint visSlot, uint triIdx)
{
	return ((visSlot + 1u) << 6u) | (triIdx & 0x3Fu);
}

#endif
