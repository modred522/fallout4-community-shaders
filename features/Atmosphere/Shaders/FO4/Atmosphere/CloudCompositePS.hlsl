// Volumetric clouds over the sky (after the sky and its 2D layers draw): the trace's premultiplied radiance and
// transmittance, blended as destination * transmittance + radiance (source ONE, destination SRC_ALPHA). Surfaces hide
// the clouds; only sky pixels take them.

#include "FO4/Atmosphere/CloudHistory.hlsli"
#include "FO4/Atmosphere/Model.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/ForwardPosition.hlsli"

Texture2D<float4> CloudTexture : register(t0);
Texture2D<float> SceneDepth : register(t1);        // as drawn, the sky's draws included
Texture2D<float> SurfaceDepth : register(t2);      // before the sky draws (VolumetricClouds::SnapshotDepth)
Texture2D<float> LightningTexture : register(t3);  // unit-intensity spatial cloud lightning glow mask (W6.1)
SamplerState LinearSampler : register(s0);

float4 main(float4 a_position : SV_Position) : SV_Target
{
	// The moon's mask writes depth 2 to 4 steps of the 24-bit depth short of 1 over its disc, to hide the stars behind it,
	// and the depth as drawn left the disc uncovered (2026-12-03). Surfaces are anything in front of the depth's last 64
	// steps, and within them what the depth before the sky holds (the farthest terrain reaches 1 to 4 steps). Without a
	// copy this frame SurfaceDepth is the depth as drawn.
	const int3 pixel = int3(a_position.xy, 0);
	const float depth = SceneDepth.Load(pixel);
	[branch] if (depth < 1.0)
	{
		[branch] if (depth < 1.0 - 64.0 / 16777215.0)
			discard;
		[branch] if (SurfaceDepth.Load(pixel) < 1.0)
			discard;
	}
	// Active render-region UV (unadjusted for Dynamic Resolution, matching Sky.hlsl / FO4Forward).
	const float2 uv = FO4Forward::ScreenUV(float3(a_position.xy, 0.0));
	// The pixel's view direction through this frame's (jittered) projection, as the sky draws it.
	const float4 viewPoint = mul(FrameBuffer::CameraProjInverse, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0));
	const float3 dir = normalize(FrameBuffer::ViewToWorld(viewPoint.xyz / viewPoint.w, false));
	float4 cloud = Atmosphere::SampleCloudHistory(CloudTexture, LinearSampler, dir);
	// Separate zero-lag lightning glow mask modulated by this frame's multi-stroke plasma illuminance (W6.1).
	[branch] if (FO4SharedData::WeatherLightningLight.w > 0.0)
	{
		const float lightningGlow = max(Atmosphere::SampleCloudHistory(LightningTexture, LinearSampler, dir), 0.0);
		cloud.rgb += lightningGlow * FO4SharedData::WeatherLightningLight.rgb;
	}
	return cloud;
}
