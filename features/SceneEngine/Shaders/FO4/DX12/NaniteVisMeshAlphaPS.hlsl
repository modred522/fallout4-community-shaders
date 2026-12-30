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
		clip(alpha - alphaRef);
	}
	return primIn.Payload;
}
