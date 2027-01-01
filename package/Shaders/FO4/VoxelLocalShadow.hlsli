// SPDX-License-Identifier: GPL-3.0-only
// Phase B Interior Light Overhaul: Soft 3D Voxel Cone Shadows for unshadowed local lights.
// Consumes GlobalIllumination's event-driven 3-mip toroidal R8_UNORM solid density volumes
// (C0: 0.15 m / 19.2 m cube, C1: 0.30 m / 38.4 m cube) via hardware trilinear WRAP sampling
// (0.00 ms/frame steady-state maintenance, 0 extra shadow-map draw calls, zero dither noise).
// Reference: Crassin et al. (2011) "Interactive Indirect Illumination Using Voxel Cone Tracing" §6.

#ifndef FO4_VOXEL_LOCAL_SHADOW_HLSLI
#define FO4_VOXEL_LOCAL_SHADOW_HLSLI

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "FO4/FO4SharedData.hlsli"

namespace FO4VoxelLocalShadow
{
	Texture3D<float> GIVoxelDensityC0 : register(t124);
	Texture3D<float> GIVoxelDensityC1 : register(t125);
	SamplerState GIVoxelWrapSampler : register(s12);
#ifdef RAY_TRACING
	// Phase D2a DXR 1.1 Per-Light Local Shadows: 4-slot exact integer light-ID tag map + denoised visibility.
	Texture2D<uint4> RtLocalShadowTags : register(t62);
	Texture2D<unorm float4> RtLocalShadowVis : register(t63);
#endif

	bool IsRtLocalShadowActive()
	{
#ifdef RAY_TRACING
		return (asuint(FO4SharedData::RTParams0.w) & 2u) != 0u && FO4SharedData::RTParams0.y > 1e-4;
#else
		return false;
#endif
	}

	bool IsActive()
	{
		return IsRtLocalShadowActive() ||
		       ((asuint(FO4SharedData::GIParams.w) & 128u) != 0u && FO4SharedData::GIInteriorParams.z > 1e-4);
	}

	float3 ViewToAbsWorld(float3 a_posView)
	{
		return mul(FrameBuffer::CameraViewInverse, float4(a_posView, 1.0)).xyz + FrameBuffer::CameraPosAdjust.xyz;
	}

	float3 ViewNormalToWorld(float3 a_normalView)
	{
		return normalize(mul((float3x3)FrameBuffer::CameraViewInverse, a_normalView));
	}

	float3 ReconstructTiledPosView(uint2 a_pixel, float a_depth, float4x4 a_clipToView, float2 a_invDims)
	{
		const float linDepth = a_depth * 1.01 - 0.01;
		float2 uv = (float2)a_pixel * a_invDims;
		uv.y = 1.0 - uv.y;
		const float4 projected = float4(uv * 2.0 - 1.0, linDepth, 1.0);
		float4 posH;
		posH.x = dot(a_clipToView[0], projected);
		posH.y = dot(a_clipToView[1], projected);
		posH.z = dot(a_clipToView[2], projected);
		posH.w = dot(a_clipToView[3], projected);
		return posH.xyz / posH.w;
	}

	// Reconstructs smooth geometric face normal from 4-neighbor depth taps using minimum-depth-jump
	// one-sided differences. Eliminates bumpy normal-map wobble in ray startWS (which otherwise carves
	// jagged self-shadow cracks on rock/brick walls) while never straddling foreground silhouettes.
	float3 ReconstructTiledGeoNormalWS(
		Texture2D<float4> a_depthTex,
		uint2 a_pixel,
		float a_centerDepth,
		float3 a_posView,
		float3 a_shadingNormalView,
		float4x4 a_clipToView,
		float2 a_invDims)
	{
		uint texW, texH;
		a_depthTex.GetDimensions(texW, texH);
		const uint2 maxPx = uint2(max(texW, 1u) - 1u, max(texH, 1u) - 1u);

		const uint2 pxL = uint2(a_pixel.x > 0u ? a_pixel.x - 1u : 0u, a_pixel.y);
		const uint2 pxR = uint2(min(a_pixel.x + 1u, maxPx.x), a_pixel.y);
		const uint2 pxU = uint2(a_pixel.x, a_pixel.y > 0u ? a_pixel.y - 1u : 0u);
		const uint2 pxD = uint2(a_pixel.x, min(a_pixel.y + 1u, maxPx.y));

		const float dL = a_depthTex.Load(uint3(pxL, 0)).x;
		const float dR = a_depthTex.Load(uint3(pxR, 0)).x;
		const float dU = a_depthTex.Load(uint3(pxU, 0)).x;
		const float dD = a_depthTex.Load(uint3(pxD, 0)).x;

		const bool vL = (a_pixel.x > 0u) && (dL > 0.01) && (dL < 0.99999);
		const bool vR = (a_pixel.x < maxPx.x) && (dR > 0.01) && (dR < 0.99999);
		const bool vU = (a_pixel.y > 0u) && (dU > 0.01) && (dU < 0.99999);
		const bool vD = (a_pixel.y < maxPx.y) && (dD > 0.01) && (dD < 0.99999);

		if ((vL || vR) && (vU || vD)) {
			const bool useR = vR && (!vL || abs(dR - a_centerDepth) <= abs(a_centerDepth - dL));
			const bool useD = vD && (!vU || abs(dD - a_centerDepth) <= abs(a_centerDepth - dU));

			const float3 pX = ReconstructTiledPosView(useR ? pxR : pxL, useR ? dR : dL, a_clipToView, a_invDims);
			const float3 pY = ReconstructTiledPosView(useD ? pxD : pxU, useD ? dD : dU, a_clipToView, a_invDims);
			const float3 dPdx = useR ? (pX - a_posView) : (a_posView - pX);
			const float3 dPdy = useD ? (pY - a_posView) : (a_posView - pY);

			const float maxStep = max(25.0, abs(a_posView.z) * 0.06);
			const float maxStepSq = maxStep * maxStep;
			if (dot(dPdx, dPdx) < maxStepSq && dot(dPdy, dPdy) < maxStepSq) {
				float3 geoN = cross(dPdy, dPdx);
				const float lenSq = dot(geoN, geoN);
				if (lenSq > 1e-8) {
					geoN *= rsqrt(lenSq);
					if (dot(geoN, a_shadingNormalView) < 0.0)
						geoN = -geoN;
					if (dot(geoN, a_shadingNormalView) > 0.25)
						return ViewNormalToWorld(geoN);
				}
			}
		}
		return ViewNormalToWorld(a_shadingNormalView);
	}

#ifndef DFTILEDLIGHTING_VARIANT
	// Pixel-shader geometric face normal via screen-space derivatives (used by DFLight raster path).
	float3 ReconstructPSGeoNormalWS(float3 a_posView, float3 a_shadingNormalView)
	{
		const float3 dPdx = ddx_fine(a_posView);
		const float3 dPdy = ddy_fine(a_posView);
		const float maxStep = max(25.0, abs(a_posView.z) * 0.06);
		const float maxStepSq = maxStep * maxStep;
		if (dot(dPdx, dPdx) < maxStepSq && dot(dPdy, dPdy) < maxStepSq) {
			float3 geoN = cross(dPdy, dPdx);
			const float lenSq = dot(geoN, geoN);
			if (lenSq > 1e-8) {
				geoN *= rsqrt(lenSq);
				if (dot(geoN, a_shadingNormalView) < 0.0)
					geoN = -geoN;
				if (dot(geoN, a_shadingNormalView) > 0.25)
					return ViewNormalToWorld(geoN);
			}
		}
		return ViewNormalToWorld(a_shadingNormalView);
	}
#endif

	float ChebyshevDist(float3 a_delta)
	{
		const float3 a = abs(a_delta);
		return max(a.x, max(a.y, a.z));
	}

	// Traces one soft volumetric cone from a shaded receiver toward a local light using voxel-scaled
	// receiver offset and lamp fixture clearance (Crassin et al. 2011 §6).
	// When a_allowC0 is true, samples C0 inside its camera-continuous safe core and smoothly hands off
	// mid-ray into C1 before reaching C0's outer brick-scroll slab. When false, starts with C1-scaled
	// clearance so coarse 0.30 m C1 voxels never self-shadow receivers or lamp housings.
	float TraceCascade(
		float3 a_posWS,
		float3 a_normalWS,
		float3 a_dir,
		float a_dist,
		float a_coneTan,
		float3 a_camPos,
		float a_voxC0,
		float a_invC0Extent,
		float3 a_c0SafeMin,
		float3 a_c0SafeMax,
		float a_voxC1,
		float a_invC1Extent,
		float3 a_c1SafeMin,
		float3 a_c1SafeMax,
		bool a_allowC0)
	{
		const float startVox = a_allowC0 ? a_voxC0 : a_voxC1;
		// Lamp fixture housing clearance scales with the starting cascade voxel size so neither C0 (0.15 m)
		// nor C1 (0.30 m) self-occludes ceiling/wall housings around the bulb.
		const float bulbClearance = max(2.6 * startVox, 0.42 * 70.0);
		const float maxDist = a_dist - bulbClearance;
		if (maxDist <= 0.65 * startVox)
			return 1.0;

		// Receiver offset clears the surface's own rasterized voxel and trilinear filter footprint
		// cleanly in the active cascade (prevents C1 self-shadowing cliff outside C0).
		const float3 startWS = a_posWS + a_normalWS * (1.25 * startVox) + a_dir * (0.65 * startVox);
		const float marchLimit = maxDist - 0.65 * startVox;
		if (marchLimit <= 0.0)
			return 1.0;

		// Camera-continuous C0 mid-ray handoff radii (strictly inside [c0Min + 6*voxC0, c0Max - 6*voxC0],
		// immune to 4-voxel brick-origin snapping and freshly scrolled-in dirty slabs).
		const float c0RayBlendStart = 46.0 * a_voxC0;
		const float c0RayBlendEnd = 54.0 * a_voxC0;

		float occlusion = 0.0;
		float t = 0.0;

		[loop] for (uint stepIdx = 0u; stepIdx < 16u; ++stepIdx)
		{
			const float rem = marchLimit - t;
			if (rem <= 1e-3 || occlusion >= 0.96)
				break;

			const float3 pProbe = startWS + a_dir * t;
			const bool inC1Bounds = all(pProbe >= a_c1SafeMin) && all(pProbe <= a_c1SafeMax);
			if (!inC1Bounds)
				break;

			float stepWC0 = 0.0;
			if (a_allowC0 && all(pProbe >= a_c0SafeMin) && all(pProbe <= a_c0SafeMax)) {
				const float probeCamDist = ChebyshevDist(pProbe - a_camPos);
				stepWC0 = 1.0 - smoothstep(c0RayBlendStart, c0RayBlendEnd, probeCamDist);
			}

			const float vox = lerp(a_voxC1, a_voxC0, stepWC0);
			// Nyquist minimum aperture for conservative-rasterized binary voxels (2.0 * vox -> Mip >= 1.0):
			// eliminates blocky 15 cm raw Mip-0 voxel silhouettes on close props while preserving 1-voxel wall
			// light-tightness via CS_BuildDensityMips's 1.35x Mip1 wall opacity preservation.
			const float diameter = max(2.0 * vox, (t + 2.0 * vox) * (2.0 * a_coneTan));
			const float rawStepLen = clamp(diameter * 0.50, 0.85 * vox, 2.5 * vox);
			// Clamp final step to exact remaining distance before bulbClearance so optical depth is C0-continuous
			// as marchLimit -> 0+ and never overshoots into the lamp fixture housing.
			const float stepLen = min(rawStepLen, rem);
			const float tMid = t + 0.5 * stepLen;
			const float3 pSample = startWS + a_dir * tMid;

			float occ = 0.0;
			if (stepWC0 >= 0.999) {
				const float mip0 = clamp(log2(diameter / a_voxC0), 1.0, 2.0);
				occ = GIVoxelDensityC0.SampleLevel(GIVoxelWrapSampler, pSample * a_invC0Extent, mip0);
			} else if (stepWC0 <= 0.001) {
				const float mip1 = clamp(log2(diameter / a_voxC1), 1.0, 2.0);
				occ = GIVoxelDensityC1.SampleLevel(GIVoxelWrapSampler, pSample * a_invC1Extent, mip1);
			} else {
				const float mip0 = clamp(log2(diameter / a_voxC0), 1.0, 2.0);
				const float mip1 = clamp(log2(diameter / a_voxC1), 1.0, 2.0);
				const float occ0 = GIVoxelDensityC0.SampleLevel(GIVoxelWrapSampler, pSample * a_invC0Extent, mip0);
				const float occ1 = GIVoxelDensityC1.SampleLevel(GIVoxelWrapSampler, pSample * a_invC1Extent, mip1);
				occ = lerp(occ1, occ0, stepWC0);
			}

			// Near-surface contact handoff (< 2.5 * startVox ~= 0.38 m in C0): inside conservative voxelization
			// uncertainty, hand fine crevices to pixel-accurate ScreenSpaceGI so touching props never carve
			// pitch-black craters into adjacent walls; real walls/pillars beyond 0.38 m keep full occlusion.
			const float contactRamp = smoothstep(0.0, 2.5 * startVox, tMid);
			// Front-to-back optical opacity accumulation (Crassin 2011).
			const float alpha = saturate(occ * contactRamp * (1.50 * (stepLen / max(diameter, vox))));
			occlusion += (1.0 - occlusion) * alpha;
			t += stepLen;
		}

		return saturate(1.0 - smoothstep(0.10, 0.92, occlusion));
	}

	// Evaluates soft volumetric cone visibility [0..1] between a shaded surface point and an unshadowed local light.
	// Uses continuous camera-centered C0->C1 crossfade (5.7-8.1 m) and C1->unshadowed fadeout (12.0-16.2 m)
	// so walking or orbiting the camera across toroidal brick-scroll boundaries never pops shadows or specular.
	float Evaluate(float3 a_posWS, float3 a_normalWS, float3 a_lightPosWS)
	{
		const float strength = FO4SharedData::GIInteriorParams.z;
		if (strength <= 1e-4)
			return 1.0;

		const float voxC0 = FO4SharedData::GIVoxelC0OriginAndSize.w;
		const float voxC1 = FO4SharedData::GIVoxelC1OriginAndSize.w;
		if (voxC0 <= 1e-3 || voxC1 <= 1e-3)
			return 1.0;

		const float3 camPos = FrameBuffer::CameraPosAdjust.xyz;
		const float receiverCamDist = ChebyshevDist(a_posWS - camPos);

		// Worst-case camera-centered safe radius inside [cMin + 6*vox, cMax - 6*vox] is 54*vox
		// (clears both the 4-voxel brick-scroll slab and 2-voxel trilinear filter border on all 6 faces).
		const float fadeC1 = 1.0 - smoothstep(40.0 * voxC1, 54.0 * voxC1, receiverCamDist);
		if (fadeC1 <= 1e-4)
			return 1.0;

		const float3 toLight = a_lightPosWS - a_posWS;
		const float distSq = dot(toLight, toLight);
		const float minClearance = max(2.6 * voxC0, 0.42 * 70.0);
		if (distSq <= minClearance * minClearance)
			return 1.0;

		const float dist = sqrt(distSq);
		const float3 dir = toLight / dist;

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

		// Camera-continuous C0->C1 crossfade (38..54 * voxC0 = 5.7..8.1 m indoors): eliminates both
		// the hard C0/C1 resolution boundary and 0.60 m toroidal brick-scroll snap pops.
		const float wC0 = 1.0 - smoothstep(38.0 * voxC0, 54.0 * voxC0, receiverCamDist);

		float vis = 1.0;
		[branch] if (wC0 >= 0.999)
		{
			vis = TraceCascade(a_posWS, a_normalWS, dir, dist, coneTan, camPos,
				voxC0, invC0Extent, c0SafeMin, c0SafeMax,
				voxC1, invC1Extent, c1SafeMin, c1SafeMax, true);
		}
		else[branch] if (wC0 <= 0.001)
		{
			vis = TraceCascade(a_posWS, a_normalWS, dir, dist, coneTan, camPos,
				voxC0, invC0Extent, c0SafeMin, c0SafeMax,
				voxC1, invC1Extent, c1SafeMin, c1SafeMax, false);
		}
		else
		{
			const float visC0 = TraceCascade(a_posWS, a_normalWS, dir, dist, coneTan, camPos,
				voxC0, invC0Extent, c0SafeMin, c0SafeMax,
				voxC1, invC1Extent, c1SafeMin, c1SafeMax, true);
			const float visC1 = TraceCascade(a_posWS, a_normalWS, dir, dist, coneTan, camPos,
				voxC0, invC0Extent, c0SafeMin, c0SafeMax,
				voxC1, invC1Extent, c1SafeMin, c1SafeMax, false);
			vis = lerp(visC1, visC0, wC0);
		}

		return lerp(1.0, vis, strength * fadeC1);
	}

	// Phase D2a: Exact per-light hardware RT local shadow lookup via 16-bit integer light ID (LightData::pad1),
	// seamlessly falling back to D3D11 3D voxel cones whenever DXR local shadows are disabled.
	float EvaluateWithRt(float2 a_pixelPos, uint a_rtLightId, float3 a_posWS, float3 a_normalWS, float3 a_lightPosWS)
	{
#ifdef RAY_TRACING
		[branch] if (IsRtLocalShadowActive())
		{
			if (a_rtLightId == 0u)
				return 1.0;
			uint2 dims;
			RtLocalShadowTags.GetDimensions(dims.x, dims.y);
			if (any(dims == 0u))
				return 1.0;
			const float2 renderDim = max(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy, float2(1.0, 1.0));
			const int2 maxRenderPx = max(int2(round(renderDim)) - 1, int2(0, 0));
			const bool halfRes = (asuint(FO4SharedData::RTParams0.w) & 32u) != 0u;
			if (!halfRes) {
				const int2 baseCoord = clamp(int2(a_pixelPos), int2(0, 0), min(int2(dims) - 1, maxRenderPx));
				const uint4 tags = RtLocalShadowTags.Load(int3(baseCoord, 0));
				const float4 vis = RtLocalShadowVis.Load(int3(baseCoord, 0));
				if (tags.x == a_rtLightId)
					return lerp(1.0, vis.x, FO4SharedData::RTParams0.y);
				if (tags.y == a_rtLightId)
					return lerp(1.0, vis.y, FO4SharedData::RTParams0.y);
				if (tags.z == a_rtLightId)
					return lerp(1.0, vis.z, FO4SharedData::RTParams0.y);
				if (tags.w == a_rtLightId)
					return lerp(1.0, vis.w, FO4SharedData::RTParams0.y);
				return 1.0;
			}
			// Half-res: depth-aware 2x2 bilateral tag-matched upsampling clamped strictly to activeHalf - 1!
			const int2 activeHalf = min(int2(dims), max(int2(ceil(renderDim * 0.5)), int2(1, 1)));
			const int2 maxHalfPx = activeHalf - 1;
			const int2 centerFullPx = clamp(int2(a_pixelPos), int2(0, 0), maxRenderPx);
			const float centerLin = SharedData::GetScreenDepth(SharedData::DepthTexture.Load(int3(centerFullPx, 0)).x);
			const float invSigma = -1.44269504 / max(0.045 * centerLin, 3.5);

			const float2 samplePos = (a_pixelPos - 0.5) * 0.5;
			const int2 baseCoord = int2(floor(samplePos));
			const float2 f = saturate(samplePos - float2(baseCoord));
			float visSum = 0.0;
			float wSum = 0.0;
			float fallbackVisSum = 0.0;
			float fallbackWSum = 0.0;
			[unroll] for (int dy = 0; dy <= 1; ++dy)
			{
				[unroll] for (int dx = 0; dx <= 1; ++dx)
				{
					const int2 c = clamp(baseCoord + int2(dx, dy), int2(0, 0), maxHalfPx);
					const uint4 tags = RtLocalShadowTags.Load(int3(c, 0));
					const float4 vis = RtLocalShadowVis.Load(int3(c, 0));
					float mv = -1.0;
					if (tags.x == a_rtLightId)
						mv = vis.x;
					else if (tags.y == a_rtLightId)
						mv = vis.y;
					else if (tags.z == a_rtLightId)
						mv = vis.z;
					else if (tags.w == a_rtLightId)
						mv = vis.w;
					if (mv >= 0.0) {
						const float wb = ((dx == 0) ? (1.0 - f.x) : f.x) * ((dy == 0) ? (1.0 - f.y) : f.y);
						fallbackVisSum += mv * wb;
						fallbackWSum += wb;
						const int2 tapFullPx = min(c * 2, maxRenderPx);
						const float tapLin = SharedData::GetScreenDepth(SharedData::DepthTexture.Load(int3(tapFullPx, 0)).x);
						const float wd = exp2(abs(tapLin - centerLin) * invSigma);
						const float w = wb * wd;
						visSum += mv * w;
						wSum += w;
					}
				}
			}
			if (wSum > 1e-4)
				return lerp(1.0, visSum / wSum, FO4SharedData::RTParams0.y);
			if (fallbackWSum > 1e-4)
				return lerp(1.0, fallbackVisSum / fallbackWSum, FO4SharedData::RTParams0.y);
			return 1.0;
		}
#endif
		return Evaluate(a_posWS, a_normalWS, a_lightPosWS);
	}
}
#endif
