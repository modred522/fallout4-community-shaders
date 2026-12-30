// SPDX-License-Identifier: GPL-3.0-only
// Phase D3-A: Exports Hardware Visibility Buffer (RevZ D32_FLOAT + Payload R32_UINT) into
// 2-pixel-packed SharedVisTex (R32G32B32A32_UINT: .xy = even X, .zw = odd X).
// Skips depth fetches completely on empty/sky/near-field pixels (payload == 0).

#include "NaniteVisCommon.hlsli"

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	uint renderW = uint(RenderParams.x);
	uint renderH = uint(RenderParams.y);
	uint packedW = (renderW + 1u) >> 1u;
	if (dtid.x >= packedW || dtid.y >= renderH)
		return;

	Texture2D<uint> payloadTex = ResourceDescriptorHeap[UavIndices1.y];
	Texture2D<float> revZTex = ResourceDescriptorHeap[UavIndices1.x];

	uint x0 = dtid.x << 1u;
	uint payload0 = payloadTex.Load(int3(int(x0), int(dtid.y), 0));
	uint payload1 = 0u;
	uint x1 = x0 + 1u;
	if (x1 < renderW) {
		payload1 = payloadTex.Load(int3(int(x1), int(dtid.y), 0));
	}

	RWTexture2D<uint4> sharedVisTex = ResourceDescriptorHeap[UavIndices1.z];
	if (WaveActiveAllTrue((payload0 | payload1) == 0u)) {
		sharedVisTex[dtid.xy] = uint4(0u, 0u, 0u, 0u);
		return;
	}

	uint revZBits0 = (payload0 != 0u) ? asuint(saturate(revZTex.Load(int3(int(x0), int(dtid.y), 0)))) : 0u;
	uint revZBits1 = (payload1 != 0u) ? asuint(saturate(revZTex.Load(int3(int(x1), int(dtid.y), 0)))) : 0u;

	sharedVisTex[dtid.xy] = uint4(revZBits0, payload0, revZBits1, payload1);
}
