// SPDX-License-Identifier: GPL-3.0-only
// @dxc-target: ps_6_6
// @dxc-entry: main
// Phase D3-A: Alpha-Test Hardware Visibility Buffer PS (hardware Aniso SampleBias alpha cutout, 4 B/px ROP).

#include "NaniteVisCommon.hlsli"

uint main(VisVSOut input) : SV_Target0
{
	if (input.AlbedoSlice != kInvalidSlice && SrvIndices2.z != kInvalidDescriptor) {
		Texture2DArray<float4> albedoAtlas = ResourceDescriptorHeap[SrvIndices2.z];
		SamplerState linearWrap = SamplerDescriptorHeap[kSamplerLinearWrap];
		float alpha = albedoAtlas.SampleBias(linearWrap, float3(input.UV, float(input.AlbedoSlice)), AtlasParams.y).a;
		// Phase FL1-3: Coverage-preserving derivative anti-erosion & 1-px Jimenez IGN edge dither (mirrors FO4Foliage::ClipLeafAlpha).
		float fw = max(fwidth(alpha), 1e-4);
		float effRef = max(input.AlphaRef - min(fw * 0.24, 0.16), 0.08);
		float ign = frac(52.9829189 * frac(dot(input.Position.xy, float2(0.06711056, 0.00583715))));
		float dither = (ign - 0.5) * min(fw * 0.55, 0.10);
		clip(alpha - effRef + dither);
	}
	return input.Payload;
}
