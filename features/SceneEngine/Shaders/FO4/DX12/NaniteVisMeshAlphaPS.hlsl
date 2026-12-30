// SPDX-License-Identifier: GPL-3.0-only
// @dxc-target: ps_6_6
// @dxc-entry: main
// Phase O2-3: Alpha-Test Mesh-Shader Visibility Buffer PS (hardware SampleBias alpha cutout, 4 B/px ROP).

#include "NaniteVisCommon.hlsli"

uint main(VisMeshVertOut vertIn, VisMeshPrimOut primIn) : SV_Target0
{
	uint albedoSlice = primIn.MatPacked & 0xFFFFu;
	if (albedoSlice != kInvalidSlice && SrvIndices2.z != kInvalidDescriptor) {
		float alphaRef = f16tof32(primIn.MatPacked >> 16u);
		Texture2DArray<float4> albedoAtlas = ResourceDescriptorHeap[SrvIndices2.z];
		SamplerState linearWrap = SamplerDescriptorHeap[kSamplerLinearWrap];
		float alpha = albedoAtlas.SampleBias(linearWrap, float3(vertIn.UV, float(albedoSlice)), AtlasParams.y).a;
		// Phase FL1-3: Coverage-preserving derivative anti-erosion & 1-px Jimenez IGN edge dither (mirrors FO4Foliage::ClipLeafAlpha).
		float fw = max(fwidth(alpha), 1e-4);
		float effRef = max(alphaRef - min(fw * 0.24, 0.16), 0.08);
		float ign = frac(52.9829189 * frac(dot(vertIn.Position.xy, float2(0.06711056, 0.00583715))));
		float dither = (ign - 0.5) * min(fw * 0.55, 0.10);
		clip(alpha - effRef + dither);
	}
	return primIn.Payload;
}
