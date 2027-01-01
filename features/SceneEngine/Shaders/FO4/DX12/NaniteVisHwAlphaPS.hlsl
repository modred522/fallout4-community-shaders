// SPDX-License-Identifier: GPL-3.0-only
// @dxc-target: ps_6_6
// @dxc-entry: main
// Phase D3-A: Alpha-Test Hardware Visibility Buffer PS (hardware Aniso SampleBias alpha cutout, 4 B/px ROP).

#include "NaniteVisCommon.hlsli"

uint main(VisVSOut input) : SV_Target0
{
	uint ditherCode = (input.AlbedoSlice >> 16u) & 0xFFu;
	if (ditherCode != 0u) {
		float ignLod = frac(52.9829189 * frac(dot(floor(input.Position.xy), float2(0.06711056, 0.00583715))));
		float fadeT = float(ditherCode & 0x7Fu) * (1.0 / 128.0);
		bool isCoarse = (ditherCode & 0x80u) != 0u;
		if (isCoarse ? (ignLod < fadeT) : (ignLod >= fadeT))
			discard;
	}
	uint albedoSlice = input.AlbedoSlice & 0xFFFFu;
	if (albedoSlice != kInvalidSlice && SrvIndices2.z != kInvalidDescriptor) {
		bool isFoliage = (input.AlbedoSlice & (1u << 24u)) != 0u;
		Texture2DArray<float4> albedoAtlas = ResourceDescriptorHeap[SrvIndices2.z];
		SamplerState linearWrap = SamplerDescriptorHeap[kSamplerLinearWrap];
		float alpha = albedoAtlas.SampleBias(linearWrap, float3(input.UV, float(albedoSlice)), AtlasParams.y).a;
		if (isFoliage) {
			// Phase FL1b: Match Near LOD0 alpha thickness 1:1 (gentle anti-erosion <= 0.04 + decorrelated 1-px IGN edge dither).
			float fw = max(fwidth(alpha), 1e-4);
			float effRef = max(input.AlphaRef - min(fw * 0.08, 0.04), 0.12);
			float ignEdge = frac(52.9829189 * frac(dot(floor(input.Position.xy) + float2(7.0, 13.0), float2(0.06711056, 0.00583715))));
			float dither = (ignEdge - 0.5) * min(fw * 0.45, 0.08);
			clip(alpha - effRef + dither);
		} else {
			clip(alpha - input.AlphaRef);
		}
	}
	return input.Payload;
}
