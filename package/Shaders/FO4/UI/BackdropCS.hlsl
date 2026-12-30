// One step of the backdrop's blur pyramid: from the full frame to a quarter, then halving. The tent of nine bilinear taps
// is as wide as two output texels, so nothing flickers when the scene moves. The first step also puts the scene behind an
// interface that is kept apart from it.

cbuffer StepCB : register(b0)
{
	float2 InvOutputSize;
	float2 TapStep;  // two input texels for the first step, one after that; in uv
	float2 SceneUvOrigin;
	float2 SceneUvScale;
};

Texture2D<float4> InputTex : register(t0);
Texture2D<float3> SceneTex : register(t1);  // unbound, which reads as black, when the frame has no scene
SamplerState LinearClamp : register(s0);
RWTexture2D<float3> OutputTex : register(u0);

// What the player sees at a point. An upscaler that lays the interface over the scene by itself hands the game a target that
// is clear where nothing was drawn and holds color times alpha elsewhere. Color above alpha means a whole frame, whose alpha
// says nothing. Later steps read levels without alpha, which reads as one.
float3 Seen(float2 uv)
{
	const float4 drawn = InputTex.SampleLevel(LinearClamp, uv, 0);
	if (drawn.a >= 1.0 || any(drawn.rgb > drawn.a + 1.5 / 255.0))
		return drawn.rgb;
	return drawn.rgb + SceneTex.SampleLevel(LinearClamp, uv * SceneUvScale + SceneUvOrigin, 0) * (1.0 - drawn.a);
}

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	uint width, height;
	OutputTex.GetDimensions(width, height);
	if (dispatchID.x >= width || dispatchID.y >= height)
		return;

	const float2 uv = (float2(dispatchID.xy) + 0.5) * InvOutputSize;
	float3 sum = 0.0;
	[unroll] for (int y = -1; y <= 1; ++y)
	{
		[unroll] for (int x = -1; x <= 1; ++x)
			sum += Seen(uv + float2(x, y) * TapStep) * ((2 - abs(x)) * (2 - abs(y)));
	}
	OutputTex[dispatchID.xy] = sum / 16.0;
}
