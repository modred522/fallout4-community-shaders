// SPDX-License-Identifier: GPL-3.0-only
// Phase 2: Upscaling-safe 1/4-res jittered G-Buffer Albedo & Emissive injector into 6-face Surface Cache.
// Injects strictly along matching world-normal faces (never opposite faces) so thin walls never bleed color across sides.

#include "Common/FrameBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/SharedData.hlsli"
#include "FO4/GlobalIllumination/GIVoxelCommon.hlsli"
#include "FO4/PBR.hlsli"
#include "FO4/SphereMapNormal.hlsli"

cbuffer SurfaceInjectCB : register(b0)
{
	int4 CascadeBrickOrigin[4];
	float4 CascadeVoxelSize;
	uint4 RenderDimsAndJitter;  // xy = active render dims, zw = 4x4 sub-tile jitter offset (0..3)
};

Texture2D<float> CanonicalDepth : register(t0);
Texture2D<float4> GBufferAlbedo : register(t1);
Texture2D<float4> GBufferNormal : register(t2);
Texture2D<float4> GBufferEmissive : register(t3);
Texture3D<uint> OccupancyMip0 : register(t4);
Texture2D<float4> GBufferMaterial : register(t5);

RWTexture3D<unorm float4> SurfaceAlbedo : register(u0);
RWTexture3D<float3> SurfaceEmissive : register(u1);

void BlendAlbedoFace(int3 a_worldSurf, uint a_cascade, uint a_face, float3 a_albedoLin, float a_weightScale)
{
	uint3 phys = GiWorldSurfToPhys(a_worldSurf, a_cascade, a_face);
	float4 prev = SurfaceAlbedo[phys];
	float conf = prev.a;
	float blend = clamp(1.0 / (conf * 14.0 + 1.0), 0.06, 0.50) * a_weightScale;
	float3 prevLin = GiDecodeAlbedo(prev.rgb);
	float3 merged = (conf > 1e-3) ? lerp(prevLin, a_albedoLin, blend) : a_albedoLin;
	float newConf = min(conf + 0.125 * a_weightScale, 1.0);
	SurfaceAlbedo[phys] = float4(GiEncodeAlbedo(merged), newConf);
}

[numthreads(8, 8, 1)] void CS_InjectSurfaceGBuffer(uint3 a_id : SV_DispatchThreadID) {
	uint2 pixel = a_id.xy * 4u + RenderDimsAndJitter.zw;
	if (any(pixel >= RenderDimsAndJitter.xy))
		return;

	float depth = CanonicalDepth.Load(int3(pixel, 0));
	// Skip sky and first-person near-clip weapon/hands (depth <= 0.01 in FO4).
	if (depth <= 0.01 || depth >= 0.999999)
		return;

	// Upscaling Custom safe UV reconstruction (matches PhysicalSunShadowCS.hlsl:77).
	float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition((float2(pixel) + 0.5) * SharedData::BufferDim.zw);
	float2 ndc = uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
	float4 viewH = mul(FrameBuffer::CameraProjInverse, float4(ndc, depth, 1.0));
	float3 viewPos = viewH.xyz / viewH.w;
	float3 worldRel = mul(FrameBuffer::CameraViewInverse, float4(viewPos, 1.0)).xyz;
	float3 worldAbs = worldRel + FrameBuffer::CameraPosAdjust.xyz;

	// Decode FO4 native sphere-map view-space normal (matches SSRCommon.hlsli:88-94 & DFComposite.hlsl:618).
	float2 encN = FO4GBuffer::UnpackSphereMapXY(GBufferNormal.Load(int3(pixel, 0)).xy);
	float encDot = dot(encN, encN);
	float3 normalVS = normalize(float3(encN * sqrt(max(1.0 - encDot * 0.25, 0.0)), -(1.0 - encDot * 0.5)));
	float3 normalWS = FrameBuffer::ViewToWorld(normalVS, false);
	float nLenSq = dot(normalWS, normalWS);
	if (nLenSq < 1e-4)
		return;
	normalWS *= rsqrt(nLenSq);

	// FO4 G-Buffer albedo is already linear RGB (SharedData.cpp:175, ScreenSpaceGIConsumer.hlsli:45).
	float3 albedoLin = GBufferAlbedo.Load(int3(pixel, 0)).rgb;
	if (any(isnan(albedoLin)) || any(isinf(albedoLin)))
		return;
	albedoLin = clamp(albedoLin, 0.01, 0.95);
	// Unified PBR energy conservation: conductors (Metallic -> 1) have zero diffuse albedo in DDGI bounce.
	float4 matSample = GBufferMaterial.Load(int3(pixel, 0));
	if (FO4PBR::IsPBRMaterial(matSample.w))
		albedoLin *= (1.0 - saturate(matSample.y));

	float3 emissiveLin = PreExposure::Decode(GBufferEmissive.Load(int3(pixel, 0)).rgb);
	if (any(isnan(emissiveLin)) || any(isinf(emissiveLin)))
		emissiveLin = 0.0;
	emissiveLin = clamp(emissiveLin, 0.0, 32.0);

	float voxSizes[4] = { CascadeVoxelSize.x, CascadeVoxelSize.y, CascadeVoxelSize.z, CascadeVoxelSize.w };
	uint domFace = GiNormalToDominantFace(normalWS);

	[unroll] for (uint c = 0u; c < 4u; ++c)
	{
		float surfSize = voxSizes[c] * 2.0;
		int3 minSurf = CascadeBrickOrigin[c].xyz << 1;
		int3 maxSurf = minSurf + int3(64, 64, 64);

		// Primary surface cell matches GIVoxelPS quantization directly; also cover the +0.35 voxel outward
		// boundary cell when a flat surface (e.g. road/wall) sits right on a 2-voxel surface cell seam.
		// Only matching-sign faces are written (never opposite faces), preserving thin-wall isolation.
		int3 surf0 = int3(floor(worldAbs / surfSize));
		int3 surf1 = int3(floor((worldAbs + normalWS * (0.35 * voxSizes[c])) / surfSize));
		int3 candidates[2] = { surf0, surf1 };
		float candScale[2] = { 1.0, 0.75 };

		[unroll] for (uint k = 0u; k < 2u; ++k)
		{
			if (k == 1u && all(candidates[1] == candidates[0]))
				continue;
			int3 worldSurf = candidates[k];
			if (any(worldSurf < minSurf) || any(worldSurf >= maxSurf))
				continue;

			// Skip empty air bricks so dynamic moving NPCs/props never stamp albedo trails in mid-air.
			uint3 physBrick = GiWorldBrickToPhys(worldSurf >> 1, c);
			if (OccupancyMip0.Load(int4(physBrick, 0)) == 0u)
				continue;

			float wScale = candScale[k];
			if (c < 2u) {
				BlendAlbedoFace(worldSurf, c, domFace, albedoLin, wScale);
				float3 absN = abs(normalWS);
				if (domFace >= 2u && absN.x > 0.58)
					BlendAlbedoFace(worldSurf, c, (normalWS.x >= 0.0) ? 0u : 1u, albedoLin, absN.x * absN.x * wScale);
				if ((domFace < 2u || domFace >= 4u) && absN.y > 0.58)
					BlendAlbedoFace(worldSurf, c, (normalWS.y >= 0.0) ? 2u : 3u, albedoLin, absN.y * absN.y * wScale);
				if (domFace < 4u && absN.z > 0.58)
					BlendAlbedoFace(worldSurf, c, (normalWS.z >= 0.0) ? 4u : 5u, albedoLin, absN.z * absN.z * wScale);

				if (k == 0u) {
					uint3 emPhys = GiWorldSurfToEmissivePhys(worldSurf, c);
					float3 prevEm = SurfaceEmissive[emPhys];
					// Asymmetric temporal filter preserves thin neon tubes & Nuka-Cola panels under 4x4 sub-tile jitter
					// without diluting their emissive energy against adjacent non-emissive wall pixels.
					float prevLum = dot(prevEm, float3(0.2126, 0.7152, 0.0722));
					float curLum = dot(emissiveLin, float3(0.2126, 0.7152, 0.0722));
					float emAlpha = (curLum > prevLum) ? 0.45 : 0.06;
					SurfaceEmissive[emPhys] = lerp(prevEm, emissiveLin, emAlpha);
				}
			} else if (k == 0u) {
				BlendAlbedoFace(worldSurf, c, 0u, albedoLin, 0.35);
			}
		}
	}
}
