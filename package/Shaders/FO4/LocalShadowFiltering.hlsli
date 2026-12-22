#ifndef FO4_LOCAL_SHADOW_FILTERING_HLSLI
#define FO4_LOCAL_SHADOW_FILTERING_HLSLI

#include "FO4/FO4ShaderData.hlsli"

// Unified IGN-rotated Vogel-disk PCF + analytical Receiver-Plane Depth Bias (RPDB) for:
//   1. Deferred local shadow-casting spot & omni lights (POINTSPOT / POINTOMNI in DFLight.hlsl)
//   2. High-resolution character Focus Shadows (SHADOW_ONLY / SHADOW_ONLY_BLEND_SPLIT in DFLight.hlsl)
//
// References:
// - Receiver-Plane Depth Bias: Isidoro (GDC 2006) & UE 5.6 ShadowPercentageCloserFiltering.ush:124-130, 205
// - Interleaved Gradient Noise: Jimenez (Next Generation Post Processing in Call of Duty, SIGGRAPH 2014)
// - Vogel Disk low-discrepancy spiral sampling (12 hardware-bilinear SampleCmpLevelZero taps vs 16 unrotated Poisson)

namespace FO4LocalShadows
{
	static const float kGoldenAngle = 2.39996323;
	static const float kTau = 6.28318530;

	bool IsActive()
	{
		return (FO4SharedData::EnabledPhysicalShadows & 2u) != 0u;
	}

	float InterleavedGradientNoise(float2 pixelPos)
	{
		return frac(52.9829189 * frac(dot(floor(pixelPos), float2(0.06711056, 0.00583715))));
	}

	// Screen-space analytical RPDB dz/dUV computed from hardware 2x2 pixel-quad derivatives.
	// Clamped at grazing angles (sin(5 deg) = 0.0872665, UE 5.6) and silhouette jumps (maxSlopeTexels).
	float2 ComputePixelRPDB(float2 shadowUV, float shadowZ, float2 texelUV, float maxSlopeTexels)
	{
		float3 dPdx = float3(ddx(shadowUV), ddx(shadowZ));
		float3 dPdy = float3(ddy(shadowUV), ddy(shadowZ));
		float3 planeNormal = cross(dPdx, dPdy);
		float normLen = length(planeNormal);
		if (normLen < 1e-12)
			return float2(0.0, 0.0);

		float signedDet = (planeNormal.z >= 0.0 ? 1.0 : -1.0) * max(abs(planeNormal.z), normLen * 0.0872665);
		float2 dz_dUV = -planeNormal.xy / signedDet;

		// Cap dz per tap to prevent light leaking across sharp depth discontinuities or fine facial ridges.
		float maxTexel = max(texelUV.x, texelUV.y);
		float zPerTapCap = max(abs(dPdx.z) + abs(dPdy.z), 0.0005) * maxSlopeTexels;
		float maxSlope = zPerTapCap / max(maxTexel, 1e-6);
		float slopeMag = length(dz_dUV);
		if (slopeMag > maxSlope)
			dz_dUV *= (maxSlope / slopeMag);

		return dz_dUV;
	}

	// 12-tap IGN-rotated Vogel-disk hardware-bilinear PCF with downward-only analytical RPDB.
	float SampleVogelPCF(
		Texture2DArray<float4> shadowMap,
		SamplerComparisonState cmpSampler,
		float2 shadowUV,
		float slice,
		float shadowZRaw,
		float zRef,
		float2 texelUV,
		float2 radiusUV,
		float2 pixelPos,
		float maxSlopeTexels)
	{
		float2 dz_dUV = ComputePixelRPDB(shadowUV, shadowZRaw, texelUV, maxSlopeTexels);
		float ignAngle = InterleavedGradientNoise(pixelPos) * kTau;
		float2 uvMin = texelUV;
		float2 uvMax = 1.0 - texelUV;

		float sum = 0.0;
		[unroll] for (uint i = 0u; i < 12u; ++i)
		{
			float r = sqrt((float(i) + 0.5) * (1.0 / 12.0));
			float theta = float(i) * kGoldenAngle + ignAngle;
			float s, c;
			sincos(theta, s, c);

			float2 tapUV = clamp(shadowUV + float2(c, s) * r * radiusUV, uvMin, uvMax);
			float2 actualOffset = tapUV - shadowUV;
			// Downward-only RPDB (anti-acne without pushing receiver deeper into occluder).
			float rpdbShift = min(dot(dz_dUV, actualOffset), 0.0);
			sum += shadowMap.SampleCmpLevelZero(cmpSampler, float3(tapUV, slice), zRef + rpdbShift);
		}
		return sum * (1.0 / 12.0);
	}
}

#endif
