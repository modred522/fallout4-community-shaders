// SPDX-License-Identifier: GPL-3.0-only
// Pure upper-hemisphere diffuse sky SH projection (UE 5.6 SkyLight bLowerHemisphereIsBlack = true).
// Used when World-Space Real-Time GI supplies physical ground/wall bounce so SkyIBLTexture carries
// pure 0-bounce upper-hemisphere sky radiance with zero underground horizon leak.

#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"

TextureCube<float4> EnvTexture : register(t0);
RWTexture2D<sh2> IBLTexture : register(u0);

SamplerState LinearSampler : register(s0);

#define AXIS_SAMPLE_COUNT 16
#define TOTAL_SAMPLES (AXIS_SAMPLE_COUNT * AXIS_SAMPLE_COUNT)
#define AXIS_SUBSAMPLE_COUNT 4

groupshared sh2 sharedR[TOTAL_SAMPLES];
groupshared sh2 sharedG[TOTAL_SAMPLES];
groupshared sh2 sharedB[TOTAL_SAMPLES];

[numthreads(AXIS_SAMPLE_COUNT, AXIS_SAMPLE_COUNT, 1)] void main(uint3 dispatchID : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	uint az = dispatchID.x;
	uint ze = dispatchID.y;

	const float rcpAxisSampleCount = rcp((float)AXIS_SAMPLE_COUNT);
	const float rcpAxisSubsampleCount = rcp((float)AXIS_SUBSAMPLE_COUNT);
	const float shFactor = 4.0 * Math::PI * rcpAxisSampleCount * rcpAxisSampleCount * rcpAxisSubsampleCount * rcpAxisSubsampleCount;

	sh2 contributionR = SphericalHarmonics::Zero();
	sh2 contributionG = SphericalHarmonics::Zero();
	sh2 contributionB = SphericalHarmonics::Zero();
	[unroll] for (uint sy = 0; sy < AXIS_SUBSAMPLE_COUNT; ++sy)
	{
		[unroll] for (uint sx = 0; sx < AXIS_SUBSAMPLE_COUNT; ++sx)
		{
			float3 rayDir = SphericalHarmonics::GetUniformSphereCellSample(uint2(az, ze), uint2(sx, sy), AXIS_SAMPLE_COUNT, AXIS_SUBSAMPLE_COUNT);
			// Mirror DiffuseIBLCS antipodal projection (consumers query with -normalWS).
			// Zero the lower hemisphere (worldDir.z <= 0) so underground clamped horizon radiance never leaks upward.
			float3 worldDir = -rayDir;
			float3 color = (worldDir.z > 0.0) ? max(0.0, EnvTexture.SampleLevel(LinearSampler, worldDir, 0).xyz) : float3(0.0, 0.0, 0.0);
			sh2 sh = SphericalHarmonics::Evaluate(rayDir);
			contributionR = SphericalHarmonics::Add(contributionR, SphericalHarmonics::Scale(sh, color.r * shFactor));
			contributionG = SphericalHarmonics::Add(contributionG, SphericalHarmonics::Scale(sh, color.g * shFactor));
			contributionB = SphericalHarmonics::Add(contributionB, SphericalHarmonics::Scale(sh, color.b * shFactor));
		}
	}

	sharedR[groupIndex] = contributionR;
	sharedG[groupIndex] = contributionG;
	sharedB[groupIndex] = contributionB;

	GroupMemoryBarrierWithGroupSync();

	[unroll] for (uint stride = TOTAL_SAMPLES / 2; stride > 0; stride >>= 1)
	{
		if (groupIndex < stride) {
			sharedR[groupIndex] = SphericalHarmonics::Add(sharedR[groupIndex], sharedR[groupIndex + stride]);
			sharedG[groupIndex] = SphericalHarmonics::Add(sharedG[groupIndex], sharedG[groupIndex + stride]);
			sharedB[groupIndex] = SphericalHarmonics::Add(sharedB[groupIndex], sharedB[groupIndex + stride]);
		}
		GroupMemoryBarrierWithGroupSync();
	}

	if (groupIndex == 0) {
		IBLTexture[int2(0, 0)] = sharedR[0];
		IBLTexture[int2(1, 0)] = sharedG[0];
		IBLTexture[int2(2, 0)] = sharedB[0];
		IBLTexture[int2(3, 0)] = float4(1.0f, 1.0f, 1.0f, 1.0f);
	}
}
