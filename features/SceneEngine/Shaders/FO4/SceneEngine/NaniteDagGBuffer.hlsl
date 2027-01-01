// SPDX-License-Identifier: GPL-3.0-only
// Phase G3a: Pure D3D11 SM5.0 Distant Nanite Cluster DAG Unified PBR G-Buffer & Sun Shadow Shader.
// Unpacks 16-byte cluster-quantized SnanVertex + 8-bit TriIndices, samples 256x256 BC3_SRGB/BC5 Texture2DArrays
// with hardware WRAP tiling & full mip chain, computes cotangent-frame view normals, and writes exact FO4 4-MRT
// Unified PBR G-Buffer (Linear BaseColor, Sphere-Map View Normal, DielectricF0, Roughness/Metallic/AO/MaterialClass)
// + exact static camera Motion Vectors for TAA / DLSS-SR / DLSS-G.
//
// Compile defines:
//   Always: StandardShaderDefines() (FRAMEBUFFER_REGISTER=b4, ENABLE_LL), FO4_PBR_PREPASS=1, VANILLA_PBR=1
//   Variants: NANITE_GBUFFER_VS, NANITE_GBUFFER_PS (ALPHA_TEST=0/1), NANITE_SHADOW_VS, NANITE_SHADOW_PS,
//             NANITE_DEPTH_MERGE_VS, NANITE_DEPTH_SEED_PS, NANITE_DEPTH_SEED_COLOR_PS, NANITE_DEPTH_MERGE_PS,
//             NANITE_VIS_RESOLVE_PS

#ifndef ALPHA_TEST
#	define ALPHA_TEST 0
#endif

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
	uint CellPacked;
	float UniformScale;
	uint Flags;
};

static const uint kInvalidSlice = 0xFFFFu;
static const uint kMatAlphaTest = 1u << 1;
static const uint kMatFoliage = 1u << 2;
static const uint kMatHasNormalMap = 1u << 4;

cbuffer NaniteDrawCB : register(b0)
{
	uint BucketBase;
	uint3 DrawPad;
};

cbuffer NaniteCameraCB : register(b1)
{
	row_major float4x4 WorldToClip;
	row_major float4x4 WorldToClipRevZ;
	row_major float4x4 WorldToView;
	row_major float4x4 UnjitteredWorldToClip;
	row_major float4x4 PreviousWorldToClip;
	float4 EffectivePosAdjust;      // xyz = PosAdjust + WorldOffset
	float4 EffectivePrevPosAdjust;  // xyz = PreviousPosAdjust + WorldOffset
	float4 WorldOffsetAndFlags;     // xyz = WorldOffset, w = extraRtvCount
	float4 RenderDim;               // xy = renderW, renderH; zw = 1/renderW, 1/renderH
};

struct VS_OUTPUT
{
	float4 Position: SV_POSITION;
	float3 ViewNormal: TEXCOORD0;
	float4 CurrPosAndU: TEXCOORD1;
	float4 PrevPosAndV: TEXCOORD2;
	float2 StdClipZW: TEXCOORD3;
	float4 VertexColor: COLOR0;
	nointerpolation uint MaterialId: COLOR1;
};

struct SHADOW_VS_OUTPUT
{
	float4 Position: SV_POSITION;
	float2 UV: TEXCOORD0;
	nointerpolation uint MaterialId: COLOR0;
};

#if defined(NANITE_GBUFFER_VS) || defined(NANITE_SHADOW_VS) || defined(NANITE_VIS_RESOLVE_PS)

float3 UnpackOctNormal8(uint posZAndNormal)
{
	int ox_i = (int)(posZAndNormal << 8u) >> 24;
	int oy_i = (int)(posZAndNormal) >> 24;
	float2 oct = float2(ox_i, oy_i) * (1.0 / 127.0);
	float3 n = float3(oct.x, oct.y, 1.0 - abs(oct.x) - abs(oct.y));
	if (n.z < 0.0) {
		n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	}
	return normalize(n);
}

float3 UnpackLocalPosition(SnanCluster cl, SnanVertex v)
{
	float3 q = float3(
				   float(v.PosXY & 0xFFFFu),
				   float(v.PosXY >> 16u),
				   float(v.PosZAndNormal & 0xFFFFu)) *
	           (1.0 / 65535.0);
	return (cl.BoundSphere.xyz - cl.BoundSphere.w) + q * (2.0 * cl.BoundSphere.w);
}

SnanVertex LoadSnanVertex(Texture2D<uint4> vertsTex, uint idx)
{
	uint4 raw = vertsTex.Load(int3(int(idx & 4095u), int(idx >> 12u), 0));
	SnanVertex v;
	v.PosXY = raw.x;
	v.PosZAndNormal = raw.y;
	v.PackedUV = raw.z;
	v.ColorAndFlags = raw.w;
	return v;
}

uint LoadTriVertexIndex2D(Texture2D<uint4> triTex, uint firstTriByte, uint vertexId)
{
	uint byteAddr = firstTriByte + vertexId;
	uint wordIdx = byteAddr >> 2u;
	uint texIdx = wordIdx >> 2u;
	uint4 q = triTex.Load(int3(int(texIdx & 2047u), int(texIdx >> 11u), 0));
	uint lane = wordIdx & 3u;
	uint word = (lane == 0u) ? q.x : ((lane == 1u) ? q.y : ((lane == 2u) ? q.z : q.w));
	return (word >> ((byteAddr & 3u) * 8u)) & 0xFFu;
}

// Phase P5-C: White vertex color (0xFFFFFFFF) fast-path skips 3x pow(2.2) = 6 transcendentals per vertex.
float4 UnpackVertexColorLinear(uint colorAndFlags)
{
	if (colorAndFlags == 0xFFFFFFFFu)
		return float4(1.0, 1.0, 1.0, 1.0);
	float4 rawCol = float4(
						float(colorAndFlags & 0xFFu),
						float((colorAndFlags >> 8u) & 0xFFu),
						float((colorAndFlags >> 16u) & 0xFFu),
						float((colorAndFlags >> 24u) & 0xFFu)) *
	                (1.0 / 255.0);
	return float4(pow(max(rawCol.rgb, 0.0), 2.2), rawCol.a);
}

#endif

#if defined(NANITE_GBUFFER_VS) || defined(NANITE_SHADOW_VS)

StructuredBuffer<uint2> VisibleClusters : register(t0);
StructuredBuffer<SnanInstance> Instances : register(t1);
StructuredBuffer<SnanCluster> Clusters : register(t2);
Texture2D<uint4> Vertices : register(t3);
Texture2D<uint4> TriIndices : register(t4);

uint LoadLocalVertexIndex(uint firstTriByte, uint vertexId)
{
	return LoadTriVertexIndex2D(TriIndices, firstTriByte, vertexId);
}

#endif

#ifdef NANITE_GBUFFER_VS

VS_OUTPUT main(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID)
{
	VS_OUTPUT output = (VS_OUTPUT)0;
	uint2 pair = VisibleClusters[BucketBase + instanceId];
	uint ditherCode = pair.x >> 24u;
	SnanInstance inst = Instances[pair.x & 0x00FFFFFFu];
	SnanCluster cl = Clusters[pair.y];

	uint triCount = cl.TriCountMatFlags & 0xFFu;
	if (vertexId >= triCount * 3u) {
		output.Position = float4(0.0, 0.0, 0.0, 0.0);
		return output;
	}

	uint localIdx = LoadLocalVertexIndex(cl.FirstTriByte, vertexId);
	SnanVertex v = LoadSnanVertex(Vertices, cl.FirstVertex + localIdx);
	float3 localPos = UnpackLocalPosition(cl, v);
	float3 localNormal = UnpackOctNormal8(v.PosZAndNormal);

	// Far-origin precision: subtract EffectivePosAdjust BEFORE affine dot (matches ClusterGBuffer.hlsl).
	// Static Nanite instances satisfy prevWorldPos == currWorldPos + (EffectivePosAdjust - EffectivePrevPosAdjust).
	float3 currTrans = float3(
		inst.Row0.w - EffectivePosAdjust.x,
		inst.Row1.w - EffectivePosAdjust.y,
		inst.Row2.w - EffectivePosAdjust.z);
	float3 currWorldPos = float3(
		dot(inst.Row0.xyz, localPos) + currTrans.x,
		dot(inst.Row1.xyz, localPos) + currTrans.y,
		dot(inst.Row2.xyz, localPos) + currTrans.z);
	float3 prevWorldPos = currWorldPos + (EffectivePosAdjust.xyz - EffectivePrevPosAdjust.xyz);

	float4 stdClip = mul(WorldToClip, float4(currWorldPos, 1.0));
	output.Position = mul(WorldToClipRevZ, float4(currWorldPos, 1.0));
	output.StdClipZW = stdClip.zw;

	float3 worldNormal = normalize(float3(
		dot(inst.Row0.xyz, localNormal),
		dot(inst.Row1.xyz, localNormal),
		dot(inst.Row2.xyz, localNormal)));
	output.ViewNormal = normalize(mul((float3x3)WorldToView, worldNormal));

	float2 uv = float2(f16tof32(v.PackedUV), f16tof32(v.PackedUV >> 16u));
	output.CurrPosAndU = float4(currWorldPos, uv.x);
	output.PrevPosAndV = float4(prevWorldPos, uv.y);

	output.VertexColor = UnpackVertexColorLinear(v.ColorAndFlags);
	output.MaterialId = ((cl.TriCountMatFlags >> 16u) & 0xFFFFu) | (ditherCode << 16u);
	return output;
}

#elif defined(NANITE_SHADOW_VS)

SHADOW_VS_OUTPUT main(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID)
{
	SHADOW_VS_OUTPUT output = (SHADOW_VS_OUTPUT)0;
	uint2 pair = VisibleClusters[BucketBase + instanceId];
	SnanInstance inst = Instances[pair.x & 0x00FFFFFFu];
	SnanCluster cl = Clusters[pair.y];

	uint triCount = cl.TriCountMatFlags & 0xFFu;
	if (vertexId >= triCount * 3u) {
		output.Position = float4(0.0, 0.0, 0.0, 0.0);
		return output;
	}

	uint localIdx = LoadLocalVertexIndex(cl.FirstTriByte, vertexId);
	SnanVertex v = LoadSnanVertex(Vertices, cl.FirstVertex + localIdx);
	float3 localPos = UnpackLocalPosition(cl, v);

	// Transform to active world space (subtracting WorldOffset for child skyline worlds) then row-vector WorldToShadow.
	float3 activeWorldPos = float3(
		dot(inst.Row0.xyz, localPos) + (inst.Row0.w - WorldOffsetAndFlags.x),
		dot(inst.Row1.xyz, localPos) + (inst.Row1.w - WorldOffsetAndFlags.y),
		dot(inst.Row2.xyz, localPos) + (inst.Row2.w - WorldOffsetAndFlags.z));

	float4 uvz = mul(float4(activeWorldPos, 1.0), WorldToClip);  // WorldToClip holds row-vector WorldToShadow here
	output.Position = float4(uvz.x * 2.0 - 1.0, 1.0 - uvz.y * 2.0, max(uvz.z, 0.0), 1.0);
	output.UV = float2(f16tof32(v.PackedUV), f16tof32(v.PackedUV >> 16u));
	output.MaterialId = (cl.TriCountMatFlags >> 16u) & 0xFFFFu;
	return output;
}

#elif defined(NANITE_SHADOW_PS)

Texture2DArray<float4> AlbedoAtlas : register(t0);
StructuredBuffer<SnanMaterial> Materials : register(t2);
SamplerState LinearWrapSampler : register(s0);

void main(SHADOW_VS_OUTPUT input)
{
	SnanMaterial mat = Materials[input.MaterialId];
	uint albedoSlice = mat.SlicesPacked & 0xFFFFu;
	if (albedoSlice != kInvalidSlice) {
		float alpha = AlbedoAtlas.Sample(LinearWrapSampler, float3(input.UV, float(albedoSlice))).a;
		clip(alpha - mat.BaseColor.w);
	}
}

#elif defined(NANITE_DEPTH_MERGE_VS)

float4 main(uint vertexId : SV_VertexID) : SV_POSITION
{
	float2 uv = float2((vertexId << 1u) & 2u, vertexId & 2u);
	return float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
}

#elif defined(NANITE_DEPTH_SEED_PS)

Texture2D<float> SceneDepthTex : register(t0);

float main(float4 pos : SV_POSITION) : SV_Depth
{
	// Seed private D32_FLOAT Reverse-Z DSV from kMain (near-field 5x5 + 1st-person + .btr terrain) ONCE so
	// hardware Early-Z / Hi-Z rejects 100% of occluded distant clusters before any G-Buffer PS thread launches!
	float nearDepth = SceneDepthTex.Load(int3(int2(pos.xy), 0));
	if (nearDepth >= 0.999999)
		return 0.0;
	if (nearDepth <= 0.01)
		return 1.0;
	return saturate((1.0 - nearDepth) / 0.99);
}

#elif defined(NANITE_DEPTH_SEED_COLOR_PS)

Texture2D<float> SceneDepthTex : register(t0);

float main(float4 pos : SV_POSITION) : SV_Target0
{
	// Phase D3-A: Seeds shared R32_FLOAT NearRevZ color target from kMain so D3D12 Visibility Buffer
	// software rasterizer rejects 100% of near-field-occluded distant clusters with zero copy overhead.
	float nearDepth = SceneDepthTex.Load(int3(int2(pos.xy), 0));
	if (nearDepth >= 0.999999)
		return 0.0;
	if (nearDepth <= 0.01)
		return 1.0;
	return saturate((1.0 - nearDepth) / 0.99);
}

#elif defined(NANITE_DEPTH_MERGE_PS)

Texture2D<float> RevZTex : register(t0);

float main(float4 pos : SV_POSITION) : SV_Depth
{
	float revZ = RevZTex.Load(int3(int2(pos.xy), 0));
	if (revZ <= 0.0)
		discard;
	// Exact algebraic identity: z_std = 1.0 - z_rev; FO4 kMain world viewport maps [0.01..1.0] -> mainDepth = 1.0 - 0.99 * z_rev.
	// Clamp slightly below 1.0 (17 ULPs in D24_UNORM) so horizon buildings always pass DepthFunc=LESS against sky=1.0.
	return min(saturate(1.0 - 0.99 * revZ), 0.999999);
}

#elif defined(NANITE_VIS_RESOLVE_PS)

#	include "FO4/Foliage.hlsli"
#	include "FO4/PBR.hlsli"

Texture2DArray<float4> AlbedoAtlas : register(t0);
Texture2DArray<float4> NormalAtlas : register(t1);
StructuredBuffer<SnanMaterial> Materials : register(t2);
Texture2D<uint4> VisTex : register(t3);
Texture2D<uint4> SharedVisClustersTex : register(t4);
StructuredBuffer<SnanInstance> Instances : register(t5);
StructuredBuffer<SnanCluster> Clusters : register(t6);
Texture2D<uint4> Vertices : register(t7);
Texture2D<uint4> TriIndices : register(t8);
SamplerState AnisoWrapSampler : register(s0);

struct VIS_PS_OUTPUT
{
	float4 Albedo: SV_Target0;
	float2 NormalOct: SV_Target1;
	float4 Material: SV_Target2;
	float4 AuxA: SV_Target3;
	float4 SpecTint: SV_Target4;
	float2 MotionVec: SV_Target5;
	float4 ParallaxShadow: SV_Target6;
	float4 SssProfile: SV_Target7;
	float Depth: SV_Depth;
};

uint LoadLocalVertexIndexResolve(uint firstTriByte, uint vertexId)
{
	return LoadTriVertexIndex2D(TriIndices, firstTriByte, vertexId);
}

float3 PerturbViewNormalGrad(float3 nView, float3 dp1, float3 dp2, float2 duv1, float2 duv2, float3 nts)
{
	float3 dp2perp = cross(dp2, nView);
	float3 dp1perp = cross(nView, dp1);
	float3 T = dp2perp * duv1.x + dp1perp * duv2.x;
	float3 B = dp2perp * duv1.y + dp1perp * duv2.y;
	float invMax = rsqrt(max(dot(T, T), dot(B, B)) + 1e-8);
	float3 perturbed = T * (nts.x * invMax) + B * (nts.y * invMax) + nView * nts.z;
	float pLenSq = dot(perturbed, perturbed);
	return (pLenSq > 1e-12) ? (perturbed * rsqrt(pLenSq)) : nView;
}

// Phase D3-A: Single-pass Deferred Visibility Buffer Material & Depth Resolve.
// Shades ONLY the single winning distant Nanite triangle per pixel (zero 2x2 quad overdraw, zero occluded foliage shading)
// using projective-invariant homogeneous clip-space barycentrics + exact analytic SampleGrad + single-pass kMain SV_Depth!
VIS_PS_OUTPUT main(float4 pos : SV_POSITION)
{
	VIS_PS_OUTPUT output = (VIS_PS_OUTPUT)0;
	int2 px = int2(pos.xy);
	uint4 visPacked = VisTex.Load(int3(px.x >> 1, px.y, 0));
	uint2 vis = ((px.x & 1) == 0) ? visPacked.xy : visPacked.zw;
	uint payload = vis.y;
	if (payload == 0u)
		discard;

	float revZ = asfloat(vis.x);
	if (revZ <= 0.0)
		discard;

	uint visSlot = (payload >> 6u) - 1u;
	uint triIdx = payload & 0x3Fu;
	uint texIdx = visSlot >> 1u;
	uint4 packedPair = SharedVisClustersTex.Load(int3(int(texIdx & 1023u), int(texIdx >> 10u), 0));
	uint2 pair = ((visSlot & 1u) == 0u) ? packedPair.xy : packedPair.zw;

	SnanInstance inst = Instances[pair.x & 0x00FFFFFFu];
	SnanCluster cl = Clusters[pair.y];
	uint matId = (cl.TriCountMatFlags >> 16u) & 0xFFFFu;
	SnanMaterial mat = Materials[matId];

	float3 currTrans = float3(
		inst.Row0.w - EffectivePosAdjust.x,
		inst.Row1.w - EffectivePosAdjust.y,
		inst.Row2.w - EffectivePosAdjust.z);

	float3 wp[3];
	float4 cp[3];
	float3 vn[3];
	float2 uvs[3];
	uint vcolRaw[3];

	[unroll] for (uint k = 0u; k < 3u; ++k)
	{
		uint li = LoadLocalVertexIndexResolve(cl.FirstTriByte, triIdx * 3u + k);
		SnanVertex v = LoadSnanVertex(Vertices, cl.FirstVertex + li);
		float3 lp = UnpackLocalPosition(cl, v);
		float3 ln = UnpackOctNormal8(v.PosZAndNormal);

		wp[k] = float3(
			dot(inst.Row0.xyz, lp) + currTrans.x,
			dot(inst.Row1.xyz, lp) + currTrans.y,
			dot(inst.Row2.xyz, lp) + currTrans.z);
		cp[k] = mul(WorldToClipRevZ, float4(wp[k], 1.0));

		float3 wn = normalize(float3(
			dot(inst.Row0.xyz, ln),
			dot(inst.Row1.xyz, ln),
			dot(inst.Row2.xyz, ln)));
		vn[k] = normalize(mul((float3x3)WorldToView, wn));
		uvs[k] = float2(f16tof32(v.PackedUV), f16tof32(v.PackedUV >> 16u));
		vcolRaw[k] = v.ColorAndFlags;
	}

	// Pixel-shifted projective-invariant barycentrics (UE5 Nanite formulation):
	// Shifting clip coordinates to the pixel center BEFORE 2D cross products eliminates catastrophic FP32 cancellation
	// on thin distant sub-pixel slivers (power pylons, girders, twigs at w = 35,000..150,000).
	float2 ndc = float2((pos.x * RenderDim.z) * 2.0 - 1.0, 1.0 - (pos.y * RenderDim.w) * 2.0);
	float2 q0 = cp[0].xy - ndc * cp[0].w;
	float2 q1 = cp[1].xy - ndc * cp[1].w;
	float2 q2 = cp[2].xy - ndc * cp[2].w;
	float b0 = q1.x * q2.y - q1.y * q2.x;
	float b1 = q2.x * q0.y - q2.y * q0.x;
	float b2 = q0.x * q1.y - q0.y * q1.x;
	float s = b0 + b1 + b2;
	bool isFrontFace = (s > 0.0);

	float l0 = 1.0 / 3.0;
	float l1 = 1.0 / 3.0;
	float l2 = 1.0 / 3.0;
	float3 dlDx = float3(0.0, 0.0, 0.0);
	float3 dlDy = float3(0.0, 0.0, 0.0);
	if (abs(s) > 1e-12) {
		float invS = rcp(s);
		l0 = b0 * invS;
		l1 = b1 * invS;
		l2 = b2 * invS;

		// Exact cancellation-free analytic screen-space derivatives of perspective-correct barycentrics.
		float dNdcDx = 2.0 * RenderDim.z;
		float dNdcDy = -2.0 * RenderDim.w;
		float3 dbDx = float3(
						  cp[2].w * q1.y - cp[1].w * q2.y,
						  cp[0].w * q2.y - cp[2].w * q0.y,
						  cp[1].w * q0.y - cp[0].w * q1.y) *
		              dNdcDx;
		float3 dbDy = float3(
						  cp[1].w * q2.x - cp[2].w * q1.x,
						  cp[2].w * q0.x - cp[0].w * q2.x,
						  cp[0].w * q1.x - cp[1].w * q0.x) *
		              dNdcDy;
		float dsDx = dbDx.x + dbDx.y + dbDx.z;
		float dsDy = dbDy.x + dbDy.y + dbDy.z;
		dlDx = (dbDx - float3(l0, l1, l2) * dsDx) * invS;
		dlDy = (dbDy - float3(l0, l1, l2) * dsDy) * invS;
	}

	float2 uv = l0 * uvs[0] + l1 * uvs[1] + l2 * uvs[2];
	float2 duvDx = dlDx.x * uvs[0] + dlDx.y * uvs[1] + dlDx.z * uvs[2];
	float2 duvDy = dlDy.x * uvs[0] + dlDy.y * uvs[1] + dlDy.z * uvs[2];
	float mipScale = exp2(SharedData::MipBias);
	float2 gradX = duvDx * mipScale;
	float2 gradY = duvDy * mipScale;

	float3 currWorldPos = l0 * wp[0] + l1 * wp[1] + l2 * wp[2];
	float3 prevWorldPos = currWorldPos + (EffectivePosAdjust.xyz - EffectivePrevPosAdjust.xyz);
	float4 vertexColor = float4(1.0, 1.0, 1.0, 1.0);
	[branch] if ((vcolRaw[0] & vcolRaw[1] & vcolRaw[2]) != 0xFFFFFFFFu)
	{
		vertexColor = l0 * UnpackVertexColorLinear(vcolRaw[0]) +
		              l1 * UnpackVertexColorLinear(vcolRaw[1]) +
		              l2 * UnpackVertexColorLinear(vcolRaw[2]);
	}

	uint albedoSlice = mat.SlicesPacked & 0xFFFFu;
	uint normalSlice = (mat.SlicesPacked >> 16u) & 0xFFFFu;
	uint matFlags = mat.FlagsAndPad & 0xFFFFu;
	bool isFoliage = (matFlags & kMatFoliage) != 0u;

	float4 albedoSample = float4(mat.BaseColor.rgb, 1.0);
	[branch] if (albedoSlice != kInvalidSlice)
	{
		albedoSample = AlbedoAtlas.SampleGrad(AnisoWrapSampler, float3(uv, float(albedoSlice)), gradX, gradY);
	}
	// Phase FL1-3: Decouple distant foliage Canopy VertexAO (mirrors DFPrepass.hlsl:1296) to prevent AO^2 double darkening!
	float vcMax = max(max(vertexColor.r, vertexColor.g), vertexColor.b);
	if (isFoliage) {
		albedoSample.rgb *= vertexColor.rgb / max(vcMax, 0.05);
	} else {
		albedoSample.rgb *= vertexColor.rgb;
	}

	float3 nViewRaw = l0 * vn[0] + l1 * vn[1] + l2 * vn[2];
	float nViewLenSq = dot(nViewRaw, nViewRaw);
	float3 nView = (nViewLenSq > 1e-12) ? (nViewRaw * rsqrt(nViewLenSq)) : float3(0.0, 0.0, -1.0);
	if (!isFrontFace)
		nView = -nView;

	float stdClipW = mul(WorldToClip, float4(currWorldPos, 1.0)).w;
	[branch] if (!isFoliage && normalSlice != kInvalidSlice && (matFlags & kMatHasNormalMap) != 0u && stdClipW < 42000.0)
	{
		float2 nxy = NormalAtlas.SampleGrad(AnisoWrapSampler, float3(uv, float(normalSlice)), gradX, gradY).xy * 2.0 - 1.0;
		float nz = sqrt(1.0 - saturate(dot(nxy, nxy)));
		float3 dWorldDx = dlDx.x * wp[0] + dlDx.y * wp[1] + dlDx.z * wp[2];
		float3 dWorldDy = dlDy.x * wp[0] + dlDy.y * wp[1] + dlDy.z * wp[2];
		float3 dViewDx = mul((float3x3)WorldToView, dWorldDx);
		float3 dViewDy = mul((float3x3)WorldToView, dWorldDy);
		nView = PerturbViewNormalGrad(nView, dViewDx, dViewDy, duvDx, duvDy, float3(nxy, nz));
	}

	// Exact FO4 Sphere-Map view normal packing (DFPrepass.hlsl / ClusterGBuffer.hlsl:545).
	float3 nHemisphere = nView;
	if (nHemisphere.z > 0.0) {
		float xyLenSq = dot(nHemisphere.xy, nHemisphere.xy);
		nHemisphere.xy = (xyLenSq > 1e-8) ? (nHemisphere.xy * rsqrt(xyLenSq)) : float2(1.0, 0.0);
		nHemisphere.z = 0.0;
	}
	float octZ = sqrt(max(nHemisphere.z * -8.0 + 8.0, 1e-4));
	output.NormalOct = nHemisphere.xy / octZ.xx + 0.5;

	float roughness = clamp(mat.Roughness, 0.08, 0.98);
	float metallic = saturate(mat.Metallic);
	float ao = saturate(mat.AO);

	[branch] if (isFoliage)
	{
		// Phase FL1b/FL2: Unified single-model FO4Foliage leaf translucency & world-space autumn tinting
		// (matches near-field DFPrepass.hlsl:1932-1949 pixel-for-pixel across the 5x5 cell border).
		float foliageLeafMask = max(saturate(mat.FoliageSubsurface), 0.50);
		if (FO4Foliage::IsActive()) {
			foliageLeafMask = FO4Foliage::VanillaFallbackLeafMask(albedoSample.rgb, 1.0, saturate(mat.FoliageSubsurface) * 100.0);
			const float3 absPosWS = currWorldPos + (EffectivePosAdjust.xyz - WorldOffsetAndFlags.xyz);
			albedoSample.rgb = FO4Foliage::ApplyWorldAutumnTint(albedoSample.rgb, absPosWS, foliageLeafMask);
		}
		float foliageRough = max(roughness, 0.70);
		output.Albedo = float4(albedoSample.rgb, foliageLeafMask);
		output.Material = float4(0.0, 0.0, 0.0, 0.0);
		output.AuxA = float4(saturate(1.0 - foliageRough), 0.14, 0.0, FO4Foliage::kMaterialClassFoliage);
	}
	else if (FO4PBR::UseUnifiedAtPixel(pos.xy))
	{
		output.Albedo = float4(albedoSample.rgb, 0.0);
		output.Material = float4(FO4PBR::EncodeDielectricF0(0.04), 0.0, 0.0, 0.0);
		output.AuxA = float4(roughness, metallic, ao, 240.0 / 255.0);
	}
	else
	{
		float gloss = saturate(1.0 - roughness);
		output.Albedo = float4(albedoSample.rgb, 0.0);
		output.Material = float4(0.0, 0.0, 0.0, 0.0);
		output.AuxA = float4(gloss, 0.15, 0.0, 1.0);
	}

	float vAoStore = 1.0 - vcMax;
	output.SpecTint = float4(0.0, 0.0, 0.0, saturate(vAoStore));

	// Exact static camera Motion Vectors for TAA / DLSS-SR / DLSS-G.
	float4 currClip = mul(UnjitteredWorldToClip, float4(currWorldPos, 1.0));
	float4 prevClip = mul(PreviousWorldToClip, float4(prevWorldPos, 1.0));
	float2 currNDC = currClip.xy / currClip.w;
	float2 prevNDC = prevClip.xy / prevClip.w;
	output.MotionVec = (currNDC - prevNDC) * float2(-0.5, 0.5);

	output.ParallaxShadow = float4(1.0, 0.0, 0.0, 1.0);
	output.SssProfile = float4(0.0, 0.0, 0.0, 1.0);
	output.Depth = min(saturate(1.0 - 0.99 * revZ), 0.999999);
	return output;
}

#else  // NANITE_GBUFFER_PS

#	include "FO4/Foliage.hlsli"
#	include "FO4/PBR.hlsli"

Texture2DArray<float4> AlbedoAtlas : register(t0);
Texture2DArray<float4> NormalAtlas : register(t1);
StructuredBuffer<SnanMaterial> Materials : register(t2);
SamplerState AnisoWrapSampler : register(s0);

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

// Cotangent-frame tangent-space normal perturbation in view space (Mikkelsen/Schuler derivative TBN).
float3 PerturbViewNormalGrad(float3 nView, float3 dp1, float3 dp2, float2 duv1, float2 duv2, float3 nts)
{
	float3 dp2perp = cross(dp2, nView);
	float3 dp1perp = cross(nView, dp1);
	float3 T = dp2perp * duv1.x + dp1perp * duv2.x;
	float3 B = dp2perp * duv1.y + dp1perp * duv2.y;
	float invMax = rsqrt(max(dot(T, T), dot(B, B)) + 1e-8);
	float3 perturbed = T * (nts.x * invMax) + B * (nts.y * invMax) + nView * nts.z;
	float pLenSq = dot(perturbed, perturbed);
	return (pLenSq > 1e-12) ? (perturbed * rsqrt(pLenSq)) : nView;
}

// revZDSV is pre-seeded from kMain (near-field + 1st-person + .btr terrain) -> full hardware Early-Z / Hi-Z rejection!
#	if !ALPHA_TEST
[earlydepthstencil]
#	endif
	PS_OUTPUT main(VS_OUTPUT input, uint isFrontFace : SV_IsFrontFace) {
		PS_OUTPUT output = (PS_OUTPUT)0;
		float2 uv = float2(input.CurrPosAndU.w, input.PrevPosAndV.w);
		float2 duvDx = ddx(uv);
		float2 duvDy = ddy(uv);
		float mipScale = exp2(SharedData::MipBias);
		float2 gradX = duvDx * mipScale;
		float2 gradY = duvDy * mipScale;
		float3 viewPos = mul((float3x3)WorldToView, input.CurrPosAndU.xyz);
		float3 dViewDx = ddx(viewPos);
		float3 dViewDy = ddy(viewPos);

		uint matId = input.MaterialId & 0xFFFFu;
		uint ditherCode = (input.MaterialId >> 16u) & 0xFFu;
#	if ALPHA_TEST
		if (ditherCode != 0u) {
			float ignLod = frac(52.9829189 * frac(dot(floor(input.Position.xy), float2(0.06711056, 0.00583715))));
			float fadeT = float(ditherCode & 0x7Fu) * (1.0 / 128.0);
			bool isCoarse = (ditherCode & 0x80u) != 0u;
			if (isCoarse ? (ignLod < fadeT) : (ignLod >= fadeT))
				discard;
		}
#	endif
		SnanMaterial mat = Materials[matId];
		uint albedoSlice = mat.SlicesPacked & 0xFFFFu;
		uint normalSlice = (mat.SlicesPacked >> 16u) & 0xFFFFu;
		uint matFlags = mat.FlagsAndPad & 0xFFFFu;

		// AlbedoAtlas uses DXGI_FORMAT_BC3_UNORM_SRGB -> hardware sRGB-to-linear decode; BaseColor.rgb is already linear.
		bool isFoliage = (matFlags & kMatFoliage) != 0u;
		float4 albedoSample = float4(mat.BaseColor.rgb, 1.0);
		[branch] if (albedoSlice != kInvalidSlice)
		{
			albedoSample = AlbedoAtlas.SampleGrad(AnisoWrapSampler, float3(uv, float(albedoSlice)), gradX, gradY);
		}
		float vcMax = max(max(input.VertexColor.r, input.VertexColor.g), input.VertexColor.b);
		if (isFoliage) {
			albedoSample.rgb *= input.VertexColor.rgb / max(vcMax, 0.05);
		} else {
			albedoSample.rgb *= input.VertexColor.rgb;
		}

#	if ALPHA_TEST
		if ((matFlags & kMatAlphaTest) != 0u) {
			if (isFoliage) {
				// Phase FL1b: Match Near LOD0 alpha thickness 1:1 (gentle anti-erosion <= 0.04 + decorrelated 1-px IGN edge dither).
				float alphaFw = max(fwidth(albedoSample.a), 1e-4);
				float effAlphaRef = max(mat.BaseColor.w - min(alphaFw * 0.08, 0.04), 0.12);
				float alphaIgn = frac(52.9829189 * frac(dot(floor(input.Position.xy) + float2(7.0, 13.0), float2(0.06711056, 0.00583715))));
				float alphaDither = (alphaIgn - 0.5) * min(alphaFw * 0.45, 0.08);
				clip(albedoSample.a - effAlphaRef + alphaDither);
			} else {
				// Architectural cutout decals/windows (e.g. WindowFrameDecal01 ref=10, glass alpha=82/255): exact BGSM alphaTestRef.
				clip(albedoSample.a - mat.BaseColor.w);
			}
		}
#	endif

		float nViewLenSq = dot(input.ViewNormal, input.ViewNormal);
		float3 nView = (nViewLenSq > 1e-12) ? (input.ViewNormal * rsqrt(nViewLenSq)) : float3(0.0, 0.0, -1.0);
		if (isFrontFace == 0u)
			nView = -nView;

		// Phase G7-2: Distant (>200 m) foliage leaf cards are 2-6 px wide; skipping derivative cotangent TBN
		// on distant foliage & capping opaque normal maps at 600 m (42000 u) eliminates sub-pixel normal aliasing and ALU stalls.
		[branch] if (!isFoliage && normalSlice != kInvalidSlice && (matFlags & kMatHasNormalMap) != 0u && input.StdClipZW.y < 42000.0)
		{
			float2 nxy = NormalAtlas.SampleGrad(AnisoWrapSampler, float3(uv, float(normalSlice)), gradX, gradY).xy * 2.0 - 1.0;
			float nz = sqrt(1.0 - saturate(dot(nxy, nxy)));
			nView = PerturbViewNormalGrad(nView, dViewDx, dViewDy, duvDx, duvDy, float3(nxy, nz));
		}

		// Exact FO4 Sphere-Map view normal packing (DFPrepass.hlsl / ClusterGBuffer.hlsl:545).
		float3 nHemisphere = nView;
		if (nHemisphere.z > 0.0) {
			float xyLenSq = dot(nHemisphere.xy, nHemisphere.xy);
			nHemisphere.xy = (xyLenSq > 1e-8) ? (nHemisphere.xy * rsqrt(xyLenSq)) : float2(1.0, 0.0);
			nHemisphere.z = 0.0;
		}
		float octZ = sqrt(max(nHemisphere.z * -8.0 + 8.0, 1e-4));
		output.NormalOct = nHemisphere.xy / octZ.xx + 0.5;

		float roughness = clamp(mat.Roughness, 0.08, 0.98);
		float metallic = saturate(mat.Metallic);
		float ao = saturate(mat.AO);

		[branch] if (isFoliage)
		{
			// Phase FL1b/FL2: Unified single-model FO4Foliage leaf translucency & world-space autumn tinting.
			float foliageLeafMask = max(saturate(mat.FoliageSubsurface), 0.50);
			if (FO4Foliage::IsActive()) {
				foliageLeafMask = FO4Foliage::VanillaFallbackLeafMask(albedoSample.rgb, 1.0, saturate(mat.FoliageSubsurface) * 100.0);
				const float3 absPosWS = input.CurrPosAndU.xyz + (EffectivePosAdjust.xyz - WorldOffsetAndFlags.xyz);
				albedoSample.rgb = FO4Foliage::ApplyWorldAutumnTint(albedoSample.rgb, absPosWS, foliageLeafMask);
			}
			float foliageRough = max(roughness, 0.70);
			output.Albedo = float4(albedoSample.rgb, foliageLeafMask);
			output.Material = float4(0.0, 0.0, 0.0, 0.0);
			output.AuxA = float4(saturate(1.0 - foliageRough), 0.14, 0.0, FO4Foliage::kMaterialClassFoliage);
		}
		else if (FO4PBR::UseUnifiedAtPixel(input.Position.xy))
		{
			output.Albedo = float4(albedoSample.rgb, 0.0);
			output.Material = float4(FO4PBR::EncodeDielectricF0(0.04), 0.0, 0.0, 0.0);
			output.AuxA = float4(roughness, metallic, ao, 240.0 / 255.0);
		}
		else
		{
			float gloss = saturate(1.0 - roughness);
			output.Albedo = float4(albedoSample.rgb, 0.0);
			output.Material = float4(0.0, 0.0, 0.0, 0.0);
			output.AuxA = float4(gloss, 0.15, 0.0, 1.0);
		}

		// Emissive + VertexAO store (1.0 - vertexAO in MRT4.w for SSGI/Skylighting).
		float vAoStore = 1.0 - vcMax;
		output.SpecTint = float4(0.0, 0.0, 0.0, saturate(vAoStore));

		// Exact static camera Motion Vectors for TAA / DLSS-SR / DLSS-G.
		float4 currClip = mul(UnjitteredWorldToClip, float4(input.CurrPosAndU.xyz, 1.0));
		float4 prevClip = mul(PreviousWorldToClip, float4(input.PrevPosAndV.xyz, 1.0));
		float2 currNDC = currClip.xy / currClip.w;
		float2 prevNDC = prevClip.xy / prevClip.w;
		output.MotionVec = (currNDC - prevNDC) * float2(-0.5, 0.5);

		output.ParallaxShadow = float4(1.0, 0.0, 0.0, 1.0);
		output.SssProfile = float4(0.0, 0.0, 0.0, 1.0);
		return output;
	}

#endif
