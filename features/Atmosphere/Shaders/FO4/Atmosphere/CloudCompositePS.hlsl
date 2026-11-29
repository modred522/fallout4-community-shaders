// Volumetric clouds over the sky (after the sky and its 2D layers draw): the trace's premultiplied radiance and
// transmittance, blended as destination * transmittance + radiance (source ONE, destination SRC_ALPHA). Surfaces hide
// the clouds; only sky pixels (depth 1) take them.

Texture2D<float4> CloudTexture : register(t0);
Texture2D<float> SceneDepth : register(t1);
SamplerState LinearSampler : register(s0);

float4 main(float4 a_position : SV_Position) : SV_Target
{
	if (SceneDepth.Load(int3(a_position.xy, 0)) < 1.0)
		discard;
	uint width, height;
	SceneDepth.GetDimensions(width, height);
	return CloudTexture.SampleLevel(LinearSampler, a_position.xy / float2(width, height), 0);
}
