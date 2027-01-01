// SPDX-License-Identifier: GPL-3.0-only
// Phase 3 Real-Time GI pixel consumer for DFComposite.hlsl and ScreenSpaceGIConsumer.hlsli.
// Strictly orthogonal to Skylighting (0-bounce sky) and short-range XeGTAO; default OFF until Phase 5 sign-off.

#ifndef FO4_GLOBAL_ILLUMINATION_CONSUMER
#define FO4_GLOBAL_ILLUMINATION_CONSUMER

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "FO4/AmbientConsumer.hlsli"
#include "FO4/FO4SharedData.hlsli"
#include "FO4/GBuffer.hlsli"
#include "FO4/GBufferViews.hlsli"
#include "FO4/GlobalIllumination/GIDDGICommon.hlsli"
#include "FO4/LinearSampler.hlsli"
#include "FO4/PBR.hlsli"

namespace FO4GI
{
	Texture2D<float3> GIBounceAtlas : register(t120);
	Texture2D<float2> GIVisibilityAtlas : register(t121);
	Texture2D<float4> GIProbeState : register(t122);
	Texture2D<float4> GINearField : register(t123);

	bool IsHardwareRtActive()
	{
		return (asuint(FO4SharedData::RTParams0.w) & 4u) != 0u;
	}

	bool IsBounceActive()
	{
		return IsHardwareRtActive() || ((asuint(FO4SharedData::GIParams.w) & 1u) != 0u);
	}

	float3 SampleProbes(float3 a_worldPosAbs, float3 a_normalWS, float3 a_viewDirWS)
	{
		uint cascadeUnused;
		return GiSampleDDGIBounceFromTextures(
			a_worldPosAbs,
			a_normalWS,
			a_viewDirWS,
			FO4SharedData::GIProbeOrigin,
			FO4SharedData::GIProbeSpacingAndIntensity.xyz,
			FO4SharedData::GIParams.x,
			FO4SharedData::GIParams.y,
			FO4SharedData::GIParams.z,
			GIBounceAtlas,
			GIVisibilityAtlas,
			GIProbeState,
			LinearSampler,
			cascadeUnused);
	}

	// Forward surfaces: the near-field trace belongs to the G-buffer pixel behind them.
	float3 SampleForwardBounce(float3 a_worldPosAbs, float3 a_normalWS, float3 a_viewDirWS)
	{
		return SampleProbes(a_worldPosAbs, a_normalWS, a_viewDirWS) * FO4SharedData::GIProbeSpacingAndIntensity.w;
	}

	float3 SampleBounce(float2 a_screenPosition, float3 a_worldPosAbs, float3 a_normalWS, float3 a_viewDirWS)
	{
		// Phase D2b: Full multi-bounce Hardware RTGI bound on t123 (GINearField) with depth-aware bilateral upsample.
		[branch] if (IsHardwareRtActive())
		{
			uint2 texDim;
			GINearField.GetDimensions(texDim.x, texDim.y);
			if (any(texDim == 0u))
				return 0.0;
			const float2 renderDim = max(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy, float2(1.0, 1.0));
			const int2 maxRenderPx = max(int2(round(renderDim)) - 1, int2(0, 0));
			const bool halfRes = (asuint(FO4SharedData::RTParams0.w) & 16u) != 0u;
			if (!halfRes) {
				const int2 px = clamp(int2(a_screenPosition), int2(0, 0), min(int2(texDim) - 1, maxRenderPx));
				return max(0.0, GINearField.Load(int3(px, 0)).rgb) * FO4SharedData::RTParams0.z;
			}
			const int2 activeHalf = min(int2(texDim), max(int2(ceil(renderDim * 0.5)), int2(1, 1)));
			const int2 maxHalfPx = activeHalf - 1;
			const int2 centerFullPx = clamp(int2(a_screenPosition), int2(0, 0), maxRenderPx);
			const float centerHw = SharedData::DepthTexture.Load(int3(centerFullPx, 0)).x;
			if (centerHw >= 0.99999)
				return 0.0;
			const float centerLin = SharedData::GetScreenDepth(centerHw);
			const float invSigma = -1.44269504 / max(0.05 * centerLin, 4.0);
			const float2 halfCoord = (a_screenPosition - 0.5) * 0.5;
			const int2 baseH = int2(floor(halfCoord));
			const float2 f = saturate(halfCoord - float2(baseH));
			float3 sum = 0.0;
			float wSum = 0.0;
			float3 fallbackSum = 0.0;
			[unroll] for (int dy = 0; dy <= 1; ++dy)
			{
				[unroll] for (int dx = 0; dx <= 1; ++dx)
				{
					const int2 hPx = clamp(baseH + int2(dx, dy), int2(0, 0), maxHalfPx);
					const float wb = ((dx == 0) ? (1.0 - f.x) : f.x) * ((dy == 0) ? (1.0 - f.y) : f.y);
					const float3 s = max(0.0, GINearField.Load(int3(hPx, 0)).rgb);
					fallbackSum += s * wb;
					const int2 tapFullPx = min(hPx * 2, maxRenderPx);
					const float tapLin = SharedData::GetScreenDepth(SharedData::DepthTexture.Load(int3(tapFullPx, 0)).x);
					const float wd = exp2(abs(tapLin - centerLin) * invSigma);
					const float w = wb * wd;
					sum += s * w;
					wSum += w;
				}
			}
			const float3 irr = (wSum > 1e-4) ? (sum / wSum) : fallbackSum;
			return irr * FO4SharedData::RTParams0.z;
		}
		float3 bounce = SampleProbes(a_worldPosAbs, a_normalWS, a_viewDirWS);
		// Phase 4A: Energy-conserving Lumen-style near-field (0.12-2.5 m) screen-space first-hit + seamless DDGI fallback.
		// nf.rgb is premultiplied (hitConf * avgScreenHitRadiance), so nf.rgb + (1 - nf.a) * ddgi sums strictly to 1.0!
		[branch] if ((asuint(FO4SharedData::GIParams.w) & 8u) != 0u)
		{
			float2 nfUV = saturate(FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(a_screenPosition * SharedData::BufferDim.zw));
			float4 nf = GINearField.SampleLevel(LinearSampler, nfUV, 0);
			bounce = max(0.0, nf.rgb) + (1.0 - saturate(nf.a)) * bounce;
		}
		return bounce * FO4SharedData::GIProbeSpacingAndIntensity.w;
	}

	// Standalone diffuse bounce path when ScreenSpaceGI is disabled or unloaded.
	// Uses native FO4GBuffer::DecodeViewNormal on RT::kGBufferNormal (t79) — never Skyrim GBuffer::DecodeNormal!
	float3 ComposeDiffuseStandalone(
		float2 a_screenPosition,
		float3 a_viewPosition,
		float3x3 a_viewToWorld,
		float3 a_albedo,
		float3 a_color)
	{
		int3 texel = int3(int2(a_screenPosition), 0);
		const float4 matSample = FO4GBufferViews::Material.Load(texel);
		const float foliageLeafMask = FO4GBufferViews::Albedo.Load(texel).w;
		const bool isFoliage = ((asuint(FO4SharedData::FoliageParams0.w) & 3u) == 3u) &&
		                       (abs(matSample.w * 255.0 - 253.0) < 0.25) &&
		                       (foliageLeafMask > 0.004);
		[branch] if (!IsBounceActive() && !isFoliage) return a_color;
		float3 normalVS = FO4GBuffer::DecodeViewNormal(FO4GBufferViews::Normal.Load(texel).xy);
		float3 normalWS = normalize(mul(a_viewToWorld, normalVS));
		float3 result = a_color;
		[branch] if (isFoliage)
		{
			const float3 backSkyDir = normalize(-normalWS + float3(0.0, 0.0, 0.35));
			const float3 backSkyAmbient = FO4Ambient::DiffuseAlbedo(a_viewPosition, backSkyDir, a_albedo, 1.0);
			result += backSkyAmbient * (0.55 * saturate(foliageLeafMask)) * float3(1.06, 1.04, 0.84);
		}
		[branch] if (IsBounceActive())
		{
			float3 worldPosAbs = FrameBuffer::ViewToWorld(a_viewPosition, true) + FrameBuffer::CameraPosAdjust.xyz;
			float3 viewDirWS = normalize(FrameBuffer::ViewToWorld(a_viewPosition, false));
			float matAO = FO4PBR::IsPBRMaterial(matSample.w) ? saturate(matSample.z) : 1.0;
			result += SampleBounce(a_screenPosition, worldPosAbs, normalWS, viewDirWS) * (a_albedo * matAO);
		}
		return result;
	}
}
#endif
