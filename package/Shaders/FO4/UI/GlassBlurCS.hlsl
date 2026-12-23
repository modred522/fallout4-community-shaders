// Dual-Kawase 2-pass real-time frosted glass backdrop blur for CS Native UI.
// Executed only while the overlay is open (~0.03-0.04 ms at 4K on quarter-resolution targets).

cbuffer GlassBlurCB : register(b0)
{
	float2 InvOutputSize;
	float2 InvInputSize;
	float BlurOffset;
	float3 _Pad;
};

Texture2D<float4> InputTex : register(t0);
SamplerState LinearClamp : register(s0);
RWTexture2D<float4> OutputTex : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	uint outW, outH;
	OutputTex.GetDimensions(outW, outH);
	if (dispatchID.x >= outW || dispatchID.y >= outH)
		return;

	const float2 uv = (float2(dispatchID.xy) + 0.5) * InvOutputSize;

#if defined(PASS_DOWNSAMPLE)
	// 5-tap Kawase downsample with soft anti-flicker prefilter.
	const float2 halfPixel = InvInputSize * BlurOffset;
	float3 sum = InputTex.SampleLevel(LinearClamp, uv, 0).rgb * 4.0;
	sum += InputTex.SampleLevel(LinearClamp, uv + float2(-halfPixel.x, -halfPixel.y), 0).rgb;
	sum += InputTex.SampleLevel(LinearClamp, uv + float2(halfPixel.x, -halfPixel.y), 0).rgb;
	sum += InputTex.SampleLevel(LinearClamp, uv + float2(-halfPixel.x, halfPixel.y), 0).rgb;
	sum += InputTex.SampleLevel(LinearClamp, uv + float2(halfPixel.x, halfPixel.y), 0).rgb;
	OutputTex[dispatchID.xy] = float4(sum * (1.0 / 8.0), 1.0);
#else
	// 8-tap Dual-Kawase tent upsample/blur for smooth Apple-style frosted glass.
	const float2 o = InvInputSize * BlurOffset;
	float3 sum = InputTex.SampleLevel(LinearClamp, uv + float2(-o.x * 2.0, 0.0), 0).rgb;
	sum += InputTex.SampleLevel(LinearClamp, uv + float2(-o.x, o.y), 0).rgb * 2.0;
	sum += InputTex.SampleLevel(LinearClamp, uv + float2(0.0, o.y * 2.0), 0).rgb;
	sum += InputTex.SampleLevel(LinearClamp, uv + float2(o.x, o.y), 0).rgb * 2.0;
	sum += InputTex.SampleLevel(LinearClamp, uv + float2(o.x * 2.0, 0.0), 0).rgb;
	sum += InputTex.SampleLevel(LinearClamp, uv + float2(o.x, -o.y), 0).rgb * 2.0;
	sum += InputTex.SampleLevel(LinearClamp, uv + float2(0.0, -o.y * 2.0), 0).rgb;
	sum += InputTex.SampleLevel(LinearClamp, uv + float2(-o.x, -o.y), 0).rgb * 2.0;
	OutputTex[dispatchID.xy] = float4(sum * (1.0 / 12.0), 1.0);
#endif
}
