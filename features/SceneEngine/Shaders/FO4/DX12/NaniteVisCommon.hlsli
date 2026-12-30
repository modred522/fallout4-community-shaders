// SPDX-License-Identifier: GPL-3.0-only
// Phase D3-A: Shared SM6.6 Bindless structures and helpers for DistantNanite D3D12 Hardware Visibility Buffer.
// Exact layout parity with cs::nanite (.snan v1) and NaniteDagCullCS.hlsl / NaniteDagGBuffer.hlsl.

#ifndef FO4_DX12_NANITE_VIS_COMMON_HLSLI
#define FO4_DX12_NANITE_VIS_COMMON_HLSLI

static const uint kClusterTwoSided = 1u << 0;
static const uint kClusterAlphaTest = 1u << 1;
static const uint kInstIdxMask = 0x00FFFFFFu;  // low 24 bits of pair.x = instIdx; top 8 bits = IGN dither fade code
static const uint kCellMaskWords = 2048u;      // 256x256 loaded cell bitset; words [2048..2063] hold active cell transitions
static const uint kInvalidSlice = 0xFFFFu;
static const uint kInvalidDescriptor = 0xFFFFFFFFu;
static const uint kMaxClustersPerBucket = 524288u;  // 4 buckets x 524288 = 2097152 (matches D3D11 1:1; 2 pairs/texel in 1024x1024 SharedVisClustersTex)
static const uint kMaxClusterVertsDraw = 192u;      // 64 tris x 3 verts (VS fallback path)
static const uint kMaxClusterVertsMesh = 128u;      // Matches cs::nanite::kMaxClusterVerts (SM6.6 Mesh Shader payload = 3.5 KB)
static const uint kMaxClusterTrisMesh = 64u;        // Matches cs::nanite::kMaxClusterTris

// Standard sampler indices matching D3D12Descriptors::StandardSampler.
static const uint kSamplerPointClamp = 0u;
static const uint kSamplerLinearClamp = 1u;
static const uint kSamplerPointWrap = 2u;
static const uint kSamplerLinearWrap = 3u;
static const uint kSamplerAnisoWrap = 4u;

// Counters buffer byte offsets (256 bytes total, RWByteAddressBuffer):
//   0:        candidateCount
//   4..19:    hwBucketCount[0..3] (0=Opaque1S, 1=Opaque2S, 2=Alpha1S, 3=Alpha2S)
//   20..27:   swBucketCount[0..1] (0=Opaque1S_SW top of bucket 0, 1=Opaque2S_SW top of bucket 1)
//   32..43:   DispatchIndirect args for ClusterCull (groupsX, 1, 1)
//   48..111:  4 x D3D12_DRAW_ARGUMENTS (16 bytes each: VertexCount=192, InstanceCount, StartVertex=0, StartInstance=0)
//   112..127: PackMeta0 uint4(eHw0, eHw1, eHw2, eHw3) for coalesced 2-pair SharedVisClustersTex packing
//   128..143: DispatchIndirect args for Mode 5 PackSharedVisClusters ((totalPairs+63)/64, 1, 1, totalPairs)
//   144..207: 4 x uint4(groupsX, groupsY, 1, clusterCount) for 2D Indirect DispatchMesh (groupsX <= 32768 < 65535 limit)
//   208..239: 2 x uint4(groupsX, groupsY, 1, swCount) for 2D Indirect SW Raster Dispatch (Opaque1S_SW, Opaque2S_SW)
//   240..255: PackMeta1 uint4(eSw0, eSw1, totalPairs, 0)
static const uint kOffCandidateCount = 0u;
static const uint kOffBucketCountBase = 4u;
static const uint kOffSwBucketCountBase = 20u;
static const uint kOffClusterCullArgs = 32u;
static const uint kOffDrawArgsBase = 48u;
static const uint kOffPackMeta = 112u;
static const uint kOffPackDispatchArgs = 128u;
static const uint kOffMeshArgsBase = 144u;
static const uint kOffSwArgsBase = 208u;
static const uint kOffPackMetaSw = 240u;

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

struct VisMeshVertOut
{
	float4 Position: SV_Position;
	float2 UV: TEXCOORD0;
};

struct VisMeshPrimOut
{
	nointerpolation uint Payload: PAYLOAD;
	nointerpolation uint MatPacked: MATPACKED;  // low16 = albedoSlice, high16 = f32tof16(alphaRef)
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
	uint4 Counts;                // x = instanceCount, y = maxCandidates, z = maxClustersPerBucket, w = options (bit0=hasHiZ, bit1=coneCull, bit2=disableCellMask, bit3=enableSwRaster)
	float4 RenderParams;         // x = renderW, y = renderH, z = hizDepthEps, w = maxDrawDistance
	float4 AtlasParams;          // x = atlasSize, y = mipBias, z = asfloat(swVisBufUavIdx), w = spherePad
	uint4 SrvIndices0;           // x = Instances, y = Meshes, z = Groups, w = Clusters
	uint4 SrvIndices1;           // x = Vertices, y = TriIndices, z = Materials, w = LoadedCellMask
	uint4 SrvIndices2;           // x = HiZMax, y = NearRevZ, z = AlbedoAtlas, w = VisibleClustersSRV
	uint4 UavIndices0;           // x = Counters (RWByteAddress), y = Candidates, z = VisibleClustersUAV, w = SharedVisClustersTex
	uint4 UavIndices1;           // x = RevZTexSRV (R32_FLOAT), y = PayloadTexSRV (R32_UINT), z = SharedVisTex (R32G32B32A32_UINT UAV), w = CountersSRV (ByteAddress)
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

static const uint kSharedVertTexMask = 4095u;  // 4096-wide R32G32B32A32_UINT (1 SnanVertex / texel)
static const uint kSharedVertTexShift = 12u;
static const uint kSharedTriTexMask = 2047u;  // 2048-wide R32G32B32A32_UINT (16 index bytes = 4 uint words / texel)
static const uint kSharedTriTexShift = 11u;

SnanVertex LoadSnanVertex(Texture2D<uint4> vertsTex, uint idx)
{
	uint4 raw = vertsTex.Load(int3(int(idx & kSharedVertTexMask), int(idx >> kSharedVertTexShift), 0));
	SnanVertex v;
	v.PosXY = raw.x;
	v.PosZAndNormal = raw.y;
	v.PackedUV = raw.z;
	v.ColorAndFlags = raw.w;
	return v;
}

uint LoadTriWord(Texture2D<uint4> triTex, uint wordIdx)
{
	uint texIdx = wordIdx >> 2u;
	uint4 q = triTex.Load(int3(int(texIdx & kSharedTriTexMask), int(texIdx >> kSharedTriTexShift), 0));
	uint lane = wordIdx & 3u;
	return (lane == 0u) ? q.x : ((lane == 1u) ? q.y : ((lane == 2u) ? q.z : q.w));
}

uint LoadTriVertexIndex(Texture2D<uint4> triIndices, uint firstTriByte, uint vertexId)
{
	uint byteAddr = firstTriByte + vertexId;
	uint word = LoadTriWord(triIndices, byteAddr >> 2u);
	return (word >> ((byteAddr & 3u) * 8u)) & 0xFFu;
}

uint3 LoadTriIndices3(Texture2D<uint4> triIndices, uint firstTriByte, uint triIdx)
{
	uint baseAddr = firstTriByte + triIdx * 3u;
	uint wordIdx = baseAddr >> 2u;
	uint shift = (baseAddr & 3u) * 8u;
	uint texIdx = wordIdx >> 2u;
	uint lane = wordIdx & 3u;
	uint4 q0 = triIndices.Load(int3(int(texIdx & kSharedTriTexMask), int(texIdx >> kSharedTriTexShift), 0));
	uint w0 = (lane == 0u) ? q0.x : ((lane == 1u) ? q0.y : ((lane == 2u) ? q0.z : q0.w));
	uint w1 = 0u;
	if (shift >= 16u) {
		if (lane < 3u) {
			w1 = (lane == 0u) ? q0.y : ((lane == 1u) ? q0.z : q0.w);
		} else {
			uint nextTexIdx = texIdx + 1u;
			w1 = triIndices.Load(int3(int(nextTexIdx & kSharedTriTexMask), int(nextTexIdx >> kSharedTriTexShift), 0)).x;
		}
	}
	uint packed = (shift == 0u) ? w0 : ((w0 >> shift) | (w1 << (32u - shift)));
	return uint3(packed & 0xFFu, (packed >> 8u) & 0xFFu, (packed >> 16u) & 0xFFu);
}

uint MakePayload(uint visSlot, uint triIdx)
{
	return ((visSlot + 1u) << 6u) | (triIdx & 0x3Fu);
}

#endif
