// One step of the backdrop's blur pyramid: from the full frame to a quarter, then halving. The tent of nine bilinear taps
// is as wide as two output texels, so nothing flickers when the scene moves.

cbuffer StepCB : register(b0)
{
	float2 InvOutputSize;
	float2 TapStep;  // two input texels for the first step, one after that; in uv
};

Texture2D<float4> InputTex : register(t0);
SamplerState LinearClamp : register(s0);
RWTexture2D<float3> OutputTex : register(u0);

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
			sum += InputTex.SampleLevel(LinearClamp, uv + float2(x, y) * TapStep, 0).rgb * ((2 - abs(x)) * (2 - abs(y)));
	}
	OutputTex[dispatchID.xy] = sum / 16.0;
}
