// SPDX-License-Identifier: GPL-3.0-only
// Alpha-tested cutout depth-only PS for the 2048^2 GI Sun Ortho Shadow Map.

Texture2D<float4> BaseTex : register(t0);
SamplerState BaseSampler : register(s0);

struct VS_OUTPUT
{
	float4 Position: SV_Position;
	float2 TexCoord: TEXCOORD0;
	float VertexAlpha: TEXCOORD1;
	nointerpolation float AlphaRef: TEXCOORD2;
	nointerpolation uint Flags: TEXCOORD3;
};

void main(VS_OUTPUT input)
{
	// Slight negative mip bias (-1.0) preserves crisp tree canopy dappled shadow coverage at 0.2 m texel scale.
	float alphaValue = BaseTex.SampleBias(BaseSampler, input.TexCoord, -1.0).w;
	if (input.Flags & 1u)
		alphaValue *= input.VertexAlpha;
	clip(alphaValue - min(input.AlphaRef, 0.35));
}
