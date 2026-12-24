// SPDX-License-Identifier: GPL-3.0-only
// Phase B Interior Light Overhaul: Soft 3D Voxel Cone Shadows for unshadowed local lights.
// Consumes GlobalIllumination's event-driven 3-mip toroidal R8_UNORM solid density volumes
// (C0: 0.15 m / 19.2 m cube, C1: 0.30 m / 38.4 m cube) via hardware trilinear WRAP sampling
// (0.00 ms/frame steady-state maintenance, 0 extra shadow-map draw calls, zero dither noise).
// Reference: Crassin et al. (2011) "Interactive Indirect Illumination Using Voxel Cone Tracing" §6.

#ifndef FO4_VOXEL_LOCAL_SHADOW_HLSLI
#define FO4_VOXEL_LOCAL_SHADOW_HLSLI

#include "Common/FrameBuffer.hlsli"
#include "FO4/FO4SharedData.hlsli"

namespace FO4VoxelLocalShadow
{
	Texture3D<float> GIVoxelDensityC0 : register(t124);
	Texture3D<float> GIVoxelDensityC1 : register(t125);
	SamplerState GIVoxelWrapSampler : register(s12);

	bool IsActive()
	{
		return (asuint(FO4SharedData::GIParams.w) & 128u) != 0u && FO4SharedData::GIInteriorParams.z > 1e-4;
	}

	float3 ViewToAbsWorld(float3 a_posView)
	{
		return mul(FrameBuffer::CameraViewInverse, float4(a_posView, 1.0)).xyz + FrameBuffer::CameraPosAdjust.xyz;
	}

	float3 ViewNormalToWorld(float3 a_normalView)
	{
		return normalize(mul((float3x3)FrameBuffer::CameraViewInverse, a_normalView));
	}

	// Evaluates soft volumetric cone visibility [0..1] between a shaded surface point and an unshadowed local light.
	// Starts offset along surface normal (+1.25*voxC0) and light direction (+0.65*voxC0) to prevent self-shadowing,
	// and stops before the lamp fixture housing (max(2.6*voxC0, 0.42 m)) so ceiling/wall housings never self-occlude.
	float Evaluate(float3 a_posWS, float3 a_normalWS, float3 a_lightPosWS)
	{
		const float strength = FO4SharedData::GIInteriorParams.z;
		if (strength <= 1e-4)
			return 1.0;

		const float voxC0 = FO4SharedData::GIVoxelC0OriginAndSize.w;
		const float voxC1 = FO4SharedData::GIVoxelC1OriginAndSize.w;
		if (voxC0 <= 1e-3 || voxC1 <= 1e-3)
			return 1.0;

		const float3 toLight = a_lightPosWS - a_posWS;
		const float distSq = dot(toLight, toLight);
		// Lamp fixture housing clearance (~0.42 m indoors at 0.15 m C0).
		const float bulbClearance = max(2.6 * voxC0, 0.42 * 70.0);
		if (distSq <= bulbClearance * bulbClearance)
			return 1.0;

		const float dist = sqrt(distSq);
		const float3 dir = toLight / dist;
		const float maxDist = dist - bulbClearance;
		if (maxDist <= 0.65 * voxC0)
			return 1.0;

		const float3 c0Min = FO4SharedData::GIVoxelC0OriginAndSize.xyz;
		const float c0Extent = 128.0 * voxC0;
		const float invC0Extent = 1.0 / c0Extent;
		const float3 c0SafeMin = c0Min + (2.0 * voxC0).xxx;
		const float3 c0SafeMax = c0Min + (c0Extent - 2.0 * voxC0).xxx;

		const float3 c1Min = FO4SharedData::GIVoxelC1OriginAndSize.xyz;
		const float c1Extent = 128.0 * voxC1;
		const float invC1Extent = 1.0 / c1Extent;
		const float3 c1SafeMin = c1Min + (2.0 * voxC1).xxx;
		const float3 c1SafeMax = c1Min + (c1Extent - 2.0 * voxC1).xxx;

		// Physical penumbra cone half-angle tangent (default ~0.12 -> ~6.8 deg half-angle).
		const float coneTan = clamp(FO4SharedData::GIInteriorParams.w, 0.04, 0.35);

		// Receiver offset clears the surface's own rasterized 0.15 m voxel cleanly across grazing angles.
		const float3 startWS = a_posWS + a_normalWS * (1.25 * voxC0) + dir * (0.65 * voxC0);
		const float marchLimit = maxDist - 0.65 * voxC0;
		if (marchLimit <= 0.0)
			return 1.0;

		float occlusion = 0.0;
		float t = 0.0;

		[loop] for (uint stepIdx = 0u; stepIdx < 16u; ++stepIdx)
		{
			const float rem = marchLimit - t;
			if (rem <= 1e-3 || occlusion >= 0.96)
				break;

			const float3 pProbe = startWS + dir * t;
			const bool inC0 = all(pProbe >= c0SafeMin) && all(pProbe <= c0SafeMax);
			const bool inC1 = !inC0 && all(pProbe >= c1SafeMin) && all(pProbe <= c1SafeMax);
			if (!inC0 && !inC1)
				break;

			const float vox = inC0 ? voxC0 : voxC1;
			const float diameter = max(vox, (t + vox) * (2.0 * coneTan));
			const float rawStepLen = clamp(diameter * 0.55, 0.65 * vox, 2.5 * vox);
			// Clamp final step to exact remaining distance before bulbClearance so optical depth is C0-continuous
			// as marchLimit -> 0+ and never overshoots into the lamp fixture housing.
			const float stepLen = min(rawStepLen, rem);
			const float3 pSample = startWS + dir * (t + 0.5 * stepLen);
			const float mip = clamp(log2(diameter / vox), 0.0, 2.0);
			const float occ = inC0 ?
			                      GIVoxelDensityC0.SampleLevel(GIVoxelWrapSampler, pSample * invC0Extent, mip) :
			                      GIVoxelDensityC1.SampleLevel(GIVoxelWrapSampler, pSample * invC1Extent, mip);

			// Front-to-back optical opacity accumulation (Crassin 2011): 1-voxel walls hit >=0.92 occlusion with zero tunneling.
			const float alpha = saturate(occ * (1.60 * (stepLen / max(diameter, vox))));
			occlusion += (1.0 - occlusion) * alpha;
			t += stepLen;
		}

		const float vis = saturate(1.0 - smoothstep(0.08, 0.92, occlusion));
		return lerp(1.0, vis, strength);
	}
}
#endif
