#ifndef __SKYLIGHTING_DEPENDENCY_HLSL__
#define __SKYLIGHTING_DEPENDENCY_HLSL__

#include "Common/ColorManagement.hlsli"
#include "Common/Math.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"

namespace Skylighting
{
#if defined(SKYLIGHTING_PROBE_REGISTER)
	Texture3D<sh2> SkylightingProbeArray : register(SKYLIGHTING_PROBE_REGISTER);
#elif defined(PSHADER)
	Texture3D<sh2> SkylightingProbeArray : register(t50);
#endif

#if defined(SKYLIGHTING_COVERAGE_REGISTER)
	Texture3D<uint> SkylightingProbeCoverage : register(SKYLIGHTING_COVERAGE_REGISTER);
	Texture2D<float> SkylightingZenithDepth : register(SKYLIGHTING_ZENITH_REGISTER);
#	define SKYLIGHTING_COVERAGE
#elif defined(PSHADER)
	Texture3D<uint> SkylightingProbeCoverage : register(t51);
	Texture2D<float> SkylightingZenithDepth : register(t52);
#	define SKYLIGHTING_COVERAGE
#endif

#if defined(SKYLIGHTING_SHADOW_VIS)
	Texture3D<float> ShadowVisibilityProbeArray : register(t53);
#endif

	const static sh2 UNIT_SH = float4(sqrt(4.0 * Math::PI), 0, 0, 0);

	const static uint3 ARRAY_DIM = uint3(256, 256, 128);
	const static float3 ARRAY_SIZE = 10000.f * float3(1, 1, 0.5);
	const static float3 CELL_SIZE = ARRAY_SIZE / ARRAY_DIM;
	/** @brief Fraction of the volume at each edge that is faded out, covering cells still fading in after the volume scrolls. */
	const static float FADE_MARGIN = 0.05;
	/** @brief Floor on the tangent weight, so a sample with every probe behind its surface falls back to plain trilinear. */
	const static float MIN_TANGENT_WEIGHT = 1e-3;

	/** @brief Zenith coverage: open sky above, an occluder above, or outside the zenith capture. COVERAGE_UNKNOWN matches Skylighting::COVERAGE_UNKNOWN in C++. */
	const static uint COVERAGE_OPEN = 0;
	const static uint COVERAGE_COVERED = 1;
	const static uint COVERAGE_UNKNOWN = 2;

	/** @brief Projects positionMS into the top-down zenith capture; z is depth, larger is lower. */
	float3 ZenithProject(float3 positionMS)
	{
		return mul(SharedData::skylightingSettings.ZenithViewProj, float4(positionMS + SharedData::skylightingSettings.ZenithOffset, 1)).xyz;
	}

	/**
	 * @brief Looks positionMS up in the top-down zenith capture.
	 * @return False outside the capture; otherwise its depth and the depth of the topmost occluder above it.
	 */
	bool SampleZenith(Texture2D<float> zenithDepth, float3 positionMS, out float positionDepth, out float occluderDepth)
	{
		float3 positionOS = ZenithProject(positionMS);
		float2 uv = float2(positionOS.x, -positionOS.y) * 0.5 + 0.5;
		positionDepth = positionOS.z;
		occluderDepth = 0;
		if (!SharedData::skylightingSettings.ZenithValid || any(uv <= 0) || any(uv >= 1) || positionDepth <= 0 || positionDepth >= 1)
			return false;

		uint2 dims;
		zenithDepth.GetDimensions(dims.x, dims.y);
		occluderDepth = zenithDepth.Load(int3(uv * dims, 0));
		return true;
	}

	/**
	 * @brief FO4: 2x2 bilinear PCF smooth zenith coverage fraction (Reeves et al. 1987).
	 * Replaces the single-texel binary receiverCovered snap so swaying foliage / overhang edges
	 * in the 512x512 top-down zenith map (re-captured every kZenithInterval frames) transition
	 * smoothly instead of toggling tangentWeight discontinuously between ~1.0 and MIN_TANGENT_WEIGHT,
	 * while preserving exact full coverage under solid roofs and overpasses.
	 */
	float SampleZenithCoverageSmooth(Texture2D<float> zenithDepth, float3 positionMS, float roofMinDepth, out float occluderDepth)
	{
		float3 positionOS = ZenithProject(positionMS);
		float2 uv = float2(positionOS.x, -positionOS.y) * 0.5 + 0.5;
		float positionDepth = positionOS.z;
		occluderDepth = 0.0;
		if (!SharedData::skylightingSettings.ZenithValid || any(uv <= 0) || any(uv >= 1) || positionDepth <= 0 || positionDepth >= 1)
			return 0.0;

		uint2 dims;
		zenithDepth.GetDimensions(dims.x, dims.y);
		if (any(dims == 0u))
			return 0.0;

		float2 texelPos = uv * float2(dims) - 0.5;
		int2 baseTexel = int2(floor(texelPos));
		float2 f = saturate(texelPos - float2(baseTexel));
		int2 maxTexel = int2(dims) - 1;

		int2 p00 = clamp(baseTexel + int2(0, 0), int2(0, 0), maxTexel);
		int2 p10 = clamp(baseTexel + int2(1, 0), int2(0, 0), maxTexel);
		int2 p01 = clamp(baseTexel + int2(0, 1), int2(0, 0), maxTexel);
		int2 p11 = clamp(baseTexel + int2(1, 1), int2(0, 0), maxTexel);

		float d00 = zenithDepth.Load(int3(p00, 0));
		float d10 = zenithDepth.Load(int3(p10, 0));
		float d01 = zenithDepth.Load(int3(p01, 0));
		float d11 = zenithDepth.Load(int3(p11, 0));

		float w00 = (1.0 - f.x) * (1.0 - f.y);
		float w10 = f.x * (1.0 - f.y);
		float w01 = (1.0 - f.x) * f.y;
		float w11 = f.x * f.y;

		// Smooth ramp centered on roofMinDepth (0.5..1.5 cells) eliminates single-texel depth popping.
		float lo = roofMinDepth * 0.5;
		float hi = roofMinDepth * 1.5;
		float c00 = smoothstep(lo, hi, positionDepth - d00) * w00;
		float c10 = smoothstep(lo, hi, positionDepth - d10) * w10;
		float c01 = smoothstep(lo, hi, positionDepth - d01) * w01;
		float c11 = smoothstep(lo, hi, positionDepth - d11) * w11;

		float coverFrac = c00 + c10 + c01 + c11;
		if (coverFrac > 1e-4) {
			occluderDepth = (d00 * c00 + d10 * c10 + d01 * c01 + d11 * c11) / coverFrac;
		}
		return saturate(coverFrac);
	}

	/** @brief Whether an occluder lies above positionMS in the top-down zenith capture. */
	uint GetZenithCoverage(Texture2D<float> zenithDepth, float3 positionMS)
	{
		float positionDepth, occluderDepth;
		if (!SampleZenith(zenithDepth, positionMS, positionDepth, occluderDepth))
			return COVERAGE_UNKNOWN;
		return positionDepth > occluderDepth ? COVERAGE_COVERED : COVERAGE_OPEN;
	}

	float GetFadeOutFactor(float3 positionMS)
	{
		float3 uvw = saturate((positionMS - SharedData::skylightingSettings.PosOffset.xyz) / ARRAY_SIZE + .5);
		float3 dists = min(uvw, 1 - uvw);
		float edgeDist = min(dists.x, min(dists.y, dists.z));
		return saturate(edgeDist / FADE_MARGIN);
	}

	/** @brief Fade-out over the probe volume's horizontal edges only, for samples whose height is clamped by ClampToArrayHeight. */
	float GetHorizontalFadeOutFactor(float3 positionMS)
	{
		return GetFadeOutFactor(float3(positionMS.xy, SharedData::skylightingSettings.PosOffset.z));
	}

	/** @brief Clamps the height inside the fade margin, so geometry above or below the probe volume reuses converged layers instead of reading as unoccluded. */
	float3 ClampToArrayHeight(float3 positionMS)
	{
		const float halfHeight = ARRAY_SIZE.z * (0.5 - FADE_MARGIN);
		const float centreZ = SharedData::skylightingSettings.PosOffset.z;
		positionMS.z = clamp(positionMS.z, centreZ - halfHeight, centreZ + halfHeight);
		return positionMS;
	}

	float MixDiffuse(float visibility)
	{
		return lerp(SharedData::skylightingSettings.MinDiffuseVisibility, 1.0, visibility);
	}

	float MixSpecular(float visibility)
	{
		return lerp(SharedData::skylightingSettings.MinSpecularVisibility, 1.0, visibility);
	}

	float CosineLobeVisibility(sh2 skylightingSH, float3 normal, float fadeOutFactor)
	{
		float visibility = SphericalHarmonics::FuncProductIntegral(skylightingSH, SphericalHarmonics::EvaluateCosineLobe(normal)) / Math::PI;
		return lerp(1.0, saturate(visibility), fadeOutFactor);
	}

	float EvaluateDiffuse(sh2 skylightingSH, float3 normal, float fadeOutFactor = 1.0)
	{
		return MixDiffuse(CosineLobeVisibility(skylightingSH, normal, fadeOutFactor));
	}

	float EvaluateVisibility(sh2 skylightingSH, float fadeOutFactor = 1.0)
	{
		return MixSpecular(CosineLobeVisibility(skylightingSH, float3(0, 0, 1), fadeOutFactor));
	}

	float EvaluateSpecular(sh2 skylightingSH, sh2 specularLobe, float fadeOutFactor = 1.0)
	{
		float visibility = SphericalHarmonics::FuncProductIntegral(skylightingSH, specularLobe);
		visibility = lerp(1.0, saturate(visibility), fadeOutFactor);
		return MixSpecular(visibility);
	}

#if defined(PSHADER)
	void ApplySkylighting(inout float3 diffuseColor, inout float3 directionalAmbientColor, float3 albedo, float skylightingDiffuse)
	{
		float maxScale = 1.0;
		if (directionalAmbientColor.x > 0.0)
			maxScale = min(maxScale, diffuseColor.x / directionalAmbientColor.x);
		if (directionalAmbientColor.y > 0.0)
			maxScale = min(maxScale, diffuseColor.y / directionalAmbientColor.y);
		if (directionalAmbientColor.z > 0.0)
			maxScale = min(maxScale, diffuseColor.z / directionalAmbientColor.z);
		directionalAmbientColor *= maxScale;

		diffuseColor = max(0.0, diffuseColor - directionalAmbientColor);

		float3 multiBounceSkylighting = MultiBounceAO(albedo, skylightingDiffuse);
		directionalAmbientColor = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColor, multiBounceSkylighting);

		diffuseColor += directionalAmbientColor;
	}
#endif

#if defined(PSHADER) || defined(SKYLIGHTING_PROBE_REGISTER)
	sh2 SampleWithOrigin(float3 positionMS, float3 normalWS, float3 positionOffset, uint3 arrayOrigin
#	if defined(SKYLIGHTING_SHADOW_VIS)
		,
		out float shadowVisibility, bool sampleShadowVisibility = true
#	endif
	)
	{
		sh2 scaledUnitSH = UNIT_SH / 1e-10;

#	if defined(SKYLIGHTING_SHADOW_VIS)
		shadowVisibility = 1.0;
#	endif

		if (SharedData::InInterior)
			return scaledUnitSH;

		positionMS.xyz += normalWS * CELL_SIZE * 0.5;  // Receiver normal bias

		float3 positionMSAdjusted = positionMS - positionOffset;
		float3 uvw = positionMSAdjusted / ARRAY_SIZE + .5;

		if (any(uvw < 0) || any(uvw > 1))
			return scaledUnitSH;

#	if defined(SKYLIGHTING_COVERAGE)
		float receiverOccluderDepth = 0.0;
		// A roof must clear the receiver by a cell; closer zenith texels are the receiver's own surface (bulging rock faces)
		const float roofMinDepth = CELL_SIZE.z * abs(SharedData::skylightingSettings.ZenithViewProj[2][2]);
		const float receiverCoverFrac = SampleZenithCoverageSmooth(SkylightingZenithDepth, positionMS, roofMinDepth, receiverOccluderDepth);
#	endif

		float3 cellVxCoord = uvw * ARRAY_DIM;
		int3 cell000 = floor(cellVxCoord - 0.5);
		float3 trilinearPos = cellVxCoord - 0.5 - cell000;

		sh2 shSum = 0;
		float shWsum = 0;
#	if defined(SKYLIGHTING_SHADOW_VIS)
		float shadowSum = 0;
		float shadowWsum = 0;
#	endif

		[unroll] for (int i = 0; i < 2; i++)
			[unroll] for (int j = 0; j < 2; j++)
				[unroll] for (int k = 0; k < 2; k++)
		{
			int3 cellOffset = int3(i, j, k);
			int3 cellID = cell000 + cellOffset;

			// cellCentreMS - positionMSAdjusted == probeOffset * CELL_SIZE, and CELL_SIZE is the same on every axis.
			float3 probeOffset = cellOffset - trilinearPos;
			float3 trilinearWeights = 1 - abs(probeOffset);
			bool inGrid = all(cellID >= 0) && all((uint3)cellID < ARRAY_DIM);
			float triW = inGrid ? trilinearWeights.x * trilinearWeights.y * trilinearWeights.z : 0;

			uint3 cellTexID = (cellID + arrayOrigin) % ARRAY_DIM;

			// https://handmade.network/p/75/monter/blog/p/7288-engine_work__global_illumination_with_irradiance_probes
			// Hard tangent check: a wrapped weight lets probes across thin occluders (roofs) leak the probe grid in.
			float tangentWeight = saturate(dot(probeOffset, normalWS) * rsqrt(max(dot(probeOffset, probeOffset), EPSILON_LENGTH_SQ))) + MIN_TANGENT_WEIGHT;
#	if defined(SKYLIGHTING_COVERAGE)
			// An open probe above the occluder covering the receiver sees sky through that roof; open probes below it are beside the receiver
			// Nested so uncovered receivers skip the coverage load
			[branch] if (receiverCoverFrac > 1e-4)
			{
				[branch] if (SkylightingProbeCoverage[cellTexID] == COVERAGE_OPEN)
				{
					float3 cellCentreMS = (cellID + 0.5 - ARRAY_DIM / 2) * CELL_SIZE;
					float probeDepth = ZenithProject(cellCentreMS + positionOffset).z;
					float probeAboveRoof = 1.0 - smoothstep(-roofMinDepth * 0.25, roofMinDepth * 0.25, probeDepth - receiverOccluderDepth);
					tangentWeight = lerp(tangentWeight, MIN_TANGENT_WEIGHT, receiverCoverFrac * probeAboveRoof);
				}
			}
#	endif
			float shW = triW * tangentWeight;
			shSum = SphericalHarmonics::Add(shSum, SphericalHarmonics::Scale(SkylightingProbeArray[cellTexID], shW));
			shWsum += shW;

#	if defined(SKYLIGHTING_SHADOW_VIS)
			[branch] if (sampleShadowVisibility)
			{
				shadowSum += ShadowVisibilityProbeArray[cellTexID] * triW;
				shadowWsum += triW;
			}
#	endif
		}

#	if defined(SKYLIGHTING_SHADOW_VIS)
		float3 fadeUVW = saturate(uvw);
		float3 dists = min(fadeUVW, 1 - fadeUVW);
		float edgeDist = min(dists.x, min(dists.y, dists.z));
		float fadeOut = saturate(edgeDist / FADE_MARGIN);
		shadowVisibility = lerp(1.0, shadowSum / max(shadowWsum, EPSILON_WEIGHT_SUM), fadeOut);
#	endif

		return SphericalHarmonics::Scale(shSum, rcp(shWsum + EPSILON_WEIGHT_SUM));
	}

	sh2 Sample(float3 positionMS, float3 normalWS
#	if defined(SKYLIGHTING_SHADOW_VIS)
		,
		out float shadowVisibility, bool sampleShadowVisibility = true
#	endif
	)
	{
		return SampleWithOrigin(positionMS, normalWS, SharedData::skylightingSettings.PosOffset.xyz, SharedData::skylightingSettings.ArrayOrigin.xyz
#	if defined(SKYLIGHTING_SHADOW_VIS)
			,
			shadowVisibility, sampleShadowVisibility
#	endif
		);
	}

	float GetSkylightingDiffuse(sh2 skylightingSH, float3 positionMS, float3 evalNormal, float vertexAO = 1.0)
	{
		if (SharedData::InInterior)
			return 1.0;

		float3 candidateNormal = float3(evalNormal.xy, max(0.0, evalNormal.z));
		float3 biasedNormal = dot(candidateNormal, candidateNormal) > 1e-6 ? normalize(candidateNormal) : float3(0, 0, 1);
		float fadeOutFactor = GetFadeOutFactor(positionMS);
		float skylightingDiffuse = EvaluateDiffuse(skylightingSH, biasedNormal, fadeOutFactor);

		return saturate(skylightingDiffuse / max(vertexAO, EPSILON_DIVISION));
	}

	sh2 SampleNoBias(float3 positionMS)
	{
		sh2 scaledUnitSH = UNIT_SH / 1e-10;

		if (SharedData::InInterior)
			return scaledUnitSH;

		float3 positionMSAdjusted = positionMS - SharedData::skylightingSettings.PosOffset.xyz;
		float3 uvw = positionMSAdjusted / ARRAY_SIZE + .5;

		if (any(uvw < 0) || any(uvw > 1))
			return scaledUnitSH;

		float3 cellVxCoord = uvw * ARRAY_DIM;
		int3 cell000 = floor(cellVxCoord - 0.5);
		float3 trilinearPos = cellVxCoord - 0.5 - cell000;

		sh2 sum = 0;
		float wsum = 0;
		[unroll] for (int i = 0; i < 2; i++)
			[unroll] for (int j = 0; j < 2; j++)
				[unroll] for (int k = 0; k < 2; k++)
		{
			int3 offset = int3(i, j, k);
			int3 cellID = cell000 + offset;

			if (any(cellID < 0) || any((uint3)cellID >= ARRAY_DIM))
				continue;

			float3 trilinearWeights = 1 - abs(offset - trilinearPos);
			float w = trilinearWeights.x * trilinearWeights.y * trilinearWeights.z;

			uint3 cellTexID = (cellID + SharedData::skylightingSettings.ArrayOrigin.xyz) % ARRAY_DIM;
			sum = SphericalHarmonics::Add(sum, SphericalHarmonics::Scale(SkylightingProbeArray[cellTexID], w));
			wsum += w;
		}

		return SphericalHarmonics::Scale(sum, rcp(wsum + EPSILON_WEIGHT_SUM));
	}

	/** @brief Returns skylightingSH, re-sampled at the clamped height when positionMS lies above or below the probe volume. */
	sh2 SampleSpecular(sh2 skylightingSH, float3 positionMS)
	{
		const float3 clampedMS = ClampToArrayHeight(positionMS);
		sh2 specularSH = skylightingSH;
		[branch] if (clampedMS.z != positionMS.z)
			specularSH = SampleNoBias(clampedMS);
		return specularSH;
	}
#endif
}

#endif
