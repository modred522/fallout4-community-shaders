// SPDX-License-Identifier: GPL-3.0-only
// @dxc-target: ps_6_6
// @dxc-entry: main
// Phase O2-3: Alpha-Test Mesh-Shader Visibility Buffer PS (hardware SampleBias alpha cutout, 4 B/px ROP).

#include "NaniteVisCommon.hlsli"

uint main(VisMeshVertOut vertIn, VisMeshPrimOut primIn) : SV_Target0
{
	uint ditherCode = primIn.MatPacked >> 24u;
	if (ditherCode != 0u) {
		float ignLod = frac(52.9829189 * frac(dot(floor(vertIn.Position.xy), float2(0.06711056, 0.00583715))));
		float fadeT = float(ditherCode & 0x7Fu) * (1.0 / 128.0);
		bool isCoarse = (ditherCode & 0x80u) != 0u;
		if (isCoarse ? (ignLod < fadeT) : (ignLod >= fadeT))
			discard;
	}
	uint sliceWord = primIn.MatPacked & 0xFFFFu;
	if (sliceWord != kInvalidSlice && SrvIndices2.z != kInvalidDescriptor) {
		bool isFoliage = (sliceWord & 0x8000u) != 0u;
		uint albedoSlice = sliceWord & 0x7FFFu;
		float alphaRef = float((primIn.MatPacked >> 16u) & 0xFFu) * (1.0 / 255.0);
		Texture2DArray<float4> albedoAtlas = ResourceDescriptorHeap[SrvIndices2.z];
		SamplerState linearWrap = SamplerDescriptorHeap[kSamplerLinearWrap];
		float alpha = albedoAtlas.SampleBias(linearWrap, float3(vertIn.UV, float(albedoSlice)), AtlasParams.y).a;
		if (isFoliage) {
			// Phase FL1b: Match Near LOD0 alpha thickness 1:1 (gentle anti-erosion <= 0.04 + decorrelated 1-px IGN edge dither).
			float fw = max(fwidth(alpha), 1e-4);
			float effRef = max(alphaRef - min(fw * 0.08, 0.04), 0.12);
			float ignEdge = frac(52.9829189 * frac(dot(floor(vertIn.Position.xy) + float2(7.0, 13.0), float2(0.06711056, 0.00583715))));
			float dither = (ignEdge - 0.5) * min(fw * 0.45, 0.08);
			clip(alpha - effRef + dither);
		} else {
			clip(alpha - alphaRef);
		}
	}
	return primIn.Payload;
}
