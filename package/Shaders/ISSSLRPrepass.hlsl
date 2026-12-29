// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 northaxosky
#include "FO4/ImageSpaceVS.hlsli"
#include "FO4/SphereMapNormal.hlsli"

#ifdef PSHADER
#	if defined(DYNAMIC_CUBEMAPS) || defined(SCREEN_SPACE_REFLECTIONS)
#		include "FO4/FO4SharedData.hlsli"
#	endif
cbuffer PerFrame : register(b12)
{
	row_major float4x4 WorldToView;
	row_major float4x4 ViewToClip;
	row_major float4x4 WorldToClip;
	row_major float4x4 ViewToWorld;
	row_major float4x4 ClipToWorld;
	row_major float4x4 ClipToView;
	row_major float4x4 FirstPersonClipToView;
};

cbuffer SSLRConstants : register(b0)
{
	float4 ViewportSize;
	float4 SSLRParams0;
	float4 SSLRParams1;
};

Texture2D<float4> DepthTex : register(t0);
SamplerState DepthSampler : register(s0);
Texture2D<float4> NormalTex : register(t1);
SamplerState NormalSampler : register(s1);
Texture2D<float4> SSRMaskR_CubeMapG_EnvMapScaleBTex : register(t2);
SamplerState SSRMaskR_CubeMapG_EnvMapScaleBSampler : register(s2);

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float2 RayStart: SV_Target0;
	float4 Depth: SV_Target1;
};

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;
#	ifdef SCREEN_SPACE_REFLECTIONS
	// Deferred SSR runs in ScreenSpaceReflections::TraceCS at PreDeferredComposite; discard all pixels instead of
	// writing zeros because BSWATER_SSLR_RAY runs before ISSSLRPrepass (stock clips non-SSR pixels so water markers
	// survive in SSRRay/SSRDepth, while non-water pixels stay at the engine's cleared 0).
	[branch] if ((FO4SharedData::EnabledScreenSpaceReflections & 1u) != 0u)
	{
		discard;
	}
#	endif
#	ifdef DYNAMIC_CUBEMAPS
	// Point-exact texel load prevents half-res bilinear filtering from smearing sentinel GBufferEnvironment.y
	// across puddle shorelines (which previously dropped SSR around puddle rims and smaller pools).
	uint envW, envH;
	SSRMaskR_CubeMapG_EnvMapScaleBTex.GetDimensions(envW, envH);
	const int3 envPx = int3(clamp(int2(input.TexCoord * float2(envW, envH)), int2(0, 0), int2(max(int(envW) - 1, 0), max(int(envH) - 1, 0))), 0);
	float4 envMat = SSRMaskR_CubeMapG_EnvMapScaleBTex.Load(envPx);
	// Stage C2 puddles share the unified water sentinel GBufferEnvironment.y = 254/255 and modulate SSR
	// smoothly via .x = waterSsrMask; route pixels with .x > 0.04 into DynamicCubemaps's full-HDR binary-search
	// raytracer (packing softened rippled puddle world normal into RayStart [0.16..0.94]).
	const bool isPuddle = (FO4SharedData::EnabledDynamicCubemaps != 0u) &&
	                      (FO4SharedData::EnabledSSR != 0u) &&
	                      ((FO4SharedData::EnabledWetnessEffects & 16u) != 0u) &&
	                      (envMat.y > 253.5 / 255.0) &&
	                      (envMat.x > 0.04);
	[branch] if (isPuddle)
	{
		float puddleRawDepth = DepthTex.Load(envPx).x;
		clip(puddleRawDepth - 0.0101);
		float projDepth = puddleRawDepth * 1.01 - 0.01;
		float2 encN = FO4GBuffer::UnpackSphereMapXY(NormalTex.Load(envPx).xy);
		float encF = dot(encN, encN);
		float3 nView = normalize(float3(encN * sqrt(max(1.0 - encF * 0.25, 0.0)), -(1.0 - encF * 0.5)));
		float3 nWorld = normalize(mul((float3x3)ViewToWorld, nView));
		// Dampen high-frequency ripple tilt slightly for coarse 64-step SSR march so house/tree silhouettes stay cohesive.
		psout.RayStart = saturate(clamp(nWorld.xy * 0.55, -0.85, 0.85) * 0.45 + 0.55);
		psout.Depth = float4(-projDepth, 0.0, 0.0, 0.0);
		return psout;
	}
	float ssrMask = envMat.x;
#	else
	float ssrMask = SSRMaskR_CubeMapG_EnvMapScaleBTex.Sample(
														 SSRMaskR_CubeMapG_EnvMapScaleBSampler, input.TexCoord)
	                    .x;
#	endif
	clip(ssrMask * SSLRParams1.z - 0.01);

	float depth = DepthTex.SampleLevel(DepthSampler, input.TexCoord, 0).x;
	float clipZ;
	float4x4 clipToView;
	if (depth <= 0.01) {
		clipZ = depth * 100;
		clipToView = FirstPersonClipToView;
	} else {
		clipZ = depth * 1.01 - 0.01;
		clipToView = ClipToView;
	}
	float2 clipXY = float2(input.TexCoord.x, 1 - input.TexCoord.y) * 2 - 1;
	float4 viewPosition = mul(clipToView, float4(clipXY, clipZ, 1));
	viewPosition.xyz /= viewPosition.w;
	float3 viewDirection = normalize(-viewPosition.xyz);

	float2 encodedNormal = FO4GBuffer::UnpackSphereMapXY(NormalTex.Sample(NormalSampler, input.TexCoord).xy);
	float f = dot(encodedNormal, encodedNormal);
	float3 normal;
	normal.xy = encodedNormal * sqrt(1 - f / 4);
	normal.z = -(1 - f / 2);
	normal = normalize(normal);
	bool facing = dot(normal, viewDirection) >= 0;

	float3 worldNormal = mul((float3x3)ViewToWorld, normal);
	worldNormal.z *= SSLRParams1.x;
	normal = normalize(mul((float3x3)WorldToView, normalize(worldNormal)));
	float3 reflection = reflect(-viewDirection, normal);
	bool intoScene = reflection.z > SSLRParams0.y;

	float4 end = mul(ViewToClip, float4(viewPosition.xyz + reflection * 1000, 1));
	float3 endScreen = end.w == 0 ? 1 : end.xyz / end.w;
	endScreen.xy = endScreen.xy * float2(0.5, -0.5) + 0.5;
	float3 delta = endScreen - float3(input.TexCoord, depth);
	float3 result = float3(input.TexCoord - depth * (delta.xy / delta.z),
		viewPosition.z);
	result = intoScene ? result : 0;
	result = facing ? result : 0;
	psout.RayStart = result.xy;
	psout.Depth = float4(result.z, 0, 0, 0);
	return psout;
}
#endif
