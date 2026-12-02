// Volumetric clouds over the sky (after the sky and its 2D layers draw): the trace's premultiplied radiance and
// transmittance, blended as destination * transmittance + radiance (source ONE, destination SRC_ALPHA). Surfaces hide
// the clouds; only sky pixels (depth 1) take them.

#include "FO4/Atmosphere/CloudHistory.hlsli"
#include "FO4/Atmosphere/Model.hlsli"
#include "FO4/FO4ShaderData.hlsli"

Texture2D<float4> CloudTexture : register(t0);
Texture2D<float> SceneDepth : register(t1);
SamplerState LinearSampler : register(s0);

float4 main(float4 a_position : SV_Position) : SV_Target
{
	if (SceneDepth.Load(int3(a_position.xy, 0)) < 1.0)
		discard;
	uint width, height;
	SceneDepth.GetDimensions(width, height);
	const float2 uv = a_position.xy / float2(width, height);
	// The pixel's view direction through this frame's (jittered) projection, as the sky draws it.
	const float4 viewPoint = mul(FrameBuffer::CameraProjInverse, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0));
	const float3 dir = normalize(FrameBuffer::ViewToWorld(viewPoint.xyz / viewPoint.w, false));
	return CloudTexture.SampleLevel(LinearSampler, Atmosphere::CloudHistoryUV(dir, uv, Atmosphere::MakeFrame(FO4SharedData::AtmosphereData).cloudUnjittered), 0);
}
