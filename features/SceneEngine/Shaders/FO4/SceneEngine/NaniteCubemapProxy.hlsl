// SPDX-License-Identifier: GPL-3.0-only
// Phase G3b: 128x128x6 Coarse Distant .snan Reflection Cubemap Proxy for DynamicCubemaps.
// Rasterizes coarse .snan landmarks/skyscrapers into a 6-face proxy cubemap in FO4 linear lighting units
// (no extra 1/PI on DirLightColor, -normalWS for SkyIBL, atmospheric aerial fog blend) and merges strictly
// into DynamicCubemaps's out-of-frustum texels (CapturePosition.w < 0.5) so water & glass reflect 360-degree
// distant skylines immediately on frame 1 even behind the camera.
//
// Compile defines:
//   Always: StandardShaderDefines() (FRAMEBUFFER_REGISTER=b4, ENABLE_LL)
//   Variants: NANITE_CUBEMAP_VS, NANITE_CUBEMAP_PS (ALPHA_TEST=0/1), CS_MERGE_CUBEMAP_PROXY

#ifndef ALPHA_TEST
#	define ALPHA_TEST 0
#endif

#if defined(NANITE_CUBEMAP_VS) || defined(NANITE_CUBEMAP_PS)

struct SnanCluster
{
	float4 BoundSphere;
	uint PackedCone;
	uint FirstVertex;
	uint FirstTriByte;
	uint TriCountMatFlags;
};

struct SnanVertex
{
	uint PosXY;
	uint PosZAndNormal;
	uint PackedUV;
	uint ColorAndFlags;
};

struct SnanMaterial
{
	float4 BaseColor;  // xyz = linear fallback albedo, w = alphaTestRef
	float Roughness;
	float Metallic;
	float AO;
	float FoliageSubsurface;
	uint SlicesPacked;
	uint FlagsAndPad;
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
static const uint kMatFoliage = 1u << 2;

cbuffer CubemapDrawCB : register(b0)
{
	uint BucketBase;
	uint3 DrawPad;
};

cbuffer CubemapFaceCB : register(b1)
{
	row_major float4x4 FaceViewProjRevZ;  // maps eye-relative world pos -> 90-deg face clip (reverse-Z)
	float4 EffectiveEyeWorld;             // xyz = eyeAbsWorld + worldOffset, w = minDistUnits
	float4 FogColorAndSigma;              // rgb = linear horizon fog color, w = sigma per km
	float4 AmbientUpAndFlags;             // rgb = sky upper ambient fallback, w = asfloat(flags)
	float4 AmbientDownAndPad;             // rgb = ground bounce ambient fallback, w = 0
};

struct CM_VS_OUTPUT
{
	float4 Position: SV_POSITION;
	float3 WorldNormal: TEXCOORD0;
	float3 RelPosAndDist: TEXCOORD1;  // xyz = eye-relative world pos
	float2 UV: TEXCOORD2;
	float3 VertexColor: COLOR0;
	nointerpolation uint MaterialId: COLOR1;
};

#	ifdef NANITE_CUBEMAP_VS

StructuredBuffer<uint2> VisibleClusters : register(t0);
StructuredBuffer<SnanInstance> Instances : register(t1);
StructuredBuffer<SnanCluster> Clusters : register(t2);
Texture2D<uint4> Vertices : register(t3);
Texture2D<uint4> TriIndices : register(t4);

float3 UnpackOctNormal8(uint a_posZAndNormal)
{
	int ox_i = (int)(a_posZAndNormal << 8u) >> 24;
	int oy_i = (int)(a_posZAndNormal) >> 24;
	float2 oct = float2(ox_i, oy_i) * (1.0 / 127.0);
	float3 n = float3(oct.x, oct.y, 1.0 - abs(oct.x) - abs(oct.y));
	if (n.z < 0.0) {
		n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	}
	return normalize(n);
}

float3 UnpackLocalPosition(SnanCluster a_cl, SnanVertex a_v)
{
	float3 q = float3(
				   float(a_v.PosXY & 0xFFFFu),
				   float(a_v.PosXY >> 16u),
				   float(a_v.PosZAndNormal & 0xFFFFu)) *
	           (1.0 / 65535.0);
	return (a_cl.BoundSphere.xyz - a_cl.BoundSphere.w) + q * (2.0 * a_cl.BoundSphere.w);
}

SnanVertex LoadSnanVertex(uint a_idx)
{
	uint4 raw = Vertices.Load(int3(int(a_idx & 4095u), int(a_idx >> 12u), 0));
	SnanVertex v;
	v.PosXY = raw.x;
	v.PosZAndNormal = raw.y;
	v.PackedUV = raw.z;
	v.ColorAndFlags = raw.w;
	return v;
}

uint LoadLocalVertexIndex(uint a_firstTriByte, uint a_vertexId)
{
	uint byteAddr = a_firstTriByte + a_vertexId;
	uint wordIdx = byteAddr >> 2u;
	uint texIdx = wordIdx >> 2u;
	uint4 q = TriIndices.Load(int3(int(texIdx & 2047u), int(texIdx >> 11u), 0));
	uint lane = wordIdx & 3u;
	uint word = (lane == 0u) ? q.x : ((lane == 1u) ? q.y : ((lane == 2u) ? q.z : q.w));
	return (word >> ((byteAddr & 3u) * 8u)) & 0xFFu;
}

CM_VS_OUTPUT main(uint a_vertexId : SV_VertexID, uint a_instanceId : SV_InstanceID)
{
	CM_VS_OUTPUT output = (CM_VS_OUTPUT)0;
	uint2 pair = VisibleClusters[BucketBase + a_instanceId];
	SnanInstance inst = Instances[pair.x & 0x00FFFFFFu];
	SnanCluster cl = Clusters[pair.y];

	uint triCount = cl.TriCountMatFlags & 0xFFu;
	if (a_vertexId >= triCount * 3u) {
		output.Position = float4(0.0, 0.0, 0.0, 0.0);
		return output;
	}

	uint localIdx = LoadLocalVertexIndex(cl.FirstTriByte, a_vertexId);
	SnanVertex v = LoadSnanVertex(cl.FirstVertex + localIdx);
	float3 localPos = UnpackLocalPosition(cl, v);
	float3 localNormal = UnpackOctNormal8(v.PosZAndNormal);

	float3 relTrans = float3(
		inst.Row0.w - EffectiveEyeWorld.x,
		inst.Row1.w - EffectiveEyeWorld.y,
		inst.Row2.w - EffectiveEyeWorld.z);
	float3 relPos = float3(
		dot(inst.Row0.xyz, localPos) + relTrans.x,
		dot(inst.Row1.xyz, localPos) + relTrans.y,
		dot(inst.Row2.xyz, localPos) + relTrans.z);

	output.Position = mul(FaceViewProjRevZ, float4(relPos, 1.0));
	output.WorldNormal = normalize(float3(
		dot(inst.Row0.xyz, localNormal),
		dot(inst.Row1.xyz, localNormal),
		dot(inst.Row2.xyz, localNormal)));
	output.RelPosAndDist = relPos;
	output.UV = float2(f16tof32(v.PackedUV), f16tof32(v.PackedUV >> 16u));

	float3 rawRgb = float3(
						float(v.ColorAndFlags & 0xFFu),
						float((v.ColorAndFlags >> 8u) & 0xFFu),
						float((v.ColorAndFlags >> 16u) & 0xFFu)) *
	                (1.0 / 255.0);
	output.VertexColor = pow(max(rawRgb, 0.0), 2.2);
	output.MaterialId = (cl.TriCountMatFlags >> 16u) & 0xFFFFu;
	return output;
}

#	elif defined(NANITE_CUBEMAP_PS)

#		include "Common/SharedData.hlsli"
#		include "FO4/FO4ShaderData.hlsli"

Texture2DArray<float4> AlbedoAtlas : register(t0);
StructuredBuffer<SnanMaterial> Materials : register(t1);
SamplerState LinearWrapSampler : register(s0);

float4 main(CM_VS_OUTPUT input, uint isFrontFace : SV_IsFrontFace) : SV_TARGET0
{
	SnanMaterial mat = Materials[input.MaterialId];
	uint albedoSlice = mat.SlicesPacked & 0xFFFFu;
	uint matFlags = mat.FlagsAndPad & 0xFFFFu;

	float4 albedoSample = float4(mat.BaseColor.rgb, 1.0);
	[branch] if (albedoSlice != kInvalidSlice)
	{
		albedoSample = AlbedoAtlas.SampleLevel(LinearWrapSampler, float3(input.UV, float(albedoSlice)), 2.0);
	}
	albedoSample.rgb *= input.VertexColor;

#		if ALPHA_TEST
	clip(albedoSample.a - mat.BaseColor.w);
#		endif

	float distUnits = length(input.RelPosAndDist);
	if (distUnits < EffectiveEyeWorld.w)
		discard;

	float3 nWS = normalize(input.WorldNormal);
	if (isFrontFace == 0u)
		nWS = -nWS;

	bool isFoliage = (matFlags & kMatFoliage) != 0u;
	float3 sunDir = normalize(SharedData::DirLightDirection.xyz);
	// FO4 DirLightColor is already linear with 1/PI baked in (fo4-skyrim-shared-pitfalls #2: NO extra /PI!).
	float3 sunCol = max(SharedData::DirLightColor.rgb, 0.0);
	float ndl = isFoliage ? (saturate(dot(nWS, sunDir)) + 0.30 * saturate(-dot(nWS, sunDir))) : saturate(dot(nWS, sunDir));

	// Hemisphere sky + ground bounce ambient in FO4 linear units.
	float3 ambient = FO4SharedData::GetAmbientLinear(nWS);
	float ambLum = dot(ambient, float3(0.2126, 0.7152, 0.0722));
	if (ambLum < 1e-4) {
		ambient = lerp(AmbientDownAndPad.rgb, AmbientUpAndFlags.rgb, nWS.z * 0.5 + 0.5);
	}

	float3 diffuseAlbedo = albedoSample.rgb * (1.0 - saturate(mat.Metallic) * 0.75) * saturate(mat.AO);
	float3 radiance = diffuseAlbedo * (sunCol * ndl + ambient);

	// Distance aerial haze blend matching physical atmospheric scattering.
	float distKm = distUnits * (1.0 / 70000.0);
	float fogTrans = exp(-distKm * max(FogColorAndSigma.w, 0.0));
	radiance = lerp(FogColorAndSigma.rgb, radiance, saturate(fogTrans));

	// Alpha stores eye-relative distance in km * 70 (matching PrepareCaptureCS.hlsl: position * 0.001 FO4 units).
	return float4(clamp(radiance, 0.0, 65504.0), distUnits * 0.001);
}

#	endif

#elif defined(CS_MERGE_CUBEMAP_PROXY)

#	include "DynamicCubemaps/CubemapCommon.hlsli"

Texture2DArray<float4> ProxyCube : register(t0);
RWTexture2DArray<float4> CapturePosition : register(u0);
RWTexture2DArray<float4> CaptureColor : register(u1);

[numthreads(8, 8, 1)] void CS_MergeCubemapProxy(uint3 a_texel : SV_DispatchThreadID) {
	uint width, height, faces;
	CapturePosition.GetDimensions(width, height, faces);
	if (a_texel.x >= width || a_texel.y >= height || a_texel.z >= faces)
		return;

	// Never overwrite live in-frustum screen capture (geometry w=1 or real sky w=2).
	if (CapturePosition[a_texel].w > 0.5)
		return;

	float4 proxy = ProxyCube.Load(int4(a_texel, 0));
	if (proxy.a <= 1e-4 || !all(isfinite(proxy)))
		return;

	float3 dirWS = GetCubemapSamplingVector(a_texel, float2(width, height));
	CapturePosition[a_texel] = float4(dirWS * proxy.a, 1.0);
	CaptureColor[a_texel] = float4(clamp(proxy.rgb, 0.0, 65504.0), 0.0);
}

#endif
