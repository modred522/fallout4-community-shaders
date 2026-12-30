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
		clip(alpha - input.AlphaRef);
	}
	return input.Payload;
}
