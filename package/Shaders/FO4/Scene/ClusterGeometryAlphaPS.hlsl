// SPDX-License-Identifier: GPL-3.0-only
// Phase G1: Exact FO4 Utility/Shadow alpha-test pixel shader for GPU Cluster Geometry Pool.

Texture2D<float4> DiffuseTexture : register(t0);
SamplerState DiffuseSampler : register(s0);

struct PS_INPUT
{
	float4 Position: SV_Position;
	float2 TexCoord: TEXCOORD0;
	float VertexAlpha: TEXCOORD1;
	nointerpolation float AlphaRef: TEXCOORD2;
	nointerpolation uint Flags: TEXCOORD3;
};

void main(PS_INPUT input)
{
	float alpha = DiffuseTexture.Sample(DiffuseSampler, input.TexCoord).w;
	if (input.Flags & 1u)
		alpha *= input.VertexAlpha * input.VertexAlpha;
	clip(alpha - input.AlphaRef);
}
