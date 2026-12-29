// Packs Fallout 4's face tint region masks (the makeup and skin tone system's masks, in the head's UV layout) into two
// RGBA targets for the skin prepass: A = forehead, nose, cheeks, eyelids; B = around the mouth, lips, ears, neck.
cbuffer RegionPackCB : register(b0)
{
	uint2 Size;
	uint2 Pad;
};

Texture2D<float4> Forehead : register(t0);
Texture2D<float4> Nose : register(t1);
Texture2D<float4> Cheeks : register(t2);
Texture2D<float4> Eyelids : register(t3);
Texture2D<float4> AroundMouth : register(t4);
Texture2D<float4> Lips : register(t5);
Texture2D<float4> Ears : register(t6);
Texture2D<float4> Neck : register(t7);
SamplerState Linear : register(s0);

RWTexture2D<unorm float4> RegionA : register(u0);
RWTexture2D<unorm float4> RegionB : register(u1);

float Coverage(Texture2D<float4> a_mask, float2 a_uv)
{
	return saturate(dot(a_mask.SampleLevel(Linear, a_uv, 0).rgb, 1.0 / 3.0));
}

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= Size))
		return;
	const float2 uv = (id + 0.5) / float2(Size);
	RegionA[id] = float4(Coverage(Forehead, uv), Coverage(Nose, uv), Coverage(Cheeks, uv), Coverage(Eyelids, uv));
	RegionB[id] = float4(Coverage(AroundMouth, uv), Coverage(Lips, uv), Coverage(Ears, uv), Coverage(Neck, uv));
}
