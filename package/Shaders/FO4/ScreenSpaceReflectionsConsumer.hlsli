#ifndef FO4_SCREEN_SPACE_REFLECTIONS_CONSUMER_HLSLI
#define FO4_SCREEN_SPACE_REFLECTIONS_CONSUMER_HLSLI

#include "FO4/FO4ShaderData.hlsli"

namespace ScreenSpaceReflections
{
	Texture2D<float4> SSRDeferredTexture : register(t46);
	Texture2D<float4> SSRWaterTexture : register(t47);

	static const uint kBitDeferred = 1u << 0;
	static const uint kBitWater = 1u << 1;
	static const uint kBitHalfRes = 1u << 3;
	static const uint kBitDebugOutput = 1u << 4;

	bool IsDeferredActive()
	{
		return (FO4SharedData::EnabledScreenSpaceReflections & kBitDeferred) != 0u;
	}

	bool IsWaterActive()
	{
		return (FO4SharedData::EnabledScreenSpaceReflections & kBitWater) != 0u;
	}

	bool IsHalfRes()
	{
		return (FO4SharedData::EnabledScreenSpaceReflections & kBitHalfRes) != 0u;
	}

	bool IsDebugActive()
	{
		return (FO4SharedData::EnabledScreenSpaceReflections & kBitDebugOutput) != 0u;
	}

	// Karis 2014 / Lazarov 2013 analytical GGX split-sum environment BRDF (UE4 Engine/Shaders/Private/BRDF.ush).
	float EvalEnvBRDF(float roughness, float NdotV, float f0)
	{
		const float4 c0 = float4(-1.0, -0.0275, -0.572, 0.022);
		const float4 c1 = float4(1.0, 0.0425, 1.04, -0.04);
		const float4 r = roughness * c0 + c1;
		const float a004 = min(r.x * r.x, exp2(-9.28 * NdotV)) * r.x + r.y;
		const float2 ab = float2(-1.04, 1.04) * a004 + r.zw;
		return saturate(f0 * ab.x + ab.y);
	}

	// Depth-aware bilateral upsample for Half-Res deferred SSR (or exact 1:1 texel Load in Full-Res mode).
	// Returns premultiplied HDR (rgb * conf, conf).
	float4 SampleDeferred(float2 pixelPos)
	{
		uint2 texDim;
		SSRDeferredTexture.GetDimensions(texDim.x, texDim.y);
		if (any(texDim == 0u))
			return 0.0;

		float2 renderDim = max(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy, float2(1.0, 1.0));
		int2 maxRenderPx = max(int2(renderDim) - 1, int2(0, 0));
		// Honor explicit kBitHalfRes (set by both D3D11 SSR and DXR RT Reflections) plus renderDim fallback so O4-3
		// render-res full-resolution RT reflections under DLSS/DR (e.g. 2560x1440 -> 4K) are never misclassified as half-res!
		bool halfRes = IsHalfRes() || (texDim.x < uint(renderDim.x * 0.75));

		if (!halfRes) {
			int2 px = clamp(int2(pixelPos), int2(0, 0), min(int2(texDim) - 1, maxRenderPx));
			return SSRDeferredTexture.Load(int3(px, 0));
		}

		int2 activeHalf = min(int2(texDim), max(int2(ceil(renderDim * 0.5)), int2(1, 1)));
		int2 maxHalfPx = activeHalf - 1;

		int2 centerFullPx = clamp(int2(pixelPos), int2(0, 0), maxRenderPx);
		float centerZ = SharedData::DepthTexture.Load(int3(centerFullPx, 0)).x;
		float centerLinear = SharedData::GetScreenDepth(centerZ);

		// TraceCS maps half-res texel h -> full-res pixel (h * 2), so tap centers sit at full-res (h * 2 + 0.5).
		float2 halfCoord = (pixelPos - 0.5) * 0.5;
		int2 baseH = int2(floor(halfCoord));
		float2 f = saturate(halfCoord - float2(baseH));

		float4 sum = 0.0;
		float wSum = 0.0;
		float4 fallbackSum = 0.0;

		[unroll] for (int dy = 0; dy <= 1; ++dy)
		{
			[unroll] for (int dx = 0; dx <= 1; ++dx)
			{
				int2 hPx = clamp(baseH + int2(dx, dy), int2(0, 0), maxHalfPx);
				float wb = ((dx == 0) ? (1.0 - f.x) : f.x) * ((dy == 0) ? (1.0 - f.y) : f.y);
				float4 s = SSRDeferredTexture.Load(int3(hPx, 0));
				fallbackSum += s * wb;

				int2 tapFullPx = min(hPx * 2, maxRenderPx);
				float tapZ = SharedData::DepthTexture.Load(int3(tapFullPx, 0)).x;
				float tapLinear = SharedData::GetScreenDepth(tapZ);
				float wd = exp(-abs(tapLinear - centerLinear) / max(0.05 * centerLinear, 4.0));
				float w = wb * wd;
				sum += s * w;
				wSum += w;
			}
		}

		return (wSum > 1e-4) ? (sum / wSum) : fallbackSum;
	}

	// Sample denoised premultiplied HDR forward water reflection at pixel screen UV (already DR-scaled).
	// SSRWaterTexture is always produced by D3D11 SSR at output BufferDim (or half of BufferDim), independent of DXR deferred halfRes.
	float4 SampleWater(float2 screenUv, SamplerState linearClamp)
	{
		uint2 texDim;
		SSRWaterTexture.GetDimensions(texDim.x, texDim.y);
		if (any(texDim == 0u))
			return 0.0;

		float2 pixelPos = screenUv * SharedData::BufferDim.xy;
		float2 renderDim = max(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy, float2(1.0, 1.0));
		float scale = (texDim.x < uint(SharedData::BufferDim.x * 0.75)) ? 0.5 : 1.0;
		float2 activeWater = min(float2(texDim), max(ceil(renderDim * scale), float2(1.0, 1.0)));
		float2 waterPx = clamp(pixelPos * scale, float2(0.5, 0.5), activeWater - 0.5);
		float2 uv = waterPx / float2(texDim);
		return SSRWaterTexture.SampleLevel(linearClamp, uv, 0.0);
	}

	bool TryGetDebugColor(float2 pixelPos, out float4 color)
	{
		color = 0.0;
		if (!IsDebugActive())
			return false;
		uint2 texDim;
		SSRDeferredTexture.GetDimensions(texDim.x, texDim.y);
		if (any(texDim == 0u))
			return false;
		float2 renderDim = max(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy, float2(1.0, 1.0));
		float scale = (IsHalfRes() || (texDim.x < uint(renderDim.x * 0.75))) ? 0.5 : 1.0;
		int2 maxPx = min(int2(texDim), max(int2(ceil(renderDim * scale)), int2(1, 1))) - 1;
		int2 px = clamp(int2(pixelPos * scale), int2(0, 0), max(maxPx, int2(0, 0)));
		color = float4(SSRDeferredTexture.Load(int3(px, 0)).rgb, 1.0);
		return true;
	}
}

#endif
