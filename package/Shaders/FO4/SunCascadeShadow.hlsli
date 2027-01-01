#ifndef FO4_SUN_CASCADE_SHADOW
#define FO4_SUN_CASCADE_SHADOW

#include "FO4/ShadowSamplingConsumer.hlsli"

namespace FO4SunCascadeShadow
{
	// Focus-Shadow-safe 2-slice hardware mirror of the engine's R16_UNORM sun cascade maps
	// (copied once per frame at PostSunShadowRender before Focus Shadows reuse the engine array).
	Texture2DArray<float> SunCascadeMirror : register(t18);

	// 4-tap rotated Vogel disk offsets (unit radius) for smooth water-surface PCF.
	static const float2 kWaterVogelOffsets[4] = {
		float2(0.353553, 0.000000),
		float2(-0.451848, 0.413281),
		float2(0.068478, -0.787586),
		float2(0.671398, 0.670070)
	};

	// Hardware GatherRed manual 2x2 bilinear PCF on one cascade slice (zero extra sampler bindings).
	float SampleSlicePCF(uint cascadeIndex, float3 posLS, float2 texSize, float2 invTexSize, SamplerState samp, float depthBias)
	{
		if (any(posLS.xy <= invTexSize) || any(posLS.xy >= (1.0 - invTexSize)) || posLS.z <= 0.0 || posLS.z >= 1.0)
			return 1.0;

		float2 texelPos = posLS.xy * texSize - 0.5;
		float2 f = frac(texelPos);
		float2 gatherUV = (floor(texelPos) + 1.0) * invTexSize;
		float4 depths = SunCascadeMirror.GatherRed(samp, float3(gatherUV, float(cascadeIndex)));
		float receiverZ = posLS.z - depthBias;
		// D3D11 Gather quad: .w=(x0,y0) top-left, .z=(x1,y0) top-right, .x=(x0,y1) bottom-left, .y=(x1,y1) bottom-right.
		// LESS_EQUAL: receiverZ <= depth -> 1.0 (lit); step(receiverZ, depths) returns 1.0 when depths >= receiverZ.
		float4 lit = step(receiverZ, depths);
		float top = lerp(lit.w, lit.z, f.x);
		float bot = lerp(lit.x, lit.y, f.x);
		return lerp(top, bot, f.y);
	}

	// Single-point 2x2 bilinear PCF across the 2-cascade blend band with smooth far fade.
	// Used by Atmosphere::FroxelInject (already temporally jittered/accumulated).
	float SamplePointPCF(float3 positionRelWS, SamplerState samp, float depthBias = 0.00035)
	{
		if (!ShadowSampling::HasDirectionalShadows())
			return 1.0;

		DirectionalShadowLightData data = DirectionalShadowLights[0];
		if (data.EndSplitDistances.y <= 0.0)
			return 1.0;

		float shadowMapDepth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(positionRelWS));
		if (shadowMapDepth >= data.EndSplitDistances.y)
			return 1.0;

		uint width, height, slices;
		SunCascadeMirror.GetDimensions(width, height, slices);
		if (width == 0u || height == 0u)
			return 1.0;

		float2 texSize = float2(width, height);
		float2 invTexSize = rcp(texSize);

		float3 positionAbsWS = positionRelWS + FrameBuffer::CameraPosAdjust.xyz;
		float cascadeSelect = saturate(
			(shadowMapDepth - data.StartSplitDistances.y) /
			max(data.EndSplitDistances.x - data.StartSplitDistances.y, 1e-4));

		uint primaryCascade = uint(cascadeSelect);
		bool needsBlend = (cascadeSelect > 0.0) && (cascadeSelect < 1.0);

		float3 posLS = mul(data.ShadowProj[primaryCascade], float4(positionAbsWS, 1.0)).xyz;
		float shadow = SampleSlicePCF(primaryCascade, posLS, texSize, invTexSize, samp, depthBias);

		[branch] if (needsBlend)
		{
			uint secondaryCascade = 1u - primaryCascade;
			float3 posLS2 = mul(data.ShadowProj[secondaryCascade], float4(positionAbsWS, 1.0)).xyz;
			float shadow2 = SampleSlicePCF(secondaryCascade, posLS2, texSize, invTexSize, samp, depthBias);
			shadow = lerp(shadow, shadow2, smoothstep(0.0, 1.0, cascadeSelect));
		}

		float fade = saturate(shadowMapDepth / data.EndSplitDistances.y);
		float fadeFactor = 1.0 - pow(fade * fade, 8.0);
		return lerp(1.0, shadow, fadeFactor);
	}

	// Water surface direct sun shadow: 4-tap IGN-rotated Vogel disk of 2x2 GatherRed PCF (16 effective taps)
	// multiplied by WorldShadow (Terrain + Cloud) with smooth far-cascade fade into WorldShadow.
	float GetWaterSurfaceShadow(float3 positionRelWS, float2 screenPosition)
	{
		float worldShadow = ShadowSampling::GetWorldShadow(positionRelWS, FrameBuffer::CameraPosAdjust.xyz);
		if (worldShadow <= 0.0 || !ShadowSampling::HasDirectionalShadows())
			return worldShadow;

		DirectionalShadowLightData data = DirectionalShadowLights[0];
		if (data.EndSplitDistances.y <= 0.0)
			return worldShadow;

		float shadowMapDepth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(positionRelWS));
		if (shadowMapDepth >= data.EndSplitDistances.y)
			return worldShadow;

		uint width, height, slices;
		SunCascadeMirror.GetDimensions(width, height, slices);
		if (width == 0u || height == 0u)
			return worldShadow;

		float2 texSize = float2(width, height);
		float2 invTexSize = rcp(texSize);

		float3 positionAbsWS = positionRelWS + FrameBuffer::CameraPosAdjust.xyz;
		float cascadeSelect = saturate(
			(shadowMapDepth - data.StartSplitDistances.y) /
			max(data.EndSplitDistances.x - data.StartSplitDistances.y, 1e-4));
		uint primaryCascade = uint(cascadeSelect);
		bool needsBlend = (cascadeSelect > 0.0) && (cascadeSelect < 1.0);

		float angle = Random::InterleavedGradientNoise(screenPosition, SharedData::FrameCount) * 6.2831853;
		float s, c;
		sincos(angle, s, c);
		float2x2 rot = float2x2(c, -s, s, c);

		float3 posLS = mul(data.ShadowProj[primaryCascade], float4(positionAbsWS, 1.0)).xyz;
		float radiusTexels = (primaryCascade == 0u) ? 1.6 : 1.2;
		float2 radiusUV = invTexSize * radiusTexels;
		float shadow = 0.0;
		float primaryBias = (primaryCascade == 0u) ? 0.00025 : 0.00035;
		[unroll] for (uint i = 0u; i < 4u; ++i)
		{
			float2 offsetUV = mul(rot, kWaterVogelOffsets[i]) * radiusUV;
			shadow += SampleSlicePCF(primaryCascade, float3(posLS.xy + offsetUV, posLS.z), texSize, invTexSize, LinearSampler, primaryBias);
		}
		shadow *= 0.25;

		[branch] if (needsBlend)
		{
			uint secondaryCascade = 1u - primaryCascade;
			float3 posLS2 = mul(data.ShadowProj[secondaryCascade], float4(positionAbsWS, 1.0)).xyz;
			float2 radiusUV2 = invTexSize * ((secondaryCascade == 0u) ? 1.6 : 1.2);
			float shadow2 = 0.0;
			float secondaryBias = (secondaryCascade == 0u) ? 0.00025 : 0.00035;
			[unroll] for (uint j = 0u; j < 4u; ++j)
			{
				float2 offsetUV = mul(rot, kWaterVogelOffsets[j]) * radiusUV2;
				shadow2 += SampleSlicePCF(secondaryCascade, float3(posLS2.xy + offsetUV, posLS2.z), texSize, invTexSize, LinearSampler, secondaryBias);
			}
			shadow2 *= 0.25;
			shadow = lerp(shadow, shadow2, smoothstep(0.0, 1.0, cascadeSelect));
		}

		float fade = saturate(shadowMapDepth / data.EndSplitDistances.y);
		float fadeFactor = 1.0 - pow(fade * fade, 8.0);
		return worldShadow * lerp(1.0, shadow, fadeFactor);
	}

	// Forward Effect / Particle 3D ray-marched sun shadow (replaces VSM 3D raymarch).
	float GetEffectShadow3D(float3 positionRelWS, float3 viewDirection, float2 screenPosition, float effectRadius)
	{
		float viewRayLength = min(effectRadius * 0.2, 256.0);
		float3 startPosition = positionRelWS - viewDirection * viewRayLength;
		float3 endPosition = positionRelWS + viewDirection * viewRayLength;
		float totalRayLength = distance(endPosition, startPosition);
		uint sampleCount = clamp(uint(totalRayLength / 32.0 + 0.5), 1u, 4u);
		float rcpSampleCount = rcp(float(sampleCount));
		float noise = Random::InterleavedGradientNoise(screenPosition, SharedData::FrameCount);

		float worldShadow = 0.0;
		for (uint i = 0u; i < sampleCount; ++i) {
			float t = (float(i) + noise) * rcpSampleCount;
			float3 samplePosWS = lerp(endPosition, startPosition, t);
			worldShadow += ShadowSampling::GetWorldShadow(samplePosWS, FrameBuffer::CameraPosAdjust.xyz);
		}
		if (worldShadow <= 0.0)
			return 0.0;
		worldShadow *= rcpSampleCount;

		if (!ShadowSampling::HasDirectionalShadows())
			return worldShadow;

		DirectionalShadowLightData data = DirectionalShadowLights[0];
		if (data.EndSplitDistances.y <= 0.0)
			return worldShadow;

		float shadowMapDepth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(positionRelWS));
		if (shadowMapDepth >= data.EndSplitDistances.y)
			return worldShadow;

		uint width, height, slices;
		SunCascadeMirror.GetDimensions(width, height, slices);
		if (width == 0u || height == 0u)
			return worldShadow;

		float2 texSize = float2(width, height);
		float2 invTexSize = rcp(texSize);

		float fade = saturate(shadowMapDepth / data.EndSplitDistances.y);
		uint cascadeSamples = max(1u, uint(ceil(float(sampleCount) * (1.0 - fade))));
		float rcpCascadeSamples = rcp(float(cascadeSamples));

		float cascadeSelect = saturate(
			(shadowMapDepth - data.StartSplitDistances.y) /
			max(data.EndSplitDistances.x - data.StartSplitDistances.y, 1e-4));
		uint primaryCascade = uint(cascadeSelect);
		bool needsBlend = (cascadeSelect > 0.0) && (cascadeSelect < 1.0);

		float3 startAbs = startPosition + FrameBuffer::CameraPosAdjust.xyz;
		float3 endAbs = endPosition + FrameBuffer::CameraPosAdjust.xyz;
		float3 startLS = mul(data.ShadowProj[primaryCascade], float4(startAbs, 1.0)).xyz;
		float3 endLS = mul(data.ShadowProj[primaryCascade], float4(endAbs, 1.0)).xyz;

		float shadow = 0.0;
		[loop] for (uint k = 0u; k < cascadeSamples; ++k)
		{
			float t = (float(k) + noise) * rcpCascadeSamples;
			shadow += SampleSlicePCF(primaryCascade, lerp(endLS, startLS, t), texSize, invTexSize, LinearSampler, 0.0005);
		}
		shadow *= rcpCascadeSamples;

		[branch] if (needsBlend)
		{
			uint secondaryCascade = 1u - primaryCascade;
			float3 startLS2 = mul(data.ShadowProj[secondaryCascade], float4(startAbs, 1.0)).xyz;
			float3 endLS2 = mul(data.ShadowProj[secondaryCascade], float4(endAbs, 1.0)).xyz;
			float shadow2 = 0.0;
			[loop] for (uint m = 0u; m < cascadeSamples; ++m)
			{
				float t = (float(m) + noise) * rcpCascadeSamples;
				shadow2 += SampleSlicePCF(secondaryCascade, lerp(endLS2, startLS2, t), texSize, invTexSize, LinearSampler, 0.0005);
			}
			shadow2 *= rcpCascadeSamples;
			shadow = lerp(shadow, shadow2, smoothstep(0.0, 1.0, cascadeSelect));
		}

		float fadeFactor = 1.0 - pow(fade * fade, 8.0);
		return worldShadow * lerp(1.0, shadow, fadeFactor);
	}
}

#endif
