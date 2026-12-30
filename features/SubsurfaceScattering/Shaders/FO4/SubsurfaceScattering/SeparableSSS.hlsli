/**
 * Copyright (C) 2012 Jorge Jimenez (jorge@iryoku.com)
 * Copyright (C) 2012 Diego Gutierrez (diegog@unizar.es)
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *    1. Redistributions of source code must retain the above copyright notice,
 *       this list of conditions and the following disclaimer.
 *
 *    2. Redistributions in binary form must reproduce the following disclaimer
 *       in the documentation and/or other materials provided with the
 *       distribution:
 *
 *       "Uses Separable SSS. Copyright (C) 2012 by Jorge Jimenez and Diego
 *        Gutierrez."
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS ``AS
 * IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL COPYRIGHT HOLDERS OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 * The views and conclusions contained in the software and documentation are
 * those of the authors and should not be interpreted as representing official
 * policies, either expressed or implied, of the copyright holders.
 */

// FO4 copy of the shared SubsurfaceScattering/SeparableSSS.hlsli reflectance blur. Differences:
// - No per-pixel random rotation: it made the two passes a noisy, non-separable filter that only TAA hid.
//   At millimetre widths the 21 taps do not band, so the blur is deterministic again.
// - Both axes span the same world distance: the step used the vertical field of view for x as well, which
//   stretched the blur by the aspect ratio.
// - Taps off skin keep the center color, like taps across a depth gap, so hair and eyes do not bleed in.
// The kernel offsets are millimetres; the C++ scales the profile width so a tap at offset a lands a mm away.

#include "Common/Math.hlsli"

float4 SSSSBlurCS(
	float2 texcoord,
	float2 dir,
	float sssAmount,
	bool humanProfile)
{
	// texcoord is in DR-space UVs (coming from DTid / full buffer dim), so it already
	// addresses the rendered sub-rectangle of the texture. Non-DR UVs are derived for
	// eye-half detection during clamping.
	float2 texcoordNonDR = texcoord * FrameBuffer::DynamicResolutionParams2.xy;
	uint2 renderMax = max(uint2(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy), uint2(1u, 1u)) - 1u;

	// Input is already linear and albedo-free from the pre-pass (allocated at active render resolution).
	float4 colorM = ColorTexture[min(uint2(texcoord * SharedData::BufferDim.xy), renderMax)];

	if (sssAmount == 0)
		return colorM;

	// Fetch linear depth of current pixel:
	float depthM = DepthTexture.SampleLevel(PointSampler, texcoord, 0).r;
	depthM = SharedData::GetScreenDepth(depthM);

	float2 profile = humanProfile ? HumanProfile.xy : BaseProfile.xy;
	uint kernelOffset = humanProfile ? SSSS_N_SAMPLES : 0;

	// Accumulate center sample, multiplying it with its gaussian weight:
	float4 colorBlurred = colorM;
	colorBlurred.rgb *= Kernels[kernelOffset].rgb;

	// World-space width
	float distanceToProjectionWindow = 1.0 / tan(0.5 * radians(SSSS_FOVY));
	float scale = distanceToProjectionWindow / depthM;

	// Calculate the final step to fetch the surrounding pixels:
	float2 finalStep = scale * dir;
	// FO4: UV x spans the wider horizontal view, so a world distance covers fewer x UVs.
	finalStep.x *= SharedData::BufferDim.y * SharedData::BufferDim.z;
	finalStep *= sssAmount;
	finalStep *= profile.x;  // Modulate it using the profile
	// Scale the step into DR-UV space so blur width in rendered pixels stays consistent.
	finalStep *= FrameBuffer::DynamicResolutionParams1.xy;

	// Accumulate the other samples:
	for (uint i = kernelOffset + 1; i < kernelOffset + SSSS_N_SAMPLES; i++) {
		float2 offset = Kernels[i].a * finalStep;

		float2 sampleCoord = texcoord + offset;

		// Clamp to the DR-rendered region to avoid sampling outside it.
		sampleCoord = FrameBuffer::ClampDynamicResolutionAdjustedScreenPosition(sampleCoord, texcoordNonDR);

		uint2 samplePx = min(uint2(sampleCoord * SharedData::BufferDim.xy), renderMax);
		float3 color = ColorTexture[samplePx].rgb;

		float depth = DepthTexture.SampleLevel(PointSampler, sampleCoord, 0).r;
		depth = SharedData::GetScreenDepth(depth);

		// If the difference in depth is huge, or the tap is off skin, we lerp color back to "colorM":
		float s = saturate(profile.y * distanceToProjectionWindow * abs(depthM - depth));
		float offSkin = MaskTexture[samplePx].x > 0.0 ? 0.0 : 1.0;
		color = lerp(color, colorM.rgb, max(s * s, offSkin));

		// Accumulate:
		colorBlurred.rgb += Kernels[i].rgb * color.rgb;
	}

	return colorBlurred;
}
