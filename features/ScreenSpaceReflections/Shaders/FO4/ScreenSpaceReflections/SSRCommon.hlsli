#ifndef FO4_SSR_COMMON_HLSLI
#define FO4_SSR_COMMON_HLSLI

#include "FO4/Depth.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/PBR.hlsli"
#include "FO4/SphereMapNormal.hlsli"

static const uint SSR_CTRL_PREV_SCENE_VALID = 1u << 0;
static const uint SSR_CTRL_HISTORY_VALID = 1u << 1;
static const uint SSR_CTRL_SPATIAL_DENOISE = 1u << 3;
static const uint SSR_CTRL_HALF_RES = 1u << 4;
static const uint SSR_CTRL_WATER_SSR = 1u << 5;

// A pixel shader that traces for itself has its own b0.
#if !defined(SSR_CONSTANTS_REGISTER)
#	define SSR_CONSTANTS_REGISTER b0
#endif
cbuffer SSRConstants : register(SSR_CONSTANTS_REGISTER)
{
	float4 RenderDim;
	float4 TraceDim;
	float4 HiZInfo;
	float4 PrevColorInfo;
	float4 RayParams;
	float4 FilterParams;
	uint4 Control;
	row_major float4x4 PrevView;
	row_major float4x4 PrevViewProj;
	float4 CameraDelta;
	uint4 PassDims;
};

namespace SSR
{
	static const float kSkyDepth = 1.0 - 1e-6;
	static const float kPi = 3.14159265359;

	float Luminance(float3 rgb)
	{
		return dot(rgb, float3(0.2126, 0.7152, 0.0722));
	}

	float3 SanitizeHDR(float3 c)
	{
		return any(isnan(c) || isinf(c)) ? 0.0 : clamp(c, 0.0, 65000.0);
	}

	// Karis 2014 reversible Reinhard luminance compression: keeps HDR highlights from exploding temporal/spatial filter neighborhoods.
	float3 ToneCompress(float3 c)
	{
		c = max(0.0, c);
		return c * rcp(1.0 + Luminance(c));
	}

	float3 ToneDecompress(float3 c)
	{
		c = max(0.0, c);
		return c * rcp(max(1.0 - Luminance(c), 1e-4));
	}

	float3 RGBToYCoCg(float3 rgb)
	{
		float y = dot(rgb, float3(0.25, 0.50, 0.25));
		float co = dot(rgb, float3(0.50, 0.0, -0.50));
		float cg = dot(rgb, float3(-0.25, 0.50, -0.25));
		return float3(y, co, cg);
	}

	float3 YCoCgToRGB(float3 ycocg)
	{
		float y = ycocg.x;
		float co = ycocg.y;
		float cg = ycocg.z;
		return float3(y + co - cg, y + cg, y - co - cg);
	}

	// Positive linear view-space depth in meters from canonical NDC depth in [0, 1].
	float LinearDepthMeters(float canonicalDepth)
	{
		return SharedData::GetScreenDepth(canonicalDepth) * CameraDelta.w;
	}

	float3 ReconstructViewPos(float2 screenUV, float canonicalDepth)
	{
		float2 ndcXY = screenUV * float2(2.0, -2.0) + float2(-1.0, 1.0);
		float4 viewH = mul(FrameBuffer::CameraProjInverse, float4(ndcXY, canonicalDepth, 1.0));
		float invW = rcp(max(abs(viewH.w), 1e-6)) * (viewH.w < 0.0 ? -1.0 : 1.0);
		return viewH.xyz * invW;
	}

	float3 DecodeNormalView(float2 encodedRG)
	{
		float2 enc = FO4GBuffer::UnpackSphereMapXY(encodedRG);
		float encDot = dot(enc, enc);
		float zRecon = max(1.0 - encDot * 0.25, 0.0);
		return normalize(float3(enc * sqrt(zRecon), -(1.0 - encDot * 0.5)));
	}

	// Matches FO4/PBR.hlsli linear roughness 1:1 with DFComposite (with stock fallback when Unified PBR is off).
	float SurfaceRoughness(float gloss, float materialClass, bool isWaterSurface)
	{
		if (FO4PBR::IsPBRMaterial(materialClass))
			return clamp(gloss, 0.04, 1.0);
		if (isWaterSurface)
			return pow(saturate(1.0 - gloss), 1.5);
		if (FO4PBR::UseEyeSpecialHandling(materialClass))
			return clamp(0.10 * FO4PBR::RoughnessScale(), 0.04, 1.0);
		float exponent = exp2(10.0 * gloss + 1.0);
		float rShininess = pow(2.0 / (exponent + 2.0), 0.25);
		return clamp(rShininess, 0.04, 1.0);
	}

	// EA 128x128x64 spatio-temporal blue noise (fast_2uges.dds, vertical 128x8192 strip).
	float2 SampleSTBN(Texture2D<unorm float2> noiseTex, uint2 pixel, uint frameIndex)
	{
		uint2 coord = (pixel & 127u) + uint2(0u, (frameIndex & 63u) * 128u);
		return noiseTex.Load(int3(coord, 0));
	}

	// Map trace pixel coordinate to corresponding full-resolution active render pixel coordinate.
	uint2 TraceToFullPixel(uint2 tracePx)
	{
		uint scale = max((uint)HiZInfo.w, 1u);
		uint2 fullPx = tracePx * scale;
		uint2 maxPx = max(uint2(RenderDim.xy), uint2(1u, 1u)) - 1u;
		return min(fullPx, maxPx);
	}

	// Map normalized Frame N-1 screen UV [0, 1] into PrevSceneColor / PrevLinearDepth texture UV space.
	float2 PrevScreenToTextureUV(float2 prevScreenUV)
	{
		float2 prevActive = max(PrevColorInfo.zw, float2(1.0, 1.0));
		float2 prevAlloc = max(PrevColorInfo.xy, float2(1.0, 1.0));
		float2 px = clamp(prevScreenUV * prevActive, float2(0.5, 0.5), prevActive - 0.5);
		return px / prevAlloc;
	}
}

#endif
