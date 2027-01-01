#ifndef FO4_PHYSICAL_SHADOWS_CONSUMER
#define FO4_PHYSICAL_SHADOWS_CONSUMER

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "FO4/FO4ShaderData.hlsli"

namespace FO4PhysicalShadows
{
	// t48: R8G8_UNORM produced at PostSunShadowRender (D3D11 PCSS) or PreDeferredLights (DXR 1.1 RT Sun Shadows).
	//   .x = physical sun/moon shadow visibility [0..1]
	//   .y = normalized physical penumbra width [0..1]
	Texture2D<unorm float2> PhysicalShadowMask : register(t48);

	bool IsActive()
	{
		return (FO4SharedData::EnabledPhysicalShadows & 1u) != 0u;
	}

	float2 LoadMask(float2 pixelPos)
	{
		uint2 dims;
		PhysicalShadowMask.GetDimensions(dims.x, dims.y);
		if (any(dims == 0u))
			return float2(1.0, 0.0);

		const float2 renderDim = max(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy, float2(1.0, 1.0));
		const int2 maxRenderPx = max(int2(round(renderDim)) - 1, int2(0, 0));
		// Bit 3 (8u) signals half-resolution DXR sun shadow mask -> depth-aware 2x2 bilateral upsample (zero silhouette bleed!).
		// Compare dims against active renderDim (not full output BufferDim) so O4-3 render-res allocation under DLSS/DR
		// (e.g. 2560x1440 for 4K output with HalfResSunShadows=false) is never misclassified as half-res!
		const bool halfRes = ((FO4SharedData::EnabledPhysicalShadows & 8u) != 0u) || (dims.x < uint(renderDim.x * 0.75));
		if (!halfRes) {
			int2 coord = clamp(int2(pixelPos), int2(0, 0), min(int2(dims) - 1, maxRenderPx));
			return PhysicalShadowMask.Load(int3(coord, 0));
		}

		const int2 activeHalf = min(int2(dims), max(int2(ceil(renderDim * 0.5)), int2(1, 1)));
		const int2 maxHalfPx = activeHalf - 1;
		const int2 centerFullPx = clamp(int2(pixelPos), int2(0, 0), maxRenderPx);
		const float centerHw = SharedData::DepthTexture.Load(int3(centerFullPx, 0)).x;
		const float centerLin = SharedData::GetScreenDepth(centerHw);
		const float invSigma = -1.44269504 / max(0.04 * centerLin, 3.0);

		const float2 halfCoord = (pixelPos - 0.5) * 0.5;
		const int2 baseH = int2(floor(halfCoord));
		const float2 f = saturate(halfCoord - float2(baseH));

		float2 sum = float2(0.0, 0.0);
		float wSum = 0.0;
		float2 fallbackSum = float2(0.0, 0.0);

		[unroll] for (int dy = 0; dy <= 1; ++dy)
		{
			[unroll] for (int dx = 0; dx <= 1; ++dx)
			{
				const int2 hPx = clamp(baseH + int2(dx, dy), int2(0, 0), maxHalfPx);
				const float wb = ((dx == 0) ? (1.0 - f.x) : f.x) * ((dy == 0) ? (1.0 - f.y) : f.y);
				const float2 s = PhysicalShadowMask.Load(int3(hPx, 0));
				fallbackSum += s * wb;

				const int2 tapFullPx = min(hPx * 2, maxRenderPx);
				const float tapLin = SharedData::GetScreenDepth(SharedData::DepthTexture.Load(int3(tapFullPx, 0)).x);
				const float wd = exp2(abs(tapLin - centerLin) * invSigma);
				const float w = wb * wd;
				sum += s * w;
				wSum += w;
			}
		}

		return (wSum > 1e-4) ? (sum / wSum) : fallbackSum;
	}

	// Applies the identical vanilla ShadowFadeParam_row0.x far-distance fade curve on top of the
	// precomputed cascade visibility mask so transition to distant WorldShadow stays seamless.
	// Bit 2 (4u) indicates DXR 1.1 long-range RT sun shadows (covering 2 km .snan skyline) that do not fade at 200 m.
	float ApplySunShadow(float2 pixelPos, float3 posView, float shadowFadeDistSq)
	{
		float shadow = LoadMask(pixelPos).x;
		[branch] if ((FO4SharedData::EnabledPhysicalShadows & 4u) != 0u) return shadow;
		float distNorm = saturate(dot(posView, posView) / shadowFadeDistSq);
		float dist2 = distNorm * distNorm;
		float dist4 = dist2 * dist2;
		float fadeFactor = 1.0 - dist4 * dist4;
		return fadeFactor * (shadow - 1.0) + 1.0;
	}

	// Coordinates Bend ScreenSpaceShadows with physical PCSS penumbra width:
	// preserves 100% micro-contact SSS on sunlit surfaces and tight contact edges (mask.y near 0),
	// while smoothly easing hard screen-space contact edges inside wide far-occluder penumbras
	// so Bend SSS does not stamp a harsh double-shadow line across soft tree/roof penumbras.
	float CoordinateContactShadow(float sssVis, float2 pixelPos)
	{
		[branch] if (!IsActive()) return sssVis;
		float blendStrength = float((FO4SharedData::EnabledPhysicalShadows >> 8u) & 0xFFu) * (1.0 / 255.0);
		if (blendStrength <= 0.001)
			return sssVis;
		float2 mask = LoadMask(pixelPos);
		float widePenumbra = smoothstep(0.18, 0.65, mask.y) * smoothstep(0.98, 0.70, mask.x);
		return lerp(sssVis, 1.0, widePenumbra * blendStrength);
	}
}

#endif
